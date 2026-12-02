// TypeStatServer.cpp —— 聚合服务（v0.2）
//
// 职责：
//   * 增量消费 events.dat（40 字节定长记录），按"小时/应用/事件类型"聚合后写入 SQLite；
//   * 在 127.0.0.1 上提供只读 JSON API，供托盘 UI / 本地页面读取"今日 / 历史 / 按应用"；
//   * 由加载器作为子进程启动，父进程退出即自行退出（--parent <pid>）。
//
// 隐私边界：数据库里只有 时间桶、进程名、事件类型、字符数，没有任何输入内容。
//
// 命令行：
//   TypeStatServer.exe                      常驻服务
//   TypeStatServer.exe --query today|yesterday|7d|30d|all
//   TypeStatServer.exe --ingest-once        只做一次增量入库后退出
//   TypeStatServer.exe --reset              清空数据库与 events.dat
//   TypeStatServer.exe --stop               通知运行中的服务退出
//   TypeStatServer.exe --parent <pid>        父进程退出时自动退出
//   TypeStatServer.exe --port <n>            固定端口（默认随机）
//
#define __USE_MINGW_ANSI_STDIO 1
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <string>
#include <vector>
#include "common.h"
#include "sqlite3.h"

#define TS_SERVER_VER "0.3.0"
#define TS_RETENTION_DAYS 365

// ---------- 全局 ----------
static wchar_t  g_dir[MAX_PATH];
static sqlite3* g_db = nullptr;
static SOCKET   g_listen = INVALID_SOCKET;
static HANDLE   g_hStop = nullptr;
static HANDLE   g_hParent = nullptr;
static DWORD    g_parentPid = 0;
static char     g_token[33] = {0};
static DWORD    g_startTick = 0;
static char     g_lastIngest[32] = "-";
static int      g_lastAdded = 0;

// ---------- 日志 ----------
static void Log(const char* fmt, ...) {
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\server.log", g_dir);
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    char buf[512];
    SYSTEMTIME st; GetLocalTime(&st);
    int n = sprintf_s(buf, "%04d-%02d-%02d %02d:%02d:%02d.%03d ",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap; va_start(ap, fmt);
    n += _vsnprintf_s(buf + n, sizeof(buf) - n, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n > 0 && n < (int)sizeof(buf) - 1) buf[n++] = '\n';
    DWORD w = 0; WriteFile(h, buf, (DWORD)n, &w, nullptr);
    CloseHandle(h);
}

static void Appendf(std::string& s, const char* fmt, ...) {
    char buf[2048];
    va_list ap; va_start(ap, fmt);
    int n = _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    if (n > 0) s.append(buf, n);
}

// ---------- 日期（民用历算法，避免时区/夏令时换算误差） ----------
static long long DaysFromCivil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? (unsigned)-3 : 9u)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (long long)era * 146097LL + (long long)doe - 719468LL;
}

static void CivilFromDays(long long z, int& y, unsigned& m, unsigned& d) {
    z += 719468;
    const long long era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    y = (int)(yoe + (unsigned)era * 400u);
    const unsigned doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const unsigned mp = (5u * doy + 2u) / 153u;
    d = doy - (153u * mp + 2u) / 5u + 1u;
    m = mp + (mp < 10u ? 3u : (unsigned)-9);
    y += (m <= 2u);
}

static long long TodayDays() {
    SYSTEMTIME st; GetLocalTime(&st);
    return DaysFromCivil(st.wYear, st.wMonth, st.wDay);
}

static void DayStr(long long days, char out[16]) {
    int y; unsigned m, d;
    CivilFromDays(days, y, m, d);
    sprintf_s(out, 16, "%04d-%02d-%02d", y, m, d);
}

// FILETIME(100ns since 1601) -> Unix 秒
static long long FileTimeToUnix(uint64_t ft) {
    const uint64_t kEpoch = 116444736000000000ULL;
    if (ft < kEpoch) return 0;
    return (long long)((ft - kEpoch) / 10000000ULL);
}

static bool FileTimeToLocal(uint64_t ft, SYSTEMTIME& local) {
    FILETIME f;
    f.dwLowDateTime = (DWORD)(ft & 0xFFFFFFFFu);
    f.dwHighDateTime = (DWORD)(ft >> 32);
    SYSTEMTIME utc;
    if (!FileTimeToSystemTime(&f, &utc)) return false;
    return SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local) != 0;
}

// ---------- 数据库 ----------
static bool DbOpen(bool create) {
    wchar_t wp[MAX_PATH];
    swprintf_s(wp, MAX_PATH, L"%s\\%s", g_dir, TS_DB_NAME);
    char utf8[MAX_PATH * 3] = {0};
    WideCharToMultiByte(CP_UTF8, 0, wp, -1, utf8, sizeof(utf8) - 1, nullptr, nullptr);

    int flags = SQLITE_OPEN_READWRITE | (create ? SQLITE_OPEN_CREATE : 0);
    int rc = sqlite3_open_v2(utf8, &g_db, flags, nullptr);
    if (rc != SQLITE_OK) {
        Log("sqlite open failed rc=%d path=%s", rc, utf8);
        if (g_db) { sqlite3_close(g_db); g_db = nullptr; }
        return false;
    }
    sqlite3_busy_timeout(g_db, 3000);
    sqlite3_exec(g_db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, nullptr);
    sqlite3_exec(g_db, "PRAGMA synchronous=NORMAL;", nullptr, nullptr, nullptr);
    return true;
}

static bool DbInitSchema() {
    const char* sql =
        "CREATE TABLE IF NOT EXISTS buckets("
        "  hour_utc INTEGER NOT NULL,"
        "  day      TEXT    NOT NULL,"
        "  app      TEXT    NOT NULL,"
        "  kind     INTEGER NOT NULL,"
        "  chars    INTEGER NOT NULL DEFAULT 0,"
        "  cnt      INTEGER NOT NULL DEFAULT 0,"
        "  PRIMARY KEY(hour_utc, app, kind)"
        ") WITHOUT ROWID;"
        "CREATE INDEX IF NOT EXISTS idx_buckets_day ON buckets(day);"
        "CREATE TABLE IF NOT EXISTS meta(k TEXT PRIMARY KEY, v TEXT NOT NULL);";
    char* err = nullptr;
    if (sqlite3_exec(g_db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        Log("schema failed: %s", err ? err : "?");
        sqlite3_free(err);
        return false;
    }
    sqlite3_exec(g_db, "PRAGMA user_version=1;", nullptr, nullptr, nullptr);
    return true;
}

static long long MetaGetInt(const char* key, long long def) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(g_db, "SELECT v FROM meta WHERE k=?1", -1, &st, nullptr) != SQLITE_OK) return def;
    sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
    long long v = def;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const unsigned char* p = sqlite3_column_text(st, 0);
        if (p) v = _strtoi64((const char*)p, nullptr, 10);
    }
    sqlite3_finalize(st);
    return v;
}

static void MetaSetInt(const char* key, long long v) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(g_db,
            "INSERT INTO meta(k,v) VALUES(?1,?2) ON CONFLICT(k) DO UPDATE SET v=excluded.v",
            -1, &st, nullptr) != SQLITE_OK) return;
    char num[32]; sprintf_s(num, "%lld", v);
    sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, num, -1, SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

static void PruneOld() {
    // 保留期目前是编译期常量；做成可调时改为读 config.ini 的 retention_days
    char sql[192];
    sprintf_s(sql, "DELETE FROM buckets WHERE day < "
                   "strftime('%%Y-%%m-%%d','now','localtime','-%d day');", TS_RETENTION_DAYS);
    int n = sqlite3_exec(g_db, sql, nullptr, nullptr, nullptr);
    if (n == SQLITE_OK) {
        int del = sqlite3_changes(g_db);
        if (del > 0) Log("pruned %d bucket row(s) older than %d days", del, TS_RETENTION_DAYS);
    }
}

// ---------- 增量入库 ----------
static unsigned long long FileSizeOf(const wchar_t* path) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return 0;
    return ((unsigned long long)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
}

static bool TruncateEvents() {
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\%s", g_dir, TS_EVENT_NAME);
    HANDLE h = CreateFileW(path, GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    SetEndOfFile(h);
    CloseHandle(h);
    return true;
}

// 返回本次新增的记录数；-1 表示读取失败
static int IngestOnce() {
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\%s", g_dir, TS_EVENT_NAME);

    unsigned long long size = FileSizeOf(path);
    long long off = MetaGetInt("ingest_offset", 0);
    if ((unsigned long long)off > size) {
        // events.dat 被 --reset 截断过
        off = 0;
        MetaSetInt("ingest_offset", 0);
    }
    long long avail = (long long)size - off;
    int n = (int)(avail / (long long)sizeof(TsEvent));
    if (n <= 0) return 0;
    if (n > 200000) n = 200000;   // 单次上限，避免长事务

    HANDLE h = CreateFileW(path, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return -1;

    LARGE_INTEGER pos; pos.QuadPart = off;
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) { CloseHandle(h); return -1; }

    std::vector<TsEvent> recs((size_t)n);
    DWORD want = (DWORD)(n * (int)sizeof(TsEvent));
    DWORD got = 0;
    BOOL ok = ReadFile(h, recs.data(), want, &got, nullptr);
    CloseHandle(h);
    if (!ok || got < sizeof(TsEvent)) return -1;

    int cnt = (int)(got / sizeof(TsEvent));
    sqlite3_stmt* st = nullptr;
    const char* sql =
        "INSERT INTO buckets(hour_utc,day,app,kind,chars,cnt) VALUES(?1,?2,?3,?4,?5,1)"
        " ON CONFLICT(hour_utc,app,kind) DO UPDATE SET chars=chars+excluded.chars,cnt=cnt+1";
    if (sqlite3_prepare_v2(g_db, sql, -1, &st, nullptr) != SQLITE_OK) {
        Log("prepare upsert failed: %s", sqlite3_errmsg(g_db));
        return -1;
    }

    sqlite3_exec(g_db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr);
    int added = 0, skipped = 0;
    for (int i = 0; i < cnt; ++i) {
        const TsEvent& e = recs[(size_t)i];
        if (e.magic != TS_MAGIC) { skipped++; continue; }

        char app[13] = {0};
        memcpy(app, e.app, 12);
        for (char* p = app; *p; ++p) {
            unsigned char c = (unsigned char)*p;
            if (c < 0x20 || c > 0x7E) { *p = 0; break; }
        }
        if (!app[0]) { skipped++; continue; }

        SYSTEMTIME local = {0};
        long long unixSec = FileTimeToUnix(e.ts);
        char day[16];
        if (FileTimeToLocal(e.ts, local)) {
            sprintf_s(day, "%04d-%02d-%02d", local.wYear, local.wMonth, local.wDay);
        } else {
            DayStr(TodayDays(), day);
        }

        sqlite3_bind_int64(st, 1, unixSec / 3600);
        sqlite3_bind_text(st, 2, day, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, app, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 4, (int)e.kind);
        sqlite3_bind_int64(st, 5, (sqlite3_int64)e.chars);
        if (sqlite3_step(st) == SQLITE_DONE) added++;
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);

    if (skipped) {
        // 记录偏移仍要前进，否则坏记录会让服务卡死
        Log("ingest skipped %d bad record(s)", skipped);
    }
    sqlite3_exec(g_db, "COMMIT;", nullptr, nullptr, nullptr);

    long long newOff = off + (long long)cnt * (long long)sizeof(TsEvent);
    MetaSetInt("ingest_offset", newOff);
    g_lastAdded = added;

    SYSTEMTIME st2; GetLocalTime(&st2);
    sprintf_s(g_lastIngest, "%02d:%02d:%02d", st2.wHour, st2.wMinute, st2.wSecond);
    return added;
}

// ---------- 查询 ----------
static const char* kAggCols =
    "COALESCE(SUM(CASE WHEN kind=1 THEN chars ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN kind=2 THEN chars ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN kind=3 THEN chars ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN kind=4 THEN cnt ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN kind=6 THEN cnt ELSE 0 END),0),"
    "COALESCE(SUM(CASE WHEN kind=5 THEN cnt ELSE 0 END),0),"
    "COALESCE(SUM(cnt),0)";

struct RangeSpec { long long from, to; const char* label; };

static bool ResolveRange(const char* r, RangeSpec& out) {
    long long today = TodayDays();
    if (!r || !*r || _stricmp(r, "today") == 0) { out = {today, today, "today"}; return true; }
    if (_stricmp(r, "yesterday") == 0)         { out = {today - 1, today - 1, "yesterday"}; return true; }
    if (_stricmp(r, "7d") == 0)                { out = {today - 6, today, "7d"}; return true; }
    if (_stricmp(r, "30d") == 0)               { out = {today - 29, today, "30d"}; return true; }
    if (_stricmp(r, "all") == 0)               { out = {-719162, 2932896, "all"}; return true; }  // 0001-01-01 ~ 9999-12-31
    return false;
}

static void AppendAggFields(std::string& s, sqlite3_stmt* st, int base) {
    long long c  = sqlite3_column_int64(st, base + 0);
    long long p  = sqlite3_column_int64(st, base + 1);
    long long b  = sqlite3_column_int64(st, base + 2);
    long long ca = sqlite3_column_int64(st, base + 3);
    long long pw = sqlite3_column_int64(st, base + 4);
    long long no = sqlite3_column_int64(st, base + 5);
    long long ev = sqlite3_column_int64(st, base + 6);
    // 口径（S12）：chars 只累计"打出来的字"，即 IME 上屏 + 键盘直通。
    // 粘贴（TK_BULK）单独记在 bulk 字段里，作为参考展示，不进入主数字。
    //   * 理由：粘贴不是打字行为，混进来会让"今天打了多少字"失真；
    //   * 副作用：粘贴判据（chars>1）误判的方向由"多计"变成"漏计"，因此
    //     判据必须保持严格——单字符粘贴会被当直通多计 1，多字符打字若被
    //     误判成粘贴则少计，二者都要靠状态机测试兜住。
    Appendf(s, "\"chars\":%lld,\"commit\":%lld,\"passthru\":%lld,\"bulk\":%lld,"
               "\"cancel\":%lld,\"pwd_skip\":%lld,\"noop\":%lld,\"events\":%lld",
            c + p, c, p, b, ca, pw, no, ev);
}

static std::string QueryJson(const RangeSpec& rs) {
    std::string s;
    char from[16], to[16];
    DayStr(rs.from, from);
    DayStr(rs.to, to);

    Appendf(s, "{\"range\":\"%s\",\"from\":\"%s\",\"to\":\"%s\",", rs.label, from, to);

    // 总计
    std::string sql = std::string("SELECT ") + kAggCols + " FROM buckets WHERE day>=?1 AND day<=?2";
    sqlite3_stmt* st = nullptr;
    Appendf(s, "\"totals\":{");
    if (sqlite3_prepare_v2(g_db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, from, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, to, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) AppendAggFields(s, st, 0);
        sqlite3_finalize(st);
    }
    Appendf(s, "},");

    // 按应用
    Appendf(s, "\"apps\":[");
    sql = std::string("SELECT app,") + kAggCols +
          " FROM buckets WHERE day>=?1 AND day<=?2 GROUP BY app"
          " ORDER BY SUM(CASE WHEN kind IN (1,2) THEN chars ELSE 0 END) DESC, app ASC";
    if (sqlite3_prepare_v2(g_db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, from, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, to, -1, SQLITE_STATIC);
        bool first = true;
        while (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* app = sqlite3_column_text(st, 0);
            if (!first) Appendf(s, ",");
            first = false;
            Appendf(s, "{\"app\":\"%s\",", app ? (const char*)app : "");
            AppendAggFields(s, st, 1);
            Appendf(s, "}");
        }
        sqlite3_finalize(st);
    }
    Appendf(s, "],");

    // 按天（历史）
    Appendf(s, "\"days\":[");
    sql = std::string("SELECT day,") + kAggCols +
          " FROM buckets WHERE day>=?1 AND day<=?2 GROUP BY day ORDER BY day ASC";
    if (sqlite3_prepare_v2(g_db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, from, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, to, -1, SQLITE_STATIC);
        bool first = true;
        while (sqlite3_step(st) == SQLITE_ROW) {
            const unsigned char* day = sqlite3_column_text(st, 0);
            if (!first) Appendf(s, ",");
            first = false;
            Appendf(s, "{\"day\":\"%s\",", day ? (const char*)day : "");
            AppendAggFields(s, st, 1);
            Appendf(s, "}");
        }
        sqlite3_finalize(st);
    }
    Appendf(s, "]}");
    return s;
}

// ---------- HTTP ----------
static const char* Reason(int code) {
    switch (code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    default:  return "Error";
    }
}

static void SendAll(SOCKET s, const char* p, size_t n) {
    while (n) {
        int w = send(s, p, (int)(n > 65535 ? 65535 : n), 0);
        if (w <= 0) return;
        p += w; n -= (size_t)w;
    }
}

static void Respond(SOCKET s, int code, const std::string& body,
                    const char* ctype = "application/json; charset=utf-8") {
    char hdr[512];
    int n = sprintf_s(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
        code, Reason(code), ctype, (int)body.size());
    SendAll(s, hdr, (size_t)n);
    if (!body.empty()) SendAll(s, body.data(), body.size());
}

static std::string Lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

static std::string HeaderValue(const std::string& req, const char* name) {
    std::string low = Lower(req);
    std::string key = std::string("\r\n") + Lower(std::string(name)) + ":";
    size_t p = low.find(key);
    if (p == std::string::npos) return "";
    p += key.size();
    while (p < low.size() && (low[p] == ' ' || low[p] == '\t')) ++p;
    size_t e = low.find("\r\n", p);
    if (e == std::string::npos) e = low.size();
    return req.substr(p, e - p);
}

static bool ParseQuery(const std::string& target, std::string& path, std::string& range) {
    size_t q = target.find('?');
    path = (q == std::string::npos) ? target : target.substr(0, q);
    range = "today";
    if (q == std::string::npos) return true;
    std::string qs = target.substr(q + 1);
    size_t p = 0;
    while (p < qs.size()) {
        size_t amp = qs.find('&', p);
        std::string kv = qs.substr(p, amp == std::string::npos ? std::string::npos : amp - p);
        size_t eq = kv.find('=');
        if (eq != std::string::npos && kv.substr(0, eq) == "range") range = kv.substr(eq + 1);
        if (amp == std::string::npos) break;
        p = amp + 1;
    }
    return true;
}

static void ResetAll() {
    if (!g_db) return;
    sqlite3_exec(g_db, "DELETE FROM buckets;", nullptr, nullptr, nullptr);
    MetaSetInt("ingest_offset", 0);
    TruncateEvents();
}

static void HandleClient(SOCKET c) {
    std::string req;
    char buf[4096];
    DWORD t0 = GetTickCount();
    while (req.size() < 32768 && GetTickCount() - t0 < 1500) {
        int n = recv(c, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, (size_t)n);
        if (req.find("\r\n\r\n") != std::string::npos) break;
    }
    if (req.empty()) return;

    char method[8] = {0}, target[1024] = {0};
    if (sscanf(req.c_str(), "%7s %1023s", method, target) != 2) {
        Respond(c, 400, "{\"ok\":false,\"error\":\"bad request\"}");
        return;
    }

    std::string path, range;
    ParseQuery(target, path, range);

    bool isPost = _stricmp(method, "POST") == 0;
    bool isGet  = _stricmp(method, "GET") == 0;

    if (path == "/api/health") {
        if (!isGet) { Respond(c, 405, "{\"ok\":false,\"error\":\"method\"}"); return; }
        std::string s;
        Appendf(s, "{\"ok\":true,\"pid\":%lu,\"version\":\"%s\",\"uptime_s\":%lu,"
                   "\"ingest_offset\":%lld,\"last_ingest\":\"%s\",\"last_added\":%d,"
                   "\"retention_days\":%d}",
                GetCurrentProcessId(), TS_SERVER_VER,
                (unsigned long)((GetTickCount() - g_startTick) / 1000),
                MetaGetInt("ingest_offset", 0), g_lastIngest, g_lastAdded, TS_RETENTION_DAYS);
        Respond(c, 200, s);
        return;
    }

    if (path == "/api/summary" || path == "/api/query") {
        if (!isGet) { Respond(c, 405, "{\"ok\":false,\"error\":\"method\"}"); return; }
        RangeSpec rs;
        if (!ResolveRange(range.c_str(), rs)) {
            Respond(c, 400, "{\"ok\":false,\"error\":\"unknown range\"}");
            return;
        }
        Respond(c, 200, QueryJson(rs));
        return;
    }

    if (path == "/api/reset") {
        if (!isPost) { Respond(c, 405, "{\"ok\":false,\"error\":\"method\"}"); return; }
        if (HeaderValue(req, "X-TypeStat-Token") != g_token) {
            Respond(c, 401, "{\"ok\":false,\"error\":\"token\"}");
            return;
        }
        ResetAll();
        Respond(c, 200, "{\"ok\":true}");
        return;
    }

    if (path == "/api/shutdown") {
        if (!isPost) { Respond(c, 405, "{\"ok\":false,\"error\":\"method\"}"); return; }
        if (HeaderValue(req, "X-TypeStat-Token") != g_token) {
            Respond(c, 401, "{\"ok\":false,\"error\":\"token\"}");
            return;
        }
        Respond(c, 200, "{\"ok\":true}");
        SetEvent(g_hStop);
        return;
    }

    if (path == "/" || path == "/index.html") {
        Respond(c, 200,
            "<!doctype html><meta charset=\"utf-8\"><title>TypeStat</title>"
            "<body style=\"font:14px/1.6 system-ui;padding:2em\">"
            "<h1>TypeStat server " TS_SERVER_VER "</h1>"
            "<p>统计 API 已就绪：<code>/api/summary?range=today|yesterday|7d|30d|all</code></p>"
            "<p>界面将在下一阶段接入。</p></body>",
            "text/html; charset=utf-8");
        return;
    }

    Respond(c, 404, "{\"ok\":false,\"error\":\"not found\"}");
}

// ---------- 服务生命周期 ----------
static void MakeToken() {
    unsigned char b[16];
    if (BCryptGenRandom(nullptr, b, sizeof(b), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        srand(GetTickCount() ^ GetCurrentProcessId());
        for (int i = 0; i < 16; ++i) b[i] = (unsigned char)(rand() & 0xFF);
    }
    for (int i = 0; i < 16; ++i) sprintf_s(g_token + i * 2, 3, "%02x", b[i]);
}

static void WriteServerJson(int port) {
    wchar_t wp[MAX_PATH], tmp[MAX_PATH];
    swprintf_s(wp, MAX_PATH, L"%s\\%s", g_dir, TS_SERVER_JSON);
    swprintf_s(tmp, MAX_PATH, L"%s.tmp", wp);
    SYSTEMTIME st; GetLocalTime(&st);
    char j[512];
    sprintf_s(j, sizeof(j),
        "{\"pid\":%lu,\"port\":%d,\"token\":\"%s\",\"started\":\"%04d-%02d-%02dT%02d:%02d:%02d\",\"version\":\"%s\"}",
        GetCurrentProcessId(), port, g_token,
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, TS_SERVER_VER);
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD w = 0; WriteFile(h, j, (DWORD)strlen(j), &w, nullptr);
    CloseHandle(h);
    MoveFileExW(tmp, wp, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

static void RemoveServerJson() {
    wchar_t wp[MAX_PATH];
    swprintf_s(wp, MAX_PATH, L"%s\\%s", g_dir, TS_SERVER_JSON);
    DeleteFileW(wp);
}

static int RunServer(int fixedPort) {
    HANDLE inst = CreateMutexW(nullptr, FALSE, TS_SERVER_INST);
    if (inst && GetLastError() == ERROR_ALREADY_EXISTS) {
        printf("{\"ok\":false,\"error\":\"already running\"}\n");
        return 0;
    }

    g_hStop = CreateEventW(nullptr, TRUE, FALSE, TS_SERVER_STOP);
    if (!g_hStop) return 5;
    ResetEvent(g_hStop);

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { Log("WSAStartup failed"); return 5; }

    g_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_listen == INVALID_SOCKET) { Log("socket failed"); return 5; }

    sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)(fixedPort > 0 ? fixedPort : 0));
    if (bind(g_listen, (sockaddr*)&addr, sizeof(addr)) != 0) {
        Log("bind failed err=%d", WSAGetLastError());
        return 5;
    }
    int alen = sizeof(addr);
    if (getsockname(g_listen, (sockaddr*)&addr, &alen) != 0) return 5;
    int port = ntohs(addr.sin_port);
    if (listen(g_listen, SOMAXCONN) != 0) return 5;

    if (!DbOpen(true) || !DbInitSchema()) return 5;
    PruneOld();
    MakeToken();
    WriteServerJson(port);
    g_startTick = GetTickCount();
    IngestOnce();

    Log("listening 127.0.0.1:%d pid=%lu parent=%lu", port,
        GetCurrentProcessId(), (unsigned long)g_parentPid);

    int rc = 0;
    for (;;) {
        HANDLE hs[2];
        DWORD hn = 0;
        if (g_hParent) hs[hn++] = g_hParent;
        hs[hn++] = g_hStop;

        DWORD w = WaitForMultipleObjects(hn, hs, FALSE, 200);
        if (w != WAIT_TIMEOUT) {
            Log("shutdown signal (wait=%lu)", w);
            break;
        }

        // 每 1 秒增量入库一次（5 × 200ms）
        static int tick = 0;
        if (++tick >= 5) {
            tick = 0;
            int added = IngestOnce();
            if (added > 0) Log("ingested %d", added);
            if (added < 0) rc = 0;   // 读失败不致命，下轮重试
        }

        // 处理所有已排队的连接（非阻塞）
        for (;;) {
            fd_set rs; FD_ZERO(&rs); FD_SET(g_listen, &rs);
            timeval tv = {0, 0};
            if (select(0, &rs, nullptr, nullptr, &tv) <= 0) break;
            SOCKET c = accept(g_listen, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            HandleClient(c);
            closesocket(c);
        }
    }

    RemoveServerJson();
    if (g_db) { sqlite3_close(g_db); g_db = nullptr; }
    if (g_listen != INVALID_SOCKET) { closesocket(g_listen); g_listen = INVALID_SOCKET; }
    WSACleanup();
    Log("stopped rc=%d", rc);
    return rc;
}

// ---------- CLI ----------
static int CliQuery(const char* range) {
    RangeSpec rs;
    if (!ResolveRange(range, rs)) {
        printf("{\"ok\":false,\"error\":\"unknown range\"}\n");
        return 1;
    }
    if (!DbOpen(true) || !DbInitSchema()) {
        printf("{\"ok\":false,\"error\":\"db open failed\"}\n");
        return 1;
    }
    std::string s = QueryJson(rs);
    printf("%s\n", s.c_str());
    fflush(stdout);
    sqlite3_close(g_db);
    g_db = nullptr;
    return 0;
}

static int CliIngestOnce() {
    if (!DbOpen(true) || !DbInitSchema()) {
        printf("{\"ok\":false,\"error\":\"db open failed\"}\n");
        return 1;
    }
    int added = IngestOnce();
    printf("{\"ok\":%s,\"added\":%d,\"offset\":%lld}\n",
           added >= 0 ? "true" : "false", added, MetaGetInt("ingest_offset", 0));
    fflush(stdout);
    sqlite3_close(g_db);
    g_db = nullptr;
    return added >= 0 ? 0 : 1;
}

static int CliReset() {
    if (!DbOpen(true) || !DbInitSchema()) {
        printf("{\"ok\":false,\"error\":\"db open failed\"}\n");
        return 1;
    }
    ResetAll();
    printf("{\"ok\":true}\n");
    fflush(stdout);
    sqlite3_close(g_db);
    g_db = nullptr;
    return 0;
}

int main(int argc, char** argv) {
    if (!TsDataDir(g_dir, MAX_PATH)) return 2;

    const char* query = nullptr;
    bool ingestOnce = false, doReset = false, doStop = false;
    DWORD parentPid = 0;
    int fixedPort = 0;

    for (int i = 1; i < argc; ++i) {
        if (_stricmp(argv[i], "--query") == 0 && i + 1 < argc) query = argv[++i];
        else if (_stricmp(argv[i], "--ingest-once") == 0) ingestOnce = true;
        else if (_stricmp(argv[i], "--reset") == 0) doReset = true;
        else if (_stricmp(argv[i], "--stop") == 0) doStop = true;
        else if (_stricmp(argv[i], "--parent") == 0 && i + 1 < argc) parentPid = (DWORD)strtoul(argv[++i], nullptr, 10);
        else if (_stricmp(argv[i], "--port") == 0 && i + 1 < argc) fixedPort = atoi(argv[++i]);
    }

    if (doStop) {
        HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, TS_SERVER_STOP);
        if (!ev) { printf("{\"ok\":false,\"error\":\"server not running\"}\n"); return 1; }
        SetEvent(ev);
        CloseHandle(ev);
        printf("{\"ok\":true}\n");
        return 0;
    }
    if (query) return CliQuery(query);
    if (ingestOnce) return CliIngestOnce();
    if (doReset) return CliReset();

    if (parentPid) {
        g_parentPid = parentPid;
        g_hParent = OpenProcess(SYNCHRONIZE, FALSE, parentPid);
        if (!g_hParent) {
            Log("parent %lu not found, exit", (unsigned long)parentPid);
            return 6;
        }
    }
    return RunServer(fixedPort);
}
