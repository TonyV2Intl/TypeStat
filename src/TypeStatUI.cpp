// TypeStatUI.cpp —— 统计界面（v0.3，原生 Win32 + GDI+）
//
// 定位（S9 决策）：
//   * 独立进程，不参与采集，不持有数据库；关闭它不影响 loader / server。
//   * 只通过 Server 的 loopback HTTP API 取数，不直接读 SQLite。
//   * 托盘「查看统计」拉起本进程；单实例，重复拉起会把已有窗口提到前台。
//
// 第一版范围：今日 / 昨日 / 累计 三个主数字、按应用 Top10、7 天柱状图、底部状态栏。
// 设置页（白名单、自启、保留期）留到第二版，因此本版没有任何写操作入口。
//
// 高 DPI：进程声明 Per-Monitor V2；布局全部用「逻辑像素」写，绘制入口统一乘 g_scale，
//         WM_DPICHANGED 时重建字体并重排。
// 主题：颜色集中在 Theme 结构里，Light/Dark 两套都已定义，当前固定用 Light。
#define __USE_MINGW_ANSI_STDIO 1
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objidl.h>      // PROPID（GDI+ 头文件需要，WIN32_LEAN_AND_MEAN 下不自带）
#include <gdiplus.h>
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string>
#include <vector>
#include <utility>
#include "common.h"

using namespace Gdiplus;

#define TS_UI_VER    "0.3.0"
#define TS_UI_VER_W  L"0.3.0"
static const wchar_t* kClass = L"TypeStatUIWnd";

// ---------- 主题 ----------
// 绘制函数只读 g_theme，不出现字面量颜色；换深色只需把 g_theme 指向 kDark。
struct Theme {
    Color bg;          // 窗口底色
    Color card;        // 卡片/面板
    Color cardBorder;  // 卡片描边
    Color divider;     // 分隔线
    Color textPri;     // 主文字
    Color textSec;     // 次要文字
    Color textMuted;   // 弱化文字
    Color accent;      // 主色（今日数字、柱状图）
    Color track;       // 条形轨道
    Color ok;          // 运行中
    Color off;         // 未运行 / 错误
    const wchar_t* family;
    const wchar_t* familyNum;
};

static const Theme kLight = {
    Color(255, 246, 247, 249),
    Color(255, 255, 255, 255),
    Color(255, 228, 231, 236),
    Color(255, 236, 238, 242),
    Color(255, 24, 28, 35),
    Color(255, 92, 100, 112),
    Color(255, 146, 153, 164),
    Color(255, 37, 99, 235),
    Color(255, 238, 240, 244),
    Color(255, 22, 163, 74),
    Color(255, 190, 60, 60),
    L"Microsoft YaHei UI",
    L"Segoe UI"
};

// 预留：深色主题（第一版不启用，结构已就位）
[[maybe_unused]] static const Theme kDark = {
    Color(255, 24, 26, 30),
    Color(255, 32, 35, 41),
    Color(255, 48, 52, 60),
    Color(255, 45, 49, 57),
    Color(255, 236, 238, 242),
    Color(255, 160, 167, 178),
    Color(255, 118, 125, 136),
    Color(255, 96, 165, 250),
    Color(255, 44, 48, 56),
    Color(255, 74, 222, 128),
    Color(255, 240, 120, 120),
    L"Microsoft YaHei UI",
    L"Segoe UI"
};

static const Theme* g_theme = &kLight;

// ---------- 数据 ----------
struct AppRow { std::wstring app; long long chars = 0; long long bulk = 0; };
struct DayRow { std::wstring day; long long chars = 0; };

struct Summary {
    bool      ok = false;
    long long chars = 0, commit = 0, passthru = 0, bulk = 0;
    std::vector<AppRow> apps;
    std::vector<DayRow> days;
};

static struct {
    bool        serverUp = false;
    int         port = 0;
    std::string token;
    Summary     today, yest, all, week;
    wchar_t     updated[16] = L"--:--:--";
    wchar_t     err[128] = {0};
    int         retention = 365;
} g_data;

// ---------- 设置页 ----------
struct SettingsState {
    bool ok = false;
    bool paused = false;
    bool autostart = false;
    int  retention = 365;
    std::wstring mode;
    std::vector<std::wstring> wl;
    std::wstring err;
    unsigned long long errTick = 0;
};
static SettingsState g_set;
static int          g_view = 0;        // 0=统计 1=设置
static std::wstring g_edit;            // 添加白名单的输入框
static bool         g_editFocus = false;

// ---------- 缩放 ----------
static float g_scale = 1.0f;
static UINT  g_dpi = 0;
static HWND  g_hwnd = nullptr;

static inline float S(float v) { return v * g_scale; }
// 逻辑矩形 -> 物理矩形
static inline RectF P(const RectF& r) {
    return RectF(S(r.X), S(r.Y), S(r.Width), S(r.Height));
}

static Font* g_fTitle = nullptr;
static Font* g_fSub = nullptr;
static Font* g_fCardLabel = nullptr;
static Font* g_fCardNum = nullptr;
static Font* g_fCardSub = nullptr;
static Font* g_fSection = nullptr;
static Font* g_fRow = nullptr;
static Font* g_fRowNum = nullptr;
static Font* g_fAxis = nullptr;
static Font* g_fStatus = nullptr;

static void DeleteFonts() {
    Font** all[] = {&g_fTitle, &g_fSub, &g_fCardLabel, &g_fCardNum, &g_fCardSub,
                    &g_fSection, &g_fRow, &g_fRowNum, &g_fAxis, &g_fStatus};
    for (Font** p : all) { delete *p; *p = nullptr; }
}

static void CreateFonts() {
    DeleteFonts();
    auto mk = [](const wchar_t* fam, float px, int style) -> Font* {
        FontFamily ff(fam);
        if (!ff.IsAvailable()) {
            FontFamily alt(L"Segoe UI");
            return new Font(&alt, px, style, UnitPixel);
        }
        return new Font(&ff, px, style, UnitPixel);
    };
    const wchar_t* fam = g_theme->family;
    const wchar_t* num = g_theme->familyNum;
    g_fTitle     = mk(fam, S(19.0f), FontStyleBold);
    g_fSub       = mk(fam, S(12.0f), FontStyleRegular);
    g_fCardLabel = mk(fam, S(12.0f), FontStyleRegular);
    g_fCardNum   = mk(num, S(36.0f), FontStyleBold);
    g_fCardSub   = mk(fam, S(11.5f), FontStyleRegular);
    g_fSection   = mk(fam, S(13.5f), FontStyleBold);
    g_fRow       = mk(fam, S(12.5f), FontStyleRegular);
    g_fRowNum    = mk(num, S(12.5f), FontStyleRegular);
    g_fAxis      = mk(num, S(10.5f), FontStyleRegular);
    g_fStatus    = mk(fam, S(11.0f), FontStyleRegular);
}

// ---------- 极简 JSON ----------
struct JVal {
    enum Type { NUL, NUM, STR, BOOL, ARR, OBJ } t = NUL;
    double num = 0;
    bool   b = false;
    std::string str;
    std::vector<JVal> arr;
    std::vector<std::pair<std::string, JVal>> obj;

    const JVal* get(const char* k) const {
        if (t != OBJ) return nullptr;
        for (const auto& kv : obj) if (kv.first == k) return &kv.second;
        return nullptr;
    }
    long long asInt() const {
        if (t == NUM) return (long long)(num < 0 ? num - 0.5 : num + 0.5);
        if (t == STR) return _strtoi64(str.c_str(), nullptr, 10);
        return 0;
    }
    std::wstring asW() const {
        if (t != STR || str.empty()) return L"";
        int n = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), (int)str.size(), nullptr, 0);
        std::wstring w((size_t)(n > 0 ? n : 0), L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, str.c_str(), (int)str.size(), &w[0], n);
        return w;
    }
};

struct JParser {
    const char* p;
    const char* e;
    bool fail = false;

    void ws() { while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p; }

    static void Utf8(std::string& o, unsigned cp) {
        if (cp < 0x80) o += (char)cp;
        else if (cp < 0x800) {
            o += (char)(0xC0 | (cp >> 6));
            o += (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            o += (char)(0xE0 | (cp >> 12));
            o += (char)(0x80 | ((cp >> 6) & 0x3F));
            o += (char)(0x80 | (cp & 0x3F));
        } else {
            o += (char)(0xF0 | (cp >> 18));
            o += (char)(0x80 | ((cp >> 12) & 0x3F));
            o += (char)(0x80 | ((cp >> 6) & 0x3F));
            o += (char)(0x80 | (cp & 0x3F));
        }
    }

    std::string str() {
        std::string o;
        if (p >= e || *p != '"') { fail = true; return o; }
        ++p;
        while (p < e && *p != '"') {
            if (*p != '\\') { o += *p++; continue; }
            ++p;
            if (p >= e) break;
            switch (*p) {
            case 'n': o += '\n'; ++p; break;
            case 'r': o += '\r'; ++p; break;
            case 't': o += '\t'; ++p; break;
            case 'b': o += '\b'; ++p; break;
            case 'f': o += '\f'; ++p; break;
            case '/': o += '/';  ++p; break;
            case '"': o += '"';  ++p; break;
            case '\\': o += '\\'; ++p; break;
            case 'u': {
                unsigned cp = 0;
                ++p;
                for (int i = 0; i < 4 && p < e; ++i, ++p) {
                    char c = *p;
                    cp <<= 4;
                    if (c >= '0' && c <= '9') cp |= (unsigned)(c - '0');
                    else if (c >= 'a' && c <= 'f') cp |= (unsigned)(c - 'a' + 10);
                    else if (c >= 'A' && c <= 'F') cp |= (unsigned)(c - 'A' + 10);
                    else { fail = true; return o; }
                }
                if (cp >= 0xD800 && cp <= 0xDBFF && p + 5 < e && p[0] == '\\' && p[1] == 'u') {
                    unsigned lo = 0;
                    const char* q = p + 2;
                    for (int i = 0; i < 4 && q < e; ++i, ++q) {
                        char c = *q;
                        lo <<= 4;
                        if (c >= '0' && c <= '9') lo |= (unsigned)(c - '0');
                        else if (c >= 'a' && c <= 'f') lo |= (unsigned)(c - 'a' + 10);
                        else if (c >= 'A' && c <= 'F') lo |= (unsigned)(c - 'A' + 10);
                    }
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p = q;
                    }
                }
                Utf8(o, cp);
                break;
            }
            default: fail = true; return o;
            }
        }
        if (p < e && *p == '"') ++p; else fail = true;
        return o;
    }

    JVal val() {
        ws();
        JVal v;
        if (p >= e) { fail = true; return v; }
        if (*p == '{') {
            v.t = JVal::OBJ; ++p; ws();
            if (p < e && *p == '}') { ++p; return v; }
            for (;;) {
                ws();
                std::string k = str();
                ws();
                if (p >= e || *p != ':') { fail = true; return v; }
                ++p;
                v.obj.emplace_back(std::move(k), val());
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == '}') { ++p; break; }
                fail = true; return v;
            }
        } else if (*p == '[') {
            v.t = JVal::ARR; ++p; ws();
            if (p < e && *p == ']') { ++p; return v; }
            for (;;) {
                v.arr.push_back(val());
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == ']') { ++p; break; }
                fail = true; return v;
            }
        } else if (*p == '"') {
            v.t = JVal::STR; v.str = str();
        } else if (!strncmp(p, "true", 4)) {
            v.t = JVal::BOOL; v.b = true; p += 4;
        } else if (!strncmp(p, "false", 5)) {
            v.t = JVal::BOOL; v.b = false; p += 5;
        } else if (!strncmp(p, "null", 4)) {
            v.t = JVal::NUL; p += 4;
        } else {
            char* end = nullptr;
            v.t = JVal::NUM;
            v.num = strtod(p, &end);
            if (!end || end == p) { fail = true; return v; }
            p = end;
        }
        return v;
    }
};

static bool ParseJson(const std::string& s, JVal& out) {
    JParser jp{s.c_str(), s.c_str() + s.size()};
    out = jp.val();
    return !jp.fail;
}

// ---------- HTTP ----------
static bool HttpSend(int port, const wchar_t* method, const wchar_t* path,
                     const std::string& body, const std::string& token, std::string& out) {
    HINTERNET ses = WinHttpOpen(L"TypeStatUI/" TS_UI_VER_W,
                                WINHTTP_ACCESS_TYPE_NO_PROXY,   // loopback 必须绕开系统代理
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return false;
    WinHttpSetTimeouts(ses, 800, 800, 800, 1500);

    bool ok = false;
    HINTERNET con = WinHttpConnect(ses, L"127.0.0.1", (INTERNET_PORT)port, 0);
    if (con) {
        HINTERNET req = WinHttpOpenRequest(con, method, path, nullptr,
                                           WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
        if (req) {
            std::wstring hdrs;
            if (!token.empty()) {
                hdrs += L"X-TypeStat-Token: ";
                hdrs.append(token.begin(), token.end());
                hdrs += L"\r\n";
            }
            if (body.size()) hdrs += L"Content-Type: application/json\r\n";
            BOOL sent = WinHttpSendRequest(req,
                              hdrs.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdrs.c_str(),
                              hdrs.empty() ? 0 : (DWORD)-1L,
                              body.empty() ? WINHTTP_NO_REQUEST_DATA : (LPVOID)body.data(),
                              (DWORD)body.size(), (DWORD)body.size(), 0);
            if (sent && WinHttpReceiveResponse(req, nullptr)) {
                out.clear();
                for (;;) {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(req, &avail)) break;
                    if (!avail) { ok = true; break; }
                    std::string chunk(avail, '\0');
                    DWORD got = 0;
                    if (!WinHttpReadData(req, &chunk[0], avail, &got)) break;
                    chunk.resize(got);
                    out += chunk;
                    if (out.size() > (1u << 20)) break;
                }
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    }
    WinHttpCloseHandle(ses);
    return ok;
}

static bool HttpGet(int port, const wchar_t* path, std::string& body) {
    return HttpSend(port, L"GET", path, "", "", body);
}

// ---------- 装载 ----------
static bool ReadServerJson(int& port, std::string& token) {
    wchar_t dir[MAX_PATH];
    if (!TsDataDir(dir, MAX_PATH)) return false;
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\%s", dir, TS_SERVER_JSON);

    HANDLE h = CreateFileW(path, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[1024] = {0};
    DWORD got = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);
    if (!got) return false;

    JVal v;
    if (!ParseJson(std::string(buf, got), v)) return false;
    const JVal* p = v.get("port");
    const JVal* t = v.get("token");
    if (!p || p->t != JVal::NUM) return false;
    port = (int)p->asInt();
    if (t && t->t == JVal::STR) token = t->str;
    return port > 0 && port < 65536;
}

// ---------- 设置页：读写 ----------
static void FillSettings(const JVal& root) {
    g_set = SettingsState();
    const JVal* okv = root.get("ok");
    if (okv && okv->t == JVal::BOOL) g_set.ok = okv->b;
    const JVal* p = root.get("paused");
    if (p && p->t == JVal::BOOL) g_set.paused = p->b;
    const JVal* r = root.get("retention_days");
    if (r) g_set.retention = (int)r->asInt();
    const JVal* a = root.get("autostart");
    if (a && a->t == JVal::OBJ) {
        const JVal* en = a->get("enabled");
        if (en && en->t == JVal::BOOL) g_set.autostart = en->b;
        const JVal* m = a->get("mode");
        if (m) g_set.mode = m->asW();
    }
    const JVal* wl = root.get("whitelist");
    if (wl && wl->t == JVal::ARR) {
        for (const auto& e : wl->arr) {
            std::wstring w = e.asW();
            if (!w.empty()) g_set.wl.push_back(w);
        }
    }
}

static bool LoadSettings() {
    int port = 0;
    std::string token;
    if (!ReadServerJson(port, token)) { g_set.ok = false; return false; }
    std::string body;
    if (!HttpSend(port, L"GET", L"/api/settings", "", token, body)) { g_set.ok = false; return false; }
    JVal v;
    if (!ParseJson(body, v)) { g_set.ok = false; return false; }
    FillSettings(v);
    return g_set.ok;
}

static bool PostSetting(const wchar_t* path, const std::string& json, std::wstring& err) {
    int port = 0;
    std::string token;
    if (!ReadServerJson(port, token)) { err = L"统计服务未运行"; return false; }
    std::string body;
    if (!HttpSend(port, L"POST", path, json, token, body)) { err = L"请求失败：服务无响应"; return false; }
    JVal v;
    if (!ParseJson(body, v)) { err = L"响应解析失败"; return false; }
    const JVal* okv = v.get("ok");
    if (okv && okv->t == JVal::BOOL && okv->b) { FillSettings(v); return true; }
    const JVal* e = v.get("error");
    err = e ? e->asW() : L"操作失败";
    return false;
}

static bool ValidExe(const std::wstring& s) {
    if (s.empty() || s.size() > 31) return false;
    bool dot = false;
    for (wchar_t c : s) {
        if (c == L'.') { dot = true; continue; }
        bool okc = (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'_' || c == L'-';
        if (!okc) return false;
    }
    return dot;
}

static void SetErr(const std::wstring& e) { g_set.err = e; g_set.errTick = GetTickCount64(); }

static void DoAction(int id) {
    if (id == 1) { g_view = 0; g_editFocus = false; return; }
    if (id == 2) { g_view = 1; LoadSettings(); return; }
    if (id == 41) { g_editFocus = true; return; }

    std::wstring err;
    bool ok = true;
    if (id == 10) {
        ok = PostSetting(L"/api/settings/pause",
                         g_set.paused ? "{\"paused\":false}" : "{\"paused\":true}", err);
    } else if (id >= 20 && id <= 23) {
        static const int kDays[4] = {90, 180, 365, 730};
        char j[48];
        sprintf_s(j, "{\"days\":%d}", kDays[id - 20]);
        ok = PostSetting(L"/api/settings/retention", j, err);
    } else if (id == 30) {
        ok = PostSetting(L"/api/settings/autostart",
                         g_set.autostart ? "{\"enabled\":false}" : "{\"enabled\":true}", err);
    } else if (id == 40) {
        if (!ValidExe(g_edit)) {
            SetErr(L"进程名不合法：只能用小写字母、数字、点、下划线、连字符");
            return;
        }
        std::string name(g_edit.begin(), g_edit.end());
        std::string j = "{\"add\":\"" + name + "\"}";
        ok = PostSetting(L"/api/settings/whitelist", j, err);
        if (ok) g_edit.clear();
    } else if (id >= 100) {
        int i = id - 100;
        if (i >= 0 && i < (int)g_set.wl.size()) {
            std::string name(g_set.wl[i].begin(), g_set.wl[i].end());
            std::string j = "{\"remove\":\"" + name + "\"}";
            ok = PostSetting(L"/api/settings/whitelist", j, err);
        }
    }
    if (!ok && !err.empty()) SetErr(err);
}

static void FillSummary(const JVal& root, Summary& s) {
    s = Summary();
    const JVal* tot = root.get("totals");
    if (!tot) return;
    auto gi = [&](const char* k) -> long long {
        const JVal* v = tot->get(k);
        return v ? v->asInt() : 0;
    };
    s.chars = gi("chars");
    s.commit = gi("commit");
    s.passthru = gi("passthru");
    s.bulk = gi("bulk");
    s.ok = true;

    const JVal* apps = root.get("apps");
    if (apps && apps->t == JVal::ARR) {
        for (const auto& a : apps->arr) {
            if (a.t != JVal::OBJ) continue;
            const JVal* n = a.get("app");
            const JVal* c = a.get("chars");
            const JVal* b = a.get("bulk");
            if (!n || !c) continue;
            AppRow r;
            r.app = n->asW();
            r.chars = c->asInt();
            r.bulk = b ? b->asInt() : 0;
            if (r.app.size() > 4 && r.app.compare(r.app.size() - 4, 4, L".exe") == 0)
                r.app.resize(r.app.size() - 4);
            // 只留真正有打字量的应用：0 字行是初始化/空事件带出来的噪音
            if (r.chars > 0) s.apps.push_back(std::move(r));
        }
    }
    const JVal* days = root.get("days");
    if (days && days->t == JVal::ARR) {
        for (const auto& d : days->arr) {
            if (d.t != JVal::OBJ) continue;
            const JVal* n = d.get("day");
            const JVal* c = d.get("chars");
            if (!n || !c) continue;
            DayRow r;
            r.day = n->asW();
            r.chars = c->asInt();
            s.days.push_back(std::move(r));
        }
    }
}

static bool FetchOne(int port, const wchar_t* range, Summary& out) {
    std::wstring path = std::wstring(L"/api/summary?range=") + range;
    std::string body;
    if (!HttpGet(port, path.c_str(), body)) return false;
    JVal v;
    if (!ParseJson(body, v)) return false;
    FillSummary(v, out);
    return out.ok;
}

// 服务端只返回有记录的天；图上要固定 7 根柱子，这里补齐
static void NormalizeWeek(Summary& w) {
    if (!w.ok) return;
    SYSTEMTIME st; GetLocalTime(&st);
    FILETIME ft; SystemTimeToFileTime(&st, &ft);
    ULARGE_INTEGER u; u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;

    std::vector<DayRow> fixed;
    for (int i = 6; i >= 0; --i) {
        ULARGE_INTEGER d; d.QuadPart = u.QuadPart - (unsigned long long)i * 864000000000ULL;
        FILETIME f2; f2.dwLowDateTime = (DWORD)d.LowPart; f2.dwHighDateTime = (DWORD)d.HighPart;
        SYSTEMTIME s2; FileTimeToSystemTime(&f2, &s2);
        wchar_t key[16];
        swprintf_s(key, L"%04d-%02d-%02d", s2.wYear, s2.wMonth, s2.wDay);
        DayRow r; r.day = key;
        for (const auto& e : w.days) if (e.day == key) { r.chars = e.chars; break; }
        fixed.push_back(std::move(r));
    }
    w.days.swap(fixed);
}

static void LoadData() {
    g_data.err[0] = 0;
    int port = 0;
    std::string token;
    bool haveJson = ReadServerJson(port, token);
    g_data.port = port;
    g_data.token = token;

    std::string health;
    g_data.serverUp = haveJson && HttpGet(port, L"/api/health", health);

    if (g_data.serverUp) {
        JVal hv;
        if (ParseJson(health, hv)) {
            const JVal* r = hv.get("retention_days");
            if (r && r->asInt() > 0) g_data.retention = (int)r->asInt();
        }
        if (!FetchOne(port, L"today", g_data.today) ||
            !FetchOne(port, L"yesterday", g_data.yest) ||
            !FetchOne(port, L"all", g_data.all) ||
            !FetchOne(port, L"7d", g_data.week)) {
            wcscpy_s(g_data.err, L"读取统计数据失败");
            g_data.serverUp = false;
        }
        NormalizeWeek(g_data.week);
    } else {
        wcscpy_s(g_data.err, L"统计服务未运行，请先启动 TypeStatLoader.exe");
        g_data.today = Summary();
        g_data.yest = Summary();
        g_data.all = Summary();
        g_data.week = Summary();
    }

    SYSTEMTIME st; GetLocalTime(&st);
    swprintf_s(g_data.updated, L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);

    LoadSettings();   // 顺带刷新设置状态（暂停标记要反映到状态栏）
}

// ---------- 绘制基元（入参一律逻辑坐标） ----------
static void FillRound(Graphics& g, const RectF& lr, float lrad, const Color& c) {
    RectF r = P(lr);
    float rad = S(lrad);
    if (rad <= 0.01f) { SolidBrush b(c); g.FillRectangle(&b, r); return; }
    GraphicsPath p;
    float d = rad * 2;
    p.AddArc(r.X, r.Y, d, d, 180, 90);
    p.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
    p.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
    p.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
    p.CloseFigure();
    SolidBrush b(c);
    g.FillPath(&b, &p);
}

static void StrokeRound(Graphics& g, const RectF& lr, float lrad, const Color& c, float lw) {
    RectF r = P(lr);
    float rad = S(lrad), d = rad * 2;
    GraphicsPath p;
    p.AddArc(r.X, r.Y, d, d, 180, 90);
    p.AddArc(r.X + r.Width - d, r.Y, d, d, 270, 90);
    p.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0, 90);
    p.AddArc(r.X, r.Y + r.Height - d, d, d, 90, 90);
    p.CloseFigure();
    Pen pen(c, S(lw));
    g.DrawPath(&pen, &p);
}

enum Align { AL_LEFT = 0, AL_CENTER, AL_RIGHT };

static void Txt(Graphics& g, const wchar_t* s, const RectF& lr, Font* f,
                const Color& c, Align a = AL_LEFT) {
    StringFormat sf;
    sf.SetAlignment(a == AL_LEFT ? StringAlignmentNear
                   : (a == AL_CENTER ? StringAlignmentCenter : StringAlignmentFar));
    sf.SetLineAlignment(StringAlignmentCenter);
    sf.SetTrimming(StringTrimmingEllipsisCharacter);
    sf.SetFormatFlags(StringFormatFlagsNoWrap);
    SolidBrush b(c);
    RectF r = P(lr);
    g.DrawString(s, -1, f, r, &sf, &b);
}

static std::wstring Num(long long v) {
    wchar_t raw[32];
    swprintf_s(raw, L"%lld", v);
    std::wstring s(raw), o;
    int n = (int)s.size();
    for (int i = 0; i < n; ++i) {
        if (i && (n - i) % 3 == 0) o += L',';
        o += s[i];
    }
    return o;
}

// ---------- 绘制 ----------
static std::wstring Compact(long long v) {
    if (v < 10000) return Num(v);
    wchar_t b[32];
    double w = (double)v / 10000.0;
    if (w < 100.0) swprintf_s(b, L"%.1f万", w);
    else swprintf_s(b, L"%.0f万", w);
    // 去掉 "1.0万" 里的 .0
    std::wstring s(b);
    size_t p = s.find(L".0万");
    if (p != std::wstring::npos) s.replace(p, 3, L"万");
    return s;
}

// ---------- 设置页：绘制 ----------
struct Hit { RectF r; int id; };
static std::vector<Hit> g_hits;

static void HitAdd(const RectF& r, int id) { g_hits.push_back({r, id}); }

static int HitTest(float x, float y) {
    for (const auto& h : g_hits) {
        if (x >= h.r.X && x <= h.r.X + h.r.Width &&
            y >= h.r.Y && y <= h.r.Y + h.r.Height) return h.id;
    }
    return 0;
}

static void DrawBtn(Graphics& g, const RectF& r, const wchar_t* label, bool primary, bool danger = false) {
    if (primary) {
        FillRound(g, r, 8.f, g_theme->accent);
        Txt(g, label, r, g_fRow, Color(255, 255, 255, 255), AL_CENTER);
    } else {
        FillRound(g, r, 8.f, g_theme->track);
        StrokeRound(g, r, 8.f, g_theme->cardBorder, 1.f);
        Txt(g, label, r, g_fRow, danger ? g_theme->off : g_theme->textPri, AL_CENTER);
    }
}

static void CardHead(Graphics& g, const RectF& c, const wchar_t* title, const wchar_t* sub) {
    Txt(g, title, RectF(c.X + 18.f, c.Y + 12.f, c.Width - 36.f, 22.f), g_fSection, g_theme->textPri);
    Txt(g, sub, RectF(c.X + 18.f, c.Y + 36.f, c.Width - 200.f, 18.f), g_fSub, g_theme->textMuted);
}

static void SettingsCard(Graphics& g, const RectF& c) {
    FillRound(g, c, 12.f, g_theme->card);
    StrokeRound(g, c, 12.f, g_theme->cardBorder, 1.f);
}

static void PaintSettings(Graphics& g, float pad, float top, float w, float vh) {
    const float statusH = 34.f;
    const float rowH = 84.f, gap = 12.f;
    float y = top;

    // 1) 统计开关
    RectF c1(pad, y, w, rowH);
    SettingsCard(g, c1);
    CardHead(g, c1, L"统计开关",
             g_set.paused ? L"已暂停：不再记录新按键，已有数据不变" : L"正在统计：只记字符数，不记内容");
    RectF bp(c1.X + c1.Width - 18.f - 100.f, c1.Y + (rowH - 34.f) * 0.5f, 100.f, 34.f);
    DrawBtn(g, bp, g_set.paused ? L"恢复统计" : L"暂停统计", g_set.paused);
    HitAdd(bp, 10);
    y += rowH + gap;

    // 2) 保留期
    RectF c2(pad, y, w, rowH);
    SettingsCard(g, c2);
    wchar_t sub2[96];
    swprintf_s(sub2, L"超过保留期的按天明细会自动清理，当前 %d 天", g_set.retention);
    CardHead(g, c2, L"数据保留期", sub2);
    static const int kDays[4] = {90, 180, 365, 730};
    const float bw = 70.f, bgap = 8.f;
    float bx = c2.X + c2.Width - 18.f - (bw * 4.f + bgap * 3.f);
    for (int i = 0; i < 4; ++i) {
        RectF b(bx + i * (bw + bgap), c2.Y + (rowH - 32.f) * 0.5f, bw, 32.f);
        wchar_t lab[16];
        swprintf_s(lab, L"%d 天", kDays[i]);
        DrawBtn(g, b, lab, g_set.retention == kDays[i]);
        HitAdd(b, 20 + i);
    }
    y += rowH + gap;

    // 3) 开机自启
    RectF c3(pad, y, w, rowH);
    SettingsCard(g, c3);
    const wchar_t* modeDesc = L"未开启：需要手动启动或重新运行安装脚本";
    if (g_set.mode == L"task") modeDesc = L"已通过计划任务在登录时启动（管理员权限）";
    else if (g_set.mode == L"run") modeDesc = L"已注册当前用户登录时自启";
    CardHead(g, c3, L"开机自启", modeDesc);
    RectF ba(c3.X + c3.Width - 18.f - 100.f, c3.Y + (rowH - 34.f) * 0.5f, 100.f, 34.f);
    DrawBtn(g, ba, g_set.autostart ? L"已开启" : L"已关闭", g_set.autostart);
    HitAdd(ba, 30);
    y += rowH + gap;

    // 4) 白名单
    float h = vh - statusH - 14.f - y;
    if (h < 190.f) h = 190.f;
    RectF c4(pad, y, w, h);
    SettingsCard(g, c4);
    CardHead(g, c4, L"统计的应用", L"只统计名单内的进程；移除后立即停止计数，无需重启");

    float listTop = c4.Y + 62.f;
    float listBottom = c4.Y + c4.Height - 52.f;
    float colW = (c4.Width - 36.f - 16.f) * 0.5f;
    int rows = (int)((listBottom - listTop) / 30.f);
    if (rows < 1) rows = 1;
    int cap = rows * 2;
    for (size_t i = 0; i < g_set.wl.size() && (int)i < cap; ++i) {
        int col = (int)i / rows, row = (int)i % rows;
        float x = c4.X + 18.f + col * (colW + 16.f);
        float yy = listTop + row * 30.f;
        Txt(g, g_set.wl[i].c_str(), RectF(x, yy, colW - 64.f, 26.f), g_fRow, g_theme->textPri);
        RectF rb(x + colW - 56.f, yy + 2.f, 52.f, 24.f);
        DrawBtn(g, rb, L"移除", false, true);
        HitAdd(rb, 100 + (int)i);
    }
    if (g_set.wl.empty()) {
        Txt(g, L"名单为空：所有应用都不统计", RectF(c4.X + 18.f, listTop, colW * 2.f, 26.f),
            g_fRow, g_theme->textMuted);
    }

    RectF eb(c4.X + 18.f, c4.Y + c4.Height - 44.f, c4.Width - 36.f - 100.f, 30.f);
    FillRound(g, eb, 8.f, g_theme->bg);
    StrokeRound(g, eb, 8.f, g_editFocus ? g_theme->accent : g_theme->cardBorder,
                g_editFocus ? 1.6f : 1.f);
    if (g_edit.empty() && !g_editFocus) {
        Txt(g, L"输入进程名，例如 idea64.exe", RectF(eb.X + 10.f, eb.Y, eb.Width - 20.f, eb.Height),
            g_fRow, g_theme->textMuted);
    } else {
        std::wstring shown = g_edit + (g_editFocus ? L"|" : L"");
        Txt(g, shown.c_str(), RectF(eb.X + 10.f, eb.Y, eb.Width - 20.f, eb.Height),
            g_fRow, g_theme->textPri);
    }
    HitAdd(eb, 41);

    RectF ab(c4.X + c4.Width - 18.f - 90.f, c4.Y + c4.Height - 45.f, 90.f, 32.f);
    DrawBtn(g, ab, L"添加", true);
    HitAdd(ab, 40);
}

static void DrawCard(Graphics& g, const RectF& r, const wchar_t* label,
                     long long value, const wchar_t* sub, bool hi) {
    FillRound(g, r, 12.f, g_theme->card);
    StrokeRound(g, r, 12.f, g_theme->cardBorder, 1.f);

    Txt(g, label, RectF(r.X + 18.f, r.Y + 12.f, r.Width - 36.f, 18.f),
        g_fCardLabel, g_theme->textSec);
    Txt(g, Num(value).c_str(), RectF(r.X + 18.f, r.Y + 28.f, r.Width - 36.f, 50.f),
        g_fCardNum, hi ? g_theme->accent : g_theme->textPri);
    Txt(g, sub, RectF(r.X + 18.f, r.Y + r.Height - 24.f, r.Width - 36.f, 16.f),
        g_fCardSub, g_theme->textMuted);
}

static void DrawApps(Graphics& g, float x, float y, float w, float h) {
    const Summary& s = g_data.today;
    Txt(g, L"按应用 · 今日", RectF(x, y, 220.f, 22.f), g_fSection, g_theme->textPri);

    float ry = y + 30.f;
    float bottom = y + h;

    if (!g_data.serverUp) {
        Txt(g, L"统计服务未运行", RectF(x, ry + 8.f, w, 24.f), g_fRow, g_theme->textMuted);
        return;
    }
    if (s.apps.empty()) {
        Txt(g, L"今天还没有输入记录", RectF(x, ry + 8.f, w, 24.f), g_fRow, g_theme->textMuted);
        return;
    }

    long long maxV = 1;
    for (const auto& a : s.apps) if (a.chars > maxV) maxV = a.chars;

    // 口径说明块只在空间够时出现；行高在 27–40 之间自适应，应用少时把版面撑满
    const float blockH = 54.f;
    bool showBlock = (bottom - ry) > 210.f;
    float reserve = showBlock ? blockH + 16.f : 0.f;
    float hintH = (s.bulk > 0) ? 22.f : 0.f;

    size_t n = s.apps.size() < 10 ? s.apps.size() : 10;
    float avail = bottom - ry - reserve - hintH;
    float rowH = avail / (float)n;
    if (rowH > 40.f) rowH = 40.f;
    if (rowH < 27.f) rowH = 27.f;

    size_t fit = (size_t)(avail / rowH);
    if (fit < n) n = fit;

    const float nameW = 150.f, valW = 68.f;
    for (size_t i = 0; i < n; ++i) {
        const AppRow& a = s.apps[i];
        float yy = ry + (float)i * rowH;

        Txt(g, a.app.c_str(), RectF(x, yy, nameW, rowH), g_fRow, g_theme->textPri);

        float bx = x + nameW + 10.f;
        float bw = w - nameW - valW - 18.f;

        FillRound(g, RectF(bx, yy + rowH * 0.5f - 4.f, bw, 8.f), 4.f, g_theme->track);
        float pct = (float)((double)a.chars / (double)maxV);
        if (pct > 0.01f) {
            float fw = bw * pct;
            if (fw < 8.f) fw = 8.f;
            FillRound(g, RectF(bx, yy + rowH * 0.5f - 4.f, fw, 8.f), 4.f, g_theme->accent);
        }

        Txt(g, Num(a.chars).c_str(), RectF(x + w - valW, yy, valW, rowH),
            g_fRowNum, g_theme->textSec, AL_RIGHT);
    }

    // 粘贴参考值：不占主数字，只在列表下方提一句
    if (s.bulk > 0 && hintH > 0 && fit >= n) {
        wchar_t hint[96];
        swprintf_s(hint, L"另有粘贴 %lld 字，未计入", s.bulk);
        Txt(g, hint, RectF(x, ry + (float)n * rowH + 2.f, w, 20.f), g_fAxis, g_theme->textMuted);
    }

    if (showBlock) {
        float by = bottom - blockH;
        Txt(g, L"统计口径", RectF(x, by, 120.f, 18.f), g_fStatus, g_theme->textSec);
        Txt(g, L"打字量 = 输入法上屏 + 键盘直通", RectF(x, by + 18.f, w, 18.f),
            g_fStatus, g_theme->textMuted);
        Txt(g, L"粘贴进来的文字不计入主数字", RectF(x, by + 36.f, w, 18.f),
            g_fStatus, g_theme->textMuted);
    }
}

static void DrawChart(Graphics& g, float x, float y, float w, float h) {
    Txt(g, L"最近 7 天", RectF(x, y, 220.f, 22.f), g_fSection, g_theme->textPri);

    const float labelH = 20.f;
    float top = y + 28.f;
    float plotH = h - 28.f - labelH;
    if (plotH < 40.f) plotH = 40.f;

    const Summary& s = g_data.week;
    if (!g_data.serverUp || s.days.empty()) {
        Txt(g, g_data.serverUp ? L"暂无数据" : L"—",
            RectF(x, top, w, plotH), g_fSub, g_theme->textMuted, AL_CENTER);
        return;
    }

    long long maxV = 0;
    for (const auto& d : s.days) if (d.chars > maxV) maxV = d.chars;
    if (maxV <= 0) {
        Txt(g, L"最近 7 天还没有记录", RectF(x, top, w, plotH), g_fSub, g_theme->textMuted, AL_CENTER);
        return;
    }

    // 上界留 15% 余量；步长按 1/2/2.5/5/10 × 10^n 取，再把上界抬到步长的整数倍。
    // 直接"取下一个 1/2/5"会把 21 画成 50 的满量程，柱子只有四成高，观感很差。
    double up = (double)maxV * 1.15;
    double raw = up / 4.0;
    double mag = pow(10.0, floor(log10(raw > 0 ? raw : 1.0)));
    double f = raw / mag;
    double nf = (f <= 1.0) ? 1.0 : (f <= 2.0 ? 2.0 : (f <= 2.5 ? 2.5 : (f <= 5.0 ? 5.0 : 10.0)));
    double step = nf * mag;
    long long niceMax = (long long)(ceil(up / step) * step);
    if (niceMax < 1) niceMax = 1;

    FillRound(g, RectF(x, top + plotH, w, 1.f), 0.f, g_theme->divider);
    wchar_t topLab[32];
    swprintf_s(topLab, L"%lld", niceMax);
    Txt(g, topLab, RectF(x, top - 16.f, w, 14.f), g_fAxis, g_theme->textMuted, AL_RIGHT);

    size_t n = s.days.size() < 7 ? s.days.size() : 7;
    float slot = w / 7.f;
    float bw = slot * 0.5f;
    if (bw > 34.f) bw = 34.f;

    for (size_t i = 0; i < n; ++i) {
        const DayRow& d = s.days[i];
        float cx = x + slot * (float)i + slot * 0.5f;
        float bh = (float)((double)d.chars / (double)niceMax) * plotH;
        if (d.chars > 0 && bh < 3.f) bh = 3.f;

        if (bh > 0.5f)
            FillRound(g, RectF(cx - bw * 0.5f, top + plotH - bh, bw, bh), 3.f, g_theme->accent);

        if (d.chars > 0)
            Txt(g, Compact(d.chars).c_str(),
                RectF(cx - slot * 0.5f, top + plotH - bh - 16.f, slot, 14.f),
                g_fAxis, g_theme->textSec, AL_CENTER);

        const wchar_t* lab = d.day.c_str();
        if (wcslen(lab) >= 10) lab += 5;   // 2026-12-02 -> 12-02
        Txt(g, lab, RectF(cx - slot * 0.5f, top + plotH + 3.f, slot, labelH),
            g_fAxis, g_theme->textMuted, AL_CENTER);
    }
}

static void Paint(HWND h, HDC hdc) {
    RECT rc; GetClientRect(h, &rc);
    int W = rc.right, H = rc.bottom;
    if (W <= 0 || H <= 0) return;

    static Bitmap* buf = nullptr;
    static int bw = 0, bh = 0;
    if (!buf || bw != W || bh != H) {
        delete buf;
        buf = new Bitmap(W, H, PixelFormat32bppPARGB);
        bw = W; bh = H;
    }

    Graphics g(buf);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(PixelOffsetModeHalf);
    g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
    g.Clear(g_theme->bg);

    const float pad = 26.f;
    const float vw = (float)W / g_scale;      // 逻辑窗口尺寸
    const float vh = (float)H / g_scale;
    const float w = vw - pad * 2.f;
    const float statusH = 34.f;

    g_hits.clear();

    // 标题
    Txt(g, g_view == 1 ? L"设置" : L"打字统计", RectF(pad, 16.f, 240.f, 30.f), g_fTitle,
        g_theme->textPri);
    Txt(g, g_data.serverUp ? L"只统计字符数量，不记录任何输入内容" : g_data.err,
        RectF(pad, 46.f, w - 320.f, 20.f), g_fSub,
        g_data.serverUp ? g_theme->textMuted : g_theme->off);

    // 右上角导航
    {
        const float nw = 62.f, nh = 28.f, ng = 8.f;
        float nx = pad + w - (nw * 2.f + ng);
        RectF b1(nx, 16.f, nw, nh), b2(nx + nw + ng, 16.f, nw, nh);
        DrawBtn(g, b1, L"统计", g_view == 0);
        DrawBtn(g, b2, L"设置", g_view == 1);
        HitAdd(b1, 1);
        HitAdd(b2, 2);
    }

    wchar_t upd[64];
    swprintf_s(upd, L"更新于 %s · F5 刷新", g_data.updated);
    Txt(g, upd, RectF(pad + w - 300.f, 46.f, 300.f, 20.f), g_fSub,
        g_theme->textMuted, AL_RIGHT);

    if (g_view == 1) {
        PaintSettings(g, pad, 78.f, w, vh);
    } else {
    // 三张卡片
    const float cardY = 82.f, cardH = 104.f, gap = 16.f;
    const float cw = (w - gap * 2.f) / 3.f;
    wchar_t sub[96];

    swprintf_s(sub, L"上屏 %lld · 直通 %lld", g_data.today.commit, g_data.today.passthru);
    DrawCard(g, RectF(pad, cardY, cw, cardH), L"今日打字", g_data.today.chars, sub, true);
    swprintf_s(sub, L"上屏 %lld · 直通 %lld", g_data.yest.commit, g_data.yest.passthru);
    DrawCard(g, RectF(pad + cw + gap, cardY, cw, cardH), L"昨日", g_data.yest.chars, sub, false);
    DrawCard(g, RectF(pad + (cw + gap) * 2.f, cardY, cw, cardH), L"累计", g_data.all.chars,
             L"自开始统计以来", false);

    // 双栏：左「按应用」，右「7 天」
    const float colY = cardY + cardH + 22.f;
    const float colH = vh - statusH - pad - colY;
    const float gapX = 24.f;
    float leftW = (w - gapX) * 0.58f;
    float rightW = w - gapX - leftW;

    // 中间一条竖向分隔线，视觉上把两栏分开
    FillRound(g, RectF(pad + leftW + gapX * 0.5f, colY + 2.f, 1.f, colH - 6.f), 0.f,
              g_theme->divider);

    DrawApps(g, pad, colY, leftW, colH);
    DrawChart(g, pad + leftW + gapX, colY, rightW, colH);
    }

    // 状态栏
    const float sy = vh - statusH;
    FillRound(g, RectF(0.f, sy, vw, 1.f), 0.f, g_theme->divider);

    const float dotR = 3.5f;
    bool pausedNow = g_set.ok && g_set.paused;
    FillRound(g, RectF(pad, sy + statusH * 0.5f - dotR, dotR * 2.f, dotR * 2.f), dotR,
              !g_data.serverUp ? g_theme->off : (pausedNow ? g_theme->textMuted : g_theme->ok));
    Txt(g, !g_data.serverUp ? L"统计服务未运行" : (pausedNow ? L"统计已暂停" : L"统计服务运行中"),
        RectF(pad + 12.f, sy, 180.f, statusH), g_fStatus,
        !g_data.serverUp ? g_theme->off : (pausedNow ? g_theme->textMuted : g_theme->textSec));

    wchar_t mid[96];
    swprintf_s(mid, L"保留期 %d 天", g_data.retention);
    Txt(g, mid, RectF(pad + 132.f, sy, 140.f, statusH), g_fStatus, g_theme->textMuted);
    Txt(g, L"·", RectF(pad + 260.f, sy, 12.f, statusH), g_fStatus, g_theme->textMuted);
    bool toast = !g_set.err.empty() && (GetTickCount64() - g_set.errTick) < 6000;
    Txt(g, toast ? g_set.err.c_str() : L"数据仅存本机，不含输入内容",
        RectF(pad + 274.f, sy, 420.f, statusH), g_fStatus,
        toast ? g_theme->off : g_theme->textMuted);
    Txt(g, L"v" TS_UI_VER_W, RectF(pad + w - 120.f, sy, 120.f, statusH),
        g_fStatus, g_theme->textMuted, AL_RIGHT);

    Graphics screen(hdc);
    screen.SetCompositingMode(CompositingModeSourceCopy);
    screen.DrawImage(buf, 0, 0, W, H);
}

// ---------- 窗口 ----------
// 仅用于自动化验证：TYPESTAT_UI_SCALE=1.5 可强制以 150% 排版截图
static float ForceScale() {
    wchar_t b[16] = {0};
    if (GetEnvironmentVariableW(L"TYPESTAT_UI_SCALE", b, 16) <= 0) return 0.f;
    float v = (float)_wtof(b);
    return (v >= 1.0f && v <= 4.0f) ? v : 0.f;
}

static void ApplyDpi(HWND h) {
    typedef UINT (WINAPI *GetDpiForWindowFn)(HWND);
    static GetDpiForWindowFn fn = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        fn = (GetDpiForWindowFn)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                                     "GetDpiForWindow");
    }
    UINT dpi = fn ? fn(h) : 96;
    if (!dpi) dpi = 96;
    if (dpi == g_dpi && g_fTitle) return;
    g_dpi = dpi;
    g_scale = (float)dpi / 96.f;
    float forced = ForceScale();
    if (forced > 0.f) g_scale = forced;
    CreateFonts();
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g_hwnd = h;
        ApplyDpi(h);
        SetTimer(h, 1, 10000, nullptr);   // 10 秒自动刷新
        return 0;

    case WM_DPICHANGED: {
        RECT* sug = (RECT*)lp;
        g_dpi = 0;                        // 强制重算
        ApplyDpi(h);
        if (sug)
            SetWindowPos(h, nullptr, sug->left, sug->top,
                         sug->right - sug->left, sug->bottom - sug->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }

    case WM_GETMINMAXINFO: {
        MINMAXINFO* mm = (MINMAXINFO*)lp;
        mm->ptMinTrackSize.x = (LONG)S(640.f);
        mm->ptMinTrackSize.y = (LONG)S(420.f);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(h, &ps);
        Paint(h, hdc);
        EndPaint(h, &ps);
        return 0;
    }

    case WM_TIMER:
        if (wp == 1) { LoadData(); InvalidateRect(h, nullptr, FALSE); }
        return 0;

    case WM_LBUTTONDOWN: {
        float x = (float)(short)LOWORD(lp) / g_scale;
        float y = (float)(short)HIWORD(lp) / g_scale;
        int id = HitTest(x, y);
        if (!id) {
            if (g_view == 1) { g_editFocus = false; InvalidateRect(h, nullptr, FALSE); }
            return 0;
        }
        DoAction(id);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }

    case WM_KEYDOWN:
        if (wp == VK_F5) { LoadData(); InvalidateRect(h, nullptr, FALSE); }
        else if (wp == VK_RETURN && g_view == 1 && g_editFocus) {
            DoAction(40);
            InvalidateRect(h, nullptr, FALSE);
        } else if (wp == VK_ESCAPE && g_editFocus) {
            g_editFocus = false;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;

    case WM_CHAR:
        if (g_view == 1 && g_editFocus) {
            if (wp == 8) {
                if (!g_edit.empty()) g_edit.pop_back();
            } else if (wp >= 32 && wp < 127 && g_edit.size() < 31) {
                wchar_t c = (wchar_t)wp;
                if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
                g_edit.push_back(c);
            }
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        break;

    case WM_CLOSE:
        DestroyWindow(h);
        return 0;

    case WM_DESTROY:
        KillTimer(h, 1);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int show) {
    // 单实例：已有窗口就提到前台。互斥体随进程退出释放。
    HANDLE mtx = CreateMutexW(nullptr, TRUE, L"Local\\TypeStat.UI");
    if (mtx && GetLastError() == ERROR_ALREADY_EXISTS) {
        for (int i = 0; i < 30; ++i) {
            HWND old = FindWindowW(kClass, nullptr);
            if (old) {
                if (IsIconic(old)) ShowWindow(old, SW_RESTORE);
                SetForegroundWindow(old);
                CloseHandle(mtx);
                return 0;
            }
            Sleep(50);
        }
        CloseHandle(mtx);
        return 0;
    }

    // Per-Monitor V2；老系统退回系统级 DPI 感知
    typedef BOOL (WINAPI *SetCtxFn)(HANDLE);
    SetCtxFn setCtx = (SetCtxFn)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                                      "SetProcessDpiAwarenessContext");
    if (setCtx) setCtx((HANDLE)(LONG_PTR)-4);
    else SetProcessDPIAware();

    GdiplusStartupInput gi;
    ULONG_PTR gdip = 0;
    if (GdiplusStartup(&gdip, &gi, nullptr) != Ok) return 1;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, (LPCWSTR)IDI_APPLICATION);
    wc.lpszClassName = kClass;
    if (!RegisterClassExW(&wc)) { GdiplusShutdown(gdip); return 1; }

    g_scale = 1.0f;
    // 默认 980×660 客户区；工作区更小时按工作区收缩（挂机宝常见 1024×768）
    RECT wa = {0, 0, 1024, 768};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int cw = 980, ch = 660;
    {
        // 测试钩子：TYPESTAT_UI_W/H 覆盖初始客户区（逻辑像素），用于在 1024×768 上验证 150% 排版
        wchar_t b[16];
        if (GetEnvironmentVariableW(L"TYPESTAT_UI_W", b, 16) > 0) { int v = _wtoi(b); if (v >= 640) cw = v; }
        if (GetEnvironmentVariableW(L"TYPESTAT_UI_H", b, 16) > 0) { int v = _wtoi(b); if (v >= 420) ch = v; }
    }
    RECT probe = {0, 0, cw, ch};
    AdjustWindowRectEx(&probe, WS_OVERLAPPEDWINDOW, FALSE, 0);
    int maxW = (wa.right - wa.left) - 8;
    int maxH = (wa.bottom - wa.top) - 8;
    int frameW = (probe.right - probe.left) - cw;
    int frameH = (probe.bottom - probe.top) - ch;
    if (cw + frameW > maxW) cw = maxW - frameW;
    if (ch + frameH > maxH) ch = maxH - frameH;
    if (cw < 800) cw = 800;
    if (ch < 600) ch = 600;

    RECT r = {0, 0, cw, ch};
    AdjustWindowRectEx(&r, WS_OVERLAPPEDWINDOW, FALSE, 0);
    // 居中放到工作区内（CW_USEDEFAULT 会按"级联"摆放，容易压到任务栏）
    int ww = r.right - r.left, wh = r.bottom - r.top;
    int wx = wa.left + ((wa.right - wa.left) - ww) / 2;
    int wy = wa.top + ((wa.bottom - wa.top) - wh) / 2;
    if (wx < wa.left) wx = wa.left;
    if (wy < wa.top) wy = wa.top;

    HWND h = CreateWindowExW(0, kClass, L"TypeStat 打字统计", WS_OVERLAPPEDWINDOW,
                             wx, wy, ww, wh,
                             nullptr, nullptr, inst, nullptr);
    if (!h) { GdiplusShutdown(gdip); return 1; }

    LoadData();
    {   // 测试钩子：TYPESTAT_UI_VIEW=settings 直接打开设置页
        wchar_t v[32] = {0};
        if (GetEnvironmentVariableW(L"TYPESTAT_UI_VIEW", v, 32) > 0 && _wcsicmp(v, L"settings") == 0) {
            g_view = 1;
            LoadSettings();
        }
    }
    ShowWindow(h, show);
    UpdateWindow(h);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    DeleteFonts();
    GdiplusShutdown(gdip);
    if (mtx) CloseHandle(mtx);
    return 0;
}
