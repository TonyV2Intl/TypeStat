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
#include <sddl.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <string>
#include <vector>
#include "common.h"
#include "pipe_proto.h"
#include "sqlite3.h"

#define TS_SERVER_VER "0.6.0"
#define TS_RETENTION_DAYS 365

// ---------- 全局 ----------
static wchar_t  g_dir[MAX_PATH];       // 数据目录（events/db/server.json）
static wchar_t  g_exeDir[MAX_PATH];    // 安装目录（config.ini 与各二进制所在处）
static sqlite3* g_db = nullptr;
static SOCKET   g_listen = INVALID_SOCKET;
static HANDLE   g_hStop = nullptr;
static HANDLE   g_hParent = nullptr;
static DWORD    g_parentPid = 0;
static char     g_token[33] = {0};
static DWORD    g_startTick = 0;
static char     g_lastIngest[32] = "-";
static int      g_lastAdded = 0;

// 命名管道实时通知（第 3 轮）：定义在下方，IngestOnce/SetPaused 调用
static void PipeKick(bool stateChange);
static void PipeKickAdded(int added);
static void PipeStart();
static void PipeStop();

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
        // 按应用详情（/api/app）走 (app, day)，避免在"全部"范围上全表扫描
        "CREATE INDEX IF NOT EXISTS idx_buckets_app_day ON buckets(app, day);"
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

static int RetentionDays() {
    long long v = MetaGetInt("retention_days", TS_RETENTION_DAYS);
    if (v < 30) v = 30;
    if (v > 3650) v = 3650;
    return (int)v;
}

static void PruneOld() {
    int days = RetentionDays();
    char sql[192];
    sprintf_s(sql, "DELETE FROM buckets WHERE day < "
                   "strftime('%%Y-%%m-%%d','now','localtime','-%d day');", days);
    int n = sqlite3_exec(g_db, sql, nullptr, nullptr, nullptr);
    if (n == SQLITE_OK) {
        int del = sqlite3_changes(g_db);
        if (del > 0) Log("pruned %d bucket row(s) older than %d days", del, days);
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

        SYSTEMTIME local{};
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
    if (added > 0) PipeKickAdded(added);

    SYSTEMTIME st2; GetLocalTime(&st2);
    sprintf_s(g_lastIngest, "%02d:%02d:%02d", st2.wHour, st2.wMinute, st2.wSecond);
    return added;
}

// ---------- 命名管道实时通知（第 3 轮） ----------
// 服务端：只发不收；每个连接一条消息 = 一行 JSON（仅序号/计数，无内容）。
// 入库 added>0 或暂停/设置变更时 PipeKick；通知线程做 250ms 合并后广播。
static CRITICAL_SECTION        g_pipeCs;
static bool                    g_pipeCsInit = false;
static HANDLE                  g_pipeKick = nullptr;      // auto-reset
static HANDLE                  g_pipeStop = nullptr;      // manual-reset
static HANDLE                  g_pipeListenThread = nullptr;
static HANDLE                  g_pipeNotifyThread = nullptr;
static PSECURITY_DESCRIPTOR    g_pipeSd = nullptr;
static std::vector<HANDLE>     g_pipeClients;
static volatile LONG           g_pipePending = 0;
static volatile LONG           g_pipeSeq = 0;
static volatile LONG           g_pipeAdded = 0;
static volatile LONG           g_pipeStateEv = 0;

// 统计服务端唯一入库触发点：只记录“本轮新增条数”，不含任何内容
static void PipeKickAdded(int added) {
    InterlockedExchange(&g_pipeAdded, added);
    PipeKick(false);
}

static void PipeKick(bool stateChange) {
    if (!g_pipeKick) return;
    if (stateChange) InterlockedExchange(&g_pipeStateEv, 1);
    InterlockedExchange(&g_pipePending, 1);
    SetEvent(g_pipeKick);
}

static void PipeBroadcast() {
    if (!g_pipeCsInit) return;
    LONG seq = InterlockedIncrement(&g_pipeSeq);
    LONG added = InterlockedExchange(&g_pipeAdded, 0);
    bool state = InterlockedExchange(&g_pipeStateEv, 0) != 0;
    char msg[192];
    int n = sprintf_s(msg, sizeof(msg),
        "{\"v\":%d,\"ev\":\"%s\",\"seq\":%ld,\"added\":%ld,\"tick\":%lu}\n",
        TS_LIVE_PIPE_VER, state ? "state" : "stats", seq, added,
        (unsigned long)GetTickCount());
    if (n <= 0) return;

    EnterCriticalSection(&g_pipeCs);
    for (size_t i = 0; i < g_pipeClients.size();) {
        DWORD wr = 0;
        BOOL ok = WriteFile(g_pipeClients[i], msg, (DWORD)n, &wr, nullptr);
        if (!ok || wr != (DWORD)n) {
            CloseHandle(g_pipeClients[i]);
            g_pipeClients.erase(g_pipeClients.begin() + (ptrdiff_t)i);
            Log("pipe client dropped (%lu left)", (unsigned long)g_pipeClients.size());
        } else {
            ++i;
        }
    }
    LeaveCriticalSection(&g_pipeCs);
}

static DWORD WINAPI PipeNotifyProc(LPVOID) {
    for (;;) {
        HANDLE hs[2] = { g_pipeKick, g_pipeStop };
        DWORD w = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
        if (w != WAIT_OBJECT_0) break;
        Sleep(TS_LIVE_COALESCE_MS);              // 200–500ms 合并窗口
        ResetEvent(g_pipeKick);
        if (!InterlockedExchange(&g_pipePending, 0)) continue;
        PipeBroadcast();
    }
    return 0;
}

static DWORD WINAPI PipeListenProc(LPVOID) {
    while (WaitForSingleObject(g_pipeStop, 0) != WAIT_OBJECT_0) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = g_pipeSd;
        sa.bInheritHandle = FALSE;
        // 已断开的 UI 只有在写失败时才能被发现；旧连接会先留在列表里等待清理。
        // 因此 OS 实例数不能卡在 8（否则第 9 个 UI 启动时 CreateNamedPipe 会因
        // ERROR_PIPE_BUSY 失败并持续回退轮询）；连接列表仍由下方上限 8 控住，
        // 超出时关闭最旧句柄，监听实例数与句柄占用保持有界。
        HANDLE p = CreateNamedPipeW(TS_LIVE_PIPE_NAME, PIPE_ACCESS_OUTBOUND,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            PIPE_UNLIMITED_INSTANCES, 4096, 4096, 0, &sa);
        if (p == INVALID_HANDLE_VALUE) {
            Log("pipe create failed err=%lu", GetLastError());
            if (WaitForSingleObject(g_pipeStop, 1000) == WAIT_OBJECT_0) break;
            continue;
        }
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ov.hEvent) { CloseHandle(p); WaitForSingleObject(g_pipeStop, 500); continue; }
        BOOL ok = ConnectNamedPipe(p, &ov);
        DWORD err = GetLastError();
        bool connected = false, stopped = false;
        if (ok || err == ERROR_PIPE_CONNECTED) {
            connected = true;
        } else if (err == ERROR_IO_PENDING) {
            HANDLE hs[2] = { ov.hEvent, g_pipeStop };
            DWORD w = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
            if (w == WAIT_OBJECT_0) {
                DWORD got = 0;
                if (GetOverlappedResult(p, &ov, &got, FALSE)) connected = true;
            } else {
                CancelIoEx(p, &ov);
                GetOverlappedResult(p, &ov, nullptr, TRUE);
                stopped = true;
            }
        }
        CloseHandle(ov.hEvent);
        if (stopped) { CloseHandle(p); break; }
        if (!connected) {
            CloseHandle(p);
            WaitForSingleObject(g_pipeStop, 200);
            continue;
        }
        EnterCriticalSection(&g_pipeCs);
        if (g_pipeClients.size() >= 8) {
            CloseHandle(g_pipeClients.front());
            g_pipeClients.erase(g_pipeClients.begin());
        }
        g_pipeClients.push_back(p);
        size_t nClients = g_pipeClients.size();
        LeaveCriticalSection(&g_pipeCs);
        Log("pipe client connected (%lu)", (unsigned long)nClients);
    }
    return 0;
}

static bool BuildPipeSd() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    DWORD len = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &len);
    std::vector<unsigned char> buf(len);
    bool ok = len > 0 &&
              GetTokenInformation(tok, TokenUser, buf.data(), len, &len) != 0;
    CloseHandle(tok);
    if (!ok) return false;
    TOKEN_USER* tu = (TOKEN_USER*)buf.data();
    LPWSTR sidStr = nullptr;
    if (!ConvertSidToStringSidW(tu->User.Sid, &sidStr)) return false;
    wchar_t sddl[256];
    swprintf_s(sddl, 256, L"D:P(A;;GA;;;%s)(A;;GA;;;SY)", sidStr);
    LocalFree(sidStr);
    return ConvertStringSecurityDescriptorToSecurityDescriptorW(
               sddl, SDDL_REVISION_1, &g_pipeSd, nullptr) != 0 && g_pipeSd;
}

static void PipeStart() {
    if (!g_pipeCsInit) {
        InitializeCriticalSection(&g_pipeCs);
        g_pipeCsInit = true;
    }
    g_pipeKick = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_pipeStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_pipeKick || !g_pipeStop) {
        Log("pipe init failed (events)");
        return;
    }
    if (!BuildPipeSd()) {
        // 不能降级为 Everyone 打开：拿不到当前用户 SID 就不开管道，UI 走轮询
        Log("pipe init failed (security descriptor)");
        CloseHandle(g_pipeKick); g_pipeKick = nullptr;
        CloseHandle(g_pipeStop); g_pipeStop = nullptr;
        return;
    }
    g_pipeListenThread = CreateThread(nullptr, 0, PipeListenProc, nullptr, 0, nullptr);
    g_pipeNotifyThread = CreateThread(nullptr, 0, PipeNotifyProc, nullptr, 0, nullptr);
    Log("pipe listening name=TypeStatUI (current user only, no remote)");
}

static void PipeStop() {
    if (g_pipeStop) SetEvent(g_pipeStop);
    if (g_pipeKick) SetEvent(g_pipeKick);
    if (g_pipeNotifyThread) { WaitForSingleObject(g_pipeNotifyThread, 1500); CloseHandle(g_pipeNotifyThread); g_pipeNotifyThread = nullptr; }
    if (g_pipeListenThread) { WaitForSingleObject(g_pipeListenThread, 1500); CloseHandle(g_pipeListenThread); g_pipeListenThread = nullptr; }
    if (g_pipeCsInit) {
        EnterCriticalSection(&g_pipeCs);
        for (HANDLE c : g_pipeClients) if (c) CloseHandle(c);
        g_pipeClients.clear();
        LeaveCriticalSection(&g_pipeCs);
    }
    if (g_pipeKick) { CloseHandle(g_pipeKick); g_pipeKick = nullptr; }
    if (g_pipeStop) { CloseHandle(g_pipeStop); g_pipeStop = nullptr; }
    if (g_pipeSd) { LocalFree(g_pipeSd); g_pipeSd = nullptr; }
    if (g_pipeCsInit) { DeleteCriticalSection(&g_pipeCs); g_pipeCsInit = false; }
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

// ---------- 按应用详情（/api/app） ----------
// 事件入库时进程名已小写化且只含 [a-z0-9._-]，这里按同一集合校验，杜绝拼 SQL 之外的意外字符。
static bool ValidAppName(const std::string& s) {
    if (s.empty() || s.size() > 40) return false;
    for (unsigned char c : s) {
        bool okc = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                   c == '.' || c == '_' || c == '-';
        if (!okc) return false;
    }
    return true;
}

// 返回单个应用在指定范围内的合计与按天明细。days 只含"有记录的天"，补齐空天交给 UI。
static std::string QueryAppJson(const std::string& app, const RangeSpec& rs) {
    std::string s;
    char from[16], to[16];
    DayStr(rs.from, from);
    DayStr(rs.to, to);

    Appendf(s, "{\"ok\":true,\"app\":\"%s\",\"range\":\"%s\",\"from\":\"%s\",\"to\":\"%s\",",
            app.c_str(), rs.label, from, to);

    std::string sql = std::string("SELECT ") + kAggCols +
                      " FROM buckets WHERE app=?1 AND day>=?2 AND day<=?3";
    sqlite3_stmt* st = nullptr;
    Appendf(s, "\"totals\":{");
    if (sqlite3_prepare_v2(g_db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, app.c_str(), (int)app.size(), SQLITE_STATIC);
        sqlite3_bind_text(st, 2, from, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, to, -1, SQLITE_STATIC);
        if (sqlite3_step(st) == SQLITE_ROW) AppendAggFields(s, st, 0);
        sqlite3_finalize(st);
    }
    Appendf(s, "},");

    Appendf(s, "\"days\":[");
    sql = std::string("SELECT day,") + kAggCols +
          " FROM buckets WHERE app=?1 AND day>=?2 AND day<=?3 GROUP BY day ORDER BY day ASC";
    if (sqlite3_prepare_v2(g_db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, app.c_str(), (int)app.size(), SQLITE_STATIC);
        sqlite3_bind_text(st, 2, from, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, to, -1, SQLITE_STATIC);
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
    case 409: return "Conflict";
    case 500: return "Internal Server Error";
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

static bool UrlDecode(const std::string& in, std::string& out) {
    out.clear();
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%') {
            if (i + 2 >= in.size() ||
                !isxdigit((unsigned char)in[i + 1]) || !isxdigit((unsigned char)in[i + 2]))
                return false;
            char hex[3] = {in[i + 1], in[i + 2], 0};
            out += (char)strtol(hex, nullptr, 16);
            i += 2;
        } else if (in[i] == '+') {
            out += ' ';
        } else {
            out += in[i];
        }
    }
    return true;
}

static bool ParseQuery(const std::string& target, std::string& path,
                       std::string& range, std::string& name) {
    size_t q = target.find('?');
    path = (q == std::string::npos) ? target : target.substr(0, q);
    range = "today";
    name.clear();
    if (q == std::string::npos) return true;
    std::string qs = target.substr(q + 1);
    size_t p = 0;
    while (p <= qs.size()) {
        size_t amp = qs.find('&', p);
        std::string kv = qs.substr(p, amp == std::string::npos ? std::string::npos : amp - p);
        size_t eq = kv.find('=');
        if (eq != std::string::npos) {
            std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
            if (k == "range") range = v;
            else if (k == "name") UrlDecode(v, name);
        }
        if (amp == std::string::npos) break;
        p = amp + 1;
    }
    return true;
}

// ---------- 设置：白名单 / 保留期 / 暂停 / 开机自启 ----------
// 单一写者原则：所有设置改动都走这里，UI 不直接碰 config.ini。
static HANDLE      g_cfgMtx = nullptr;
static HANDLE      g_shMap  = nullptr;
static TsShared*   g_sh     = nullptr;

static void ConfigPath(wchar_t* out, size_t cch) {
    swprintf_s(out, cch, L"%s\\%s", g_exeDir[0] ? g_exeDir : g_dir, TS_CONFIG_NAME);
}

static void SharedAttach() {
    if (g_sh) return;
    g_shMap = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, TS_SHARED_NAME);
    if (!g_shMap) return;
    g_sh = (TsShared*)MapViewOfFile(g_shMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(TsShared));
    if (g_sh && g_sh->magic != TS_SHARED_MAGIC) g_sh = nullptr;
}

static bool PausedNow() {
    SharedAttach();
    if (g_sh) return g_sh->paused != 0;
    return MetaGetInt("paused", 0) != 0;
}

static void SetPaused(bool on) {
    MetaSetInt("paused", on ? 1 : 0);
    SharedAttach();
    if (g_sh) g_sh->paused = on ? 1 : 0;
    Log("paused=%d", (int)on);
    PipeKick(true);                 // 暂停/恢复也实时通知 UI（走管道或回退轮询）
}

// 读 [whitelist] 段；文件不存在时返回默认名单（与加载器保持一致）
static bool ConfigReadList(std::vector<std::string>& out) {
    out.clear();
    wchar_t path[MAX_PATH]; ConfigPath(path, MAX_PATH);
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        out = {"chrome.exe", "msedge.exe", "notepad.exe", "winword.exe"};
        return false;
    }
    char buf[8192] = {0};
    DWORD got = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);

    std::string all(buf, got), cur;
    bool inWl = false;
    for (size_t i = 0; i <= all.size(); ++i) {
        char c = (i < all.size()) ? all[i] : '\n';
        if (c == '\r') continue;
        if (c != '\n') { cur += c; continue; }
        std::string line = cur; cur.clear();
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos) continue;
        line.erase(0, a);
        if (!line.empty() && line[0] == '[') { inWl = (_stricmp(line.c_str(), "[whitelist]") == 0); continue; }
        if (!inWl || line[0] == '#' || line[0] == ';') continue;
        size_t eq = line.find_first_of("= \t");
        if (eq != std::string::npos) line.erase(eq);
        for (auto& ch : line) ch = (char)tolower((unsigned char)ch);
        if (!line.empty() && out.size() < TS_WL_MAX) out.push_back(line);
    }
    return true;
}

// 新应用处理模式（[general] newapp）：
//   auto   = 所有应用自动纳入统计
//   notify = 未在名单内时弹气泡提醒，点击加入
//   off    = 仅统计名单内应用，不提醒
static const char* kNewAppModes[] = {"auto", "notify", "off"};

static bool NewAppModeValid(const std::string& m) {
    for (const char* v : kNewAppModes) if (m == v) return true;
    return false;
}

// 读 [general] 段：newapp / proxy / mirror 一起取，避免同一文件读三遍
static void ConfigReadGeneral(std::string& mode, std::string& proxy, std::string& mirror) {
    mode = "notify";
    proxy.clear();
    mirror.clear();
    wchar_t path[MAX_PATH]; ConfigPath(path, MAX_PATH);
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    char buf[8192] = {0};
    DWORD got = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);

    std::string all(buf, got), cur;
    bool inGeneral = false;
    for (size_t i = 0; i <= all.size(); ++i) {
        char c = (i < all.size()) ? all[i] : '\n';
        if (c == '\r') continue;
        if (c != '\n') { cur += c; continue; }
        std::string line = cur; cur.clear();
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos) continue;
        line.erase(0, a);
        if (line[0] == '[') { inGeneral = (_stricmp(line.c_str(), "[general]") == 0); continue; }
        if (!inGeneral || line[0] == '#' || line[0] == ';') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(0, 1);
        while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
        for (auto& ch : k) ch = (char)tolower((unsigned char)ch);
        if (k == "newapp" && NewAppModeValid(v)) mode = v;
        else if (k == "proxy") proxy = v;
        else if (k == "mirror") mirror = v;
    }
}

static std::string ConfigReadNewApp() {
    std::string mode, proxy, mirror;
    ConfigReadGeneral(mode, proxy, mirror);
    return mode;
}

static std::string ConfigReadProxy() {
    std::string mode, proxy, mirror;
    ConfigReadGeneral(mode, proxy, mirror);
    return proxy;
}

// 更新镜像源：空 = 没设置过（按 gh-proxy 处理），未知值同样回落到默认，
// 免得手改配置写错一个字符就再也检查不到更新。
static std::string ConfigReadMirror() {
    std::string mode, proxy, mirror;
    ConfigReadGeneral(mode, proxy, mirror);
    static const char* kIds[] = {"ghproxy", "ghfast", "ghproxy.net", "gh.llkk",
                                 "gitmirror", "jsdelivr", "github"};
    for (const char* id : kIds) if (mirror == id) return mirror;
    return "ghproxy";
}

static bool MirrorValid(const std::string& m) {
    static const char* kIds[] = {"ghproxy", "ghfast", "ghproxy.net", "gh.llkk",
                                 "gitmirror", "jsdelivr", "github"};
    if (m.empty()) return true;
    for (const char* id : kIds) if (m == id) return true;
    return false;
}

// 代理地址只接受 host:port（可选 http:// 前缀）。WinHTTP 不支持 SOCKS，
// 这里不装作支持：填 socks 会在设置页被明确拒绝。
static bool CleanProxy(std::string& s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(0, 1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    if (s.empty()) return true;
    if (s.size() > 64) return false;
    if (s.rfind("http://", 0) == 0) s.erase(0, 7);
    if (s.find("://") != std::string::npos) return false;
    if (s.find('/') != std::string::npos || s.find('@') != std::string::npos) return false;

    size_t colon = s.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= s.size()) return false;
    int port = atoi(s.c_str() + colon + 1);
    if (port < 1 || port > 65535) return false;
    for (size_t i = 0; i < colon; ++i) {
        char c = s[i];
        bool okc = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '.' || c == '-' ||
                   c == '_' || c == '[' || c == ']';
        if (!okc) return false;
    }
    return true;
}

static bool ConfigWrite(const std::vector<std::string>& list, const std::string& newapp,
                        const std::string& proxy, const std::string& mirror) {
    wchar_t path[MAX_PATH]; ConfigPath(path, MAX_PATH);
    std::string s = "# TypeStat 配置\r\n"
                    "# newapp: auto=自动统计所有应用 / notify=新应用提醒 / off=仅统计名单\r\n"
                    "# proxy:  检查更新用的 HTTP 代理，如 127.0.0.1:7890；留空直连\r\n"
                    "# mirror: 更新镜像源（ghproxy/ghfast/ghproxy.net/gh.llkk/gitmirror/jsdelivr/github）\r\n"
                    "[general]\r\n"
                    "newapp=" + newapp + "\r\n"
                    "proxy=" + proxy + "\r\n"
                    "mirror=" + mirror + "\r\n"
                    "\r\n"
                    "# 一行一个 exe 名，不区分大小写；在设置页修改后立即生效\r\n"
                    "[whitelist]\r\n";
    for (const auto& e : list) { s += e; s += "\r\n"; }

    wchar_t tmp[MAX_PATH];
    swprintf_s(tmp, MAX_PATH, L"%s.tmp", path);
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    WriteFile(h, s.data(), (DWORD)s.size(), &w, nullptr);
    CloseHandle(h);
    return MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

static bool ConfigWriteList(const std::vector<std::string>& list) {
    return ConfigWrite(list, ConfigReadNewApp(), ConfigReadProxy(), ConfigReadMirror());
}

static bool ConfigWriteNewApp(const std::string& mode) {
    std::vector<std::string> wl;
    ConfigReadList(wl);
    return ConfigWrite(wl, mode, ConfigReadProxy(), ConfigReadMirror());
}

static bool ConfigWriteProxy(const std::string& proxy) {
    std::vector<std::string> wl;
    ConfigReadList(wl);
    return ConfigWrite(wl, ConfigReadNewApp(), proxy, ConfigReadMirror());
}

static bool ConfigWriteMirror(const std::string& mirror) {
    std::vector<std::string> wl;
    ConfigReadList(wl);
    return ConfigWrite(wl, ConfigReadNewApp(), ConfigReadProxy(), mirror);
}

// 白名单字符集：小写字母、数字、点、下划线、连字符；必须短于事件里的 12 字节
static bool CleanExe(std::string& s) {
    if (s.empty() || s.size() > 31) return false;
    for (auto& c : s) {
        c = (char)tolower((unsigned char)c);
        bool okc = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!okc) return false;
    }
    return s.find('.') != std::string::npos;
}

// ---------- 开机自启 ----------
static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

static bool RunKeyValue(std::wstring& val) {
    wchar_t buf[MAX_PATH * 2] = {0};
    DWORD cb = sizeof(buf) - sizeof(wchar_t);
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, L"TypeStat", RRF_RT_REG_SZ, nullptr, buf, &cb) != ERROR_SUCCESS)
        return false;
    val = buf;
    return !val.empty();
}

static bool TaskExists() {
    wchar_t cmd[] = L"schtasks /query /tn TypeStat";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi)) return false;
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, 2500) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else { TerminateProcess(pi.hProcess, 1); code = 1; }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return code == 0;
}

static bool TaskDelete() {
    wchar_t cmd[] = L"schtasks /delete /tn TypeStat /f";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi)) return false;
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, 4000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else { TerminateProcess(pi.hProcess, 1); code = 1; }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return code == 0;
}

static const char* AutostartMode() {
    std::wstring v;
    if (RunKeyValue(v)) return "run";
    if (TaskExists()) return "task";
    return "none";
}

static bool AutostartEnable(std::string& err) {
    if (TaskExists()) return true;   // 计划任务已经能自启，不再重复注册
    wchar_t exe[MAX_PATH];
    swprintf_s(exe, MAX_PATH, L"%s\\TypeStatLoader.exe", g_exeDir[0] ? g_exeDir : g_dir);
    wchar_t val[MAX_PATH + 8];
    swprintf_s(val, MAX_PATH + 8, L"\"%s\"", exe);
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &k, nullptr) != ERROR_SUCCESS) {
        err = "无法写入注册表 Run 键";
        return false;
    }
    LONG rc = RegSetValueExW(k, L"TypeStat", 0, REG_SZ, (const BYTE*)val,
                             (DWORD)((wcslen(val) + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    if (rc != ERROR_SUCCESS) { err = "写入 Run 键失败"; return false; }
    return true;
}

static bool AutostartDisable(std::string& err) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
        RegDeleteValueW(k, L"TypeStat");
        RegCloseKey(k);
    }
    if (TaskExists()) {
        if (!TaskDelete()) {
            err = "计划任务需要管理员权限删除，请以管理员身份运行安装脚本的 -NoAutoStart";
            return false;
        }
    }
    return true;
}

// ---------- 极简 JSON 取值（只处理本接口自己的请求体） ----------
static bool JsonStrField(const std::string& b, const char* key, std::string& out) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = b.find(pat);
    if (p == std::string::npos) return false;
    p = b.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    p = b.find('"', p);
    if (p == std::string::npos) return false;
    size_t e = b.find('"', p + 1);
    if (e == std::string::npos) return false;
    out = b.substr(p + 1, e - p - 1);
    return true;
}

static bool JsonBoolField(const std::string& b, const char* key, bool& out) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = b.find(pat);
    if (p == std::string::npos) return false;
    p = b.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    size_t v = b.find_first_not_of(" \t\r\n", p + 1);
    if (v == std::string::npos) return false;
    if (b.compare(v, 4, "true") == 0) { out = true; return true; }
    if (b.compare(v, 5, "false") == 0) { out = false; return true; }
    return false;
}

static bool JsonIntField(const std::string& b, const char* key, int& out) {
    std::string pat = std::string("\"") + key + "\"";
    size_t p = b.find(pat);
    if (p == std::string::npos) return false;
    p = b.find(':', p + pat.size());
    if (p == std::string::npos) return false;
    out = atoi(b.c_str() + p + 1);
    return true;
}

static std::string SettingsJson() {
    std::vector<std::string> wl;
    ConfigReadList(wl);
    const char* mode = AutostartMode();
    std::string newapp = ConfigReadNewApp();
    std::string proxy = ConfigReadProxy();
    std::string mirror = ConfigReadMirror();
    std::string s;
    Appendf(s, "{\"ok\":true,\"paused\":%s,\"retention_days\":%d,"
               "\"autostart\":{\"enabled\":%s,\"mode\":\"%s\"},\"newapp\":\"%s\","
               "\"proxy\":\"%s\",\"mirror\":\"%s\",\"whitelist\":[",
            PausedNow() ? "true" : "false", RetentionDays(),
            strcmp(mode, "none") ? "true" : "false", mode, newapp.c_str(), proxy.c_str(),
            mirror.c_str());
    for (size_t i = 0; i < wl.size(); ++i)
        Appendf(s, "%s\"%s\"", i ? "," : "", wl[i].c_str());
    Appendf(s, "]}");
    return s;
}

static void ResetAll() {
    if (!g_db) return;
    sqlite3_exec(g_db, "DELETE FROM buckets;", nullptr, nullptr, nullptr);
    MetaSetInt("ingest_offset", 0);
    TruncateEvents();
    PipeKick(true);
}

static void HandleClient(SOCKET c) {
    std::string req;
    char buf[4096];
    DWORD t0 = GetTickCount();
    size_t hdr = std::string::npos, need = 0;
    while (req.size() < 65536 && GetTickCount() - t0 < 1500) {
        int n = recv(c, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, (size_t)n);
        if (hdr == std::string::npos) {
            hdr = req.find("\r\n\r\n");
            if (hdr != std::string::npos) {
                std::string cl = HeaderValue(req.substr(0, hdr), "Content-Length");
                long v = atol(cl.c_str());
                if (v < 0) v = 0;
                need = hdr + 4 + (size_t)v;
            }
        }
        if (hdr != std::string::npos && req.size() >= need) break;
    }
    if (req.empty()) return;

    char method[8] = {0}, target[1024] = {0};
    if (sscanf(req.c_str(), "%7s %1023s", method, target) != 2) {
        Respond(c, 400, "{\"ok\":false,\"error\":\"bad request\"}");
        return;
    }

    std::string path, range, appName;
    ParseQuery(target, path, range, appName);

    std::string body;
    {
        size_t hp = req.find("\r\n\r\n");
        if (hp != std::string::npos) body = req.substr(hp + 4);
    }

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
                MetaGetInt("ingest_offset", 0), g_lastIngest, g_lastAdded, RetentionDays());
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

    if (path == "/api/app") {
        if (!isGet) { Respond(c, 405, "{\"ok\":false,\"error\":\"method\"}"); return; }
        if (!ValidAppName(appName)) {
            Respond(c, 400, "{\"ok\":false,\"error\":\"invalid name\"}");
            return;
        }
        RangeSpec rs;
        if (!ResolveRange(range.c_str(), rs)) {
            Respond(c, 400, "{\"ok\":false,\"error\":\"unknown range\"}");
            return;
        }
        Respond(c, 200, QueryAppJson(appName, rs));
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

    if (path == "/api/settings" || path.rfind("/api/settings/", 0) == 0) {
        if (HeaderValue(req, "X-TypeStat-Token") != g_token) {
            Respond(c, 401, "{\"ok\":false,\"error\":\"token\"}");
            return;
        }
        if (path == "/api/settings") {
            if (!isGet) { Respond(c, 405, "{\"ok\":false,\"error\":\"method\"}"); return; }
            Respond(c, 200, SettingsJson());
            return;
        }
        if (!isPost) { Respond(c, 405, "{\"ok\":false,\"error\":\"method\"}"); return; }

        if (g_cfgMtx) WaitForSingleObject(g_cfgMtx, 1500);

        if (path == "/api/settings/whitelist") {
            std::vector<std::string> wl;
            ConfigReadList(wl);
            std::string name;
            if (JsonStrField(body, "add", name)) {
                if (!CleanExe(name)) {
                    if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
                    Respond(c, 400, "{\"ok\":false,\"error\":\"invalid name\"}");
                    return;
                }
                bool dup = false;
                for (auto& e : wl) if (e == name) dup = true;
                if (!dup) {
                    if (wl.size() >= TS_WL_MAX) {
                        if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
                        Respond(c, 409, "{\"ok\":false,\"error\":\"whitelist full\"}");
                        return;
                    }
                    wl.push_back(name);
                }
            } else if (JsonStrField(body, "remove", name)) {
                CleanExe(name);
                for (size_t i = 0; i < wl.size(); ++i) {
                    if (wl[i] == name) { wl.erase(wl.begin() + i); break; }
                }
            } else {
                if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
                Respond(c, 400, "{\"ok\":false,\"error\":\"need add or remove\"}");
                return;
            }
            bool ok = ConfigWriteList(wl);
            if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
            if (!ok) {
                Respond(c, 500, "{\"ok\":false,\"error\":\"write config failed\"}");
                return;
            }
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, TS_RELOAD_EVENT);
            if (ev) { SetEvent(ev); CloseHandle(ev); }
            Log("whitelist changed: %d entries", (int)wl.size());
            Respond(c, 200, SettingsJson());
            return;
        }

        if (path == "/api/settings/retention") {
            int days = 0;
            if (!JsonIntField(body, "days", days) || days < 30 || days > 3650) {
                if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
                Respond(c, 400, "{\"ok\":false,\"error\":\"days out of range\"}");
                return;
            }
            MetaSetInt("retention_days", days);
            PruneOld();
            if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
            Log("retention=%d days", days);
            Respond(c, 200, SettingsJson());
            return;
        }

        if (path == "/api/settings/newapp") {
            std::string mode;
            if (!JsonStrField(body, "mode", mode) || !NewAppModeValid(mode)) {
                if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
                Respond(c, 400, "{\"ok\":false,\"error\":\"mode must be auto|notify|off\"}");
                return;
            }
            bool ok = ConfigWriteNewApp(mode);
            if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
            if (!ok) {
                Respond(c, 500, "{\"ok\":false,\"error\":\"write config failed\"}");
                return;
            }
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, TS_RELOAD_EVENT);
            if (ev) { SetEvent(ev); CloseHandle(ev); }
            Log("newapp mode=%s", mode.c_str());
            Respond(c, 200, SettingsJson());
            return;
        }

        if (path == "/api/settings/proxy") {
            std::string proxy;
            if (!JsonStrField(body, "proxy", proxy)) {
                if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
                Respond(c, 400, "{\"ok\":false,\"error\":\"need proxy\"}");
                return;
            }
            if (!CleanProxy(proxy)) {
                if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
                Respond(c, 400, "{\"ok\":false,\"error\":\"proxy must be host:port\"}");
                return;
            }
            bool ok = ConfigWriteProxy(proxy);
            if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
            if (!ok) {
                Respond(c, 500, "{\"ok\":false,\"error\":\"write config failed\"}");
                return;
            }
            Log("proxy=%s", proxy.empty() ? "(none)" : proxy.c_str());
            Respond(c, 200, SettingsJson());
            return;
        }

        if (path == "/api/settings/mirror") {
            std::string mirror;
            if (!JsonStrField(body, "mirror", mirror)) {
                if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
                Respond(c, 400, "{\"ok\":false,\"error\":\"need mirror\"}");
                return;
            }
            if (!MirrorValid(mirror)) {
                if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
                Respond(c, 400, "{\"ok\":false,\"error\":\"unknown mirror\"}");
                return;
            }
            bool ok = ConfigWriteMirror(mirror);
            if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
            if (!ok) {
                Respond(c, 500, "{\"ok\":false,\"error\":\"write config failed\"}");
                return;
            }
            Log("mirror=%s", mirror.c_str());
            Respond(c, 200, SettingsJson());
            return;
        }

        if (path == "/api/settings/pause") {
            bool on = false;
            if (!JsonBoolField(body, "paused", on)) {
                if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
                Respond(c, 400, "{\"ok\":false,\"error\":\"need paused\"}");
                return;
            }
            SetPaused(on);
            if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
            Respond(c, 200, SettingsJson());
            return;
        }

        if (path == "/api/settings/autostart") {
            bool on = false;
            if (!JsonBoolField(body, "enabled", on)) {
                if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
                Respond(c, 400, "{\"ok\":false,\"error\":\"need enabled\"}");
                return;
            }
            std::string err;
            bool ok = on ? AutostartEnable(err) : AutostartDisable(err);
            if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
            if (!ok) {
                std::string j;
                Appendf(j, "{\"ok\":false,\"error\":\"%s\"}", err.c_str());
                Respond(c, 409, j);
                return;
            }
            Log("autostart=%d", (int)on);
            Respond(c, 200, SettingsJson());
            return;
        }

        if (g_cfgMtx) ReleaseMutex(g_cfgMtx);
        Respond(c, 404, "{\"ok\":false,\"error\":\"not found\"}");
        return;
    }

    if (path == "/" || path == "/index.html") {
        Respond(c, 200,
            "<!doctype html><meta charset=\"utf-8\"><title>TypeStat</title>"
            "<body style=\"font:14px/1.6 system-ui;padding:2em\">"
            "<h1>TypeStat server " TS_SERVER_VER "</h1>"
            "<p>统计 API 已就绪：<code>/api/summary?range=today|yesterday|7d|30d|all</code>"
            "<code>/api/app?name=x.exe&amp;range=7d|30d|all</code></p>"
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

    sockaddr_in addr{};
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
    g_cfgMtx = CreateMutexW(nullptr, FALSE, TS_CONFIG_MUTEX);
    PruneOld();
    // 把上次会话的暂停状态同步到共享内存，避免重启后"界面显示暂停、实际在计数"
    SetPaused(MetaGetInt("paused", 0) != 0);
    MakeToken();
    WriteServerJson(port);
    g_startTick = GetTickCount();
    PipeStart();                    // 管道服务端先就绪，再触发首轮入库通知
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

    PipeStop();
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
    {
        wchar_t self[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            wchar_t* slash = wcsrchr(self, L'\\');
            if (slash) { *slash = 0; wcscpy_s(g_exeDir, MAX_PATH, self); }
        }
    }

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

// GUI 子系统入口：服务端由加载器以隐藏窗口方式拉起，控制台子系统会闪一下黑框。
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) { return main(__argc, __argv); }
