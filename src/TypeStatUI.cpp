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
// 主题：颜色集中在 Theme 结构里，Light/Dark 两套都定义。跟随系统 AppsUseLightTheme，
// 收到 WM_SETTINGCHANGE(ImmersiveColorSet) 实时切换，无需重启；标题栏用 DWM 深色属性同步。
#define __USE_MINGW_ANSI_STDIO 1
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>    // PortAlive 裸 socket（必须在 windows.h 之前）
#include <ws2tcpip.h>
#include <windows.h>
#include <imm.h>
#include <objidl.h>      // PROPID（GDI+ 头文件需要，WIN32_LEAN_AND_MEAN 下不自带）
#include <gdiplus.h>
#include <winhttp.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <math.h>
#include <string>
#include <vector>
#include <utility>
#include "common.h"
#include "json_min.h"
#include "update_common.h"
#include "update_client.h"
#include "ui/ShellView.h"   // v0.6：Direct2D 渲染底座 + 主窗口骨架（--gdi 可回退）
#include "ui/D2DBase.h"     // Diag()：D2D 初始化诊断
#include "ui/LivePipe.h"    // 第 3 轮：命名管道实时通知（失败回退 HTTP 轮询）

using namespace Gdiplus;

#define TS_UI_VER    "0.6.0"
#define TS_UI_VER_W  L"0.6.0"
static const wchar_t* kClass = L"TypeStatUIWnd";

// ---------- 渲染后端 ----------
// v0.6 第 2 轮：默认走 Direct2D + DirectWrite 底座（TsShell::Frame 绘制新骨架，
// 数据为占位值）；--gdi 参数或 TYPESTAT_UI_GDI=1 时回退旧 GDI+ 路径（v0.5.15
// 的全部界面与逻辑原样保留，可作为回归对照与诊断通道）。
// --dcrt / TYPESTAT_UI_DCRT=1：强制 DC 呈现路径（远程接管的控制台上
// HwndRenderTarget 呈现可能不出屏，挂机宝场景用它；本地真机不需要）。
// D2D 初始化失败也会自动回退，进程永远可用。
static bool g_useD2D  = true;
static bool g_forceDcrt = false;

// ---------- 应用图标 ----------
// 资源 ID 1（src/app.rc → app.ico，9 个尺寸）。按目标尺寸取最合适的一档，
// 而不是先取 32px 再让系统缩，否则高 DPI 下标题栏图标会糊。
// 资源缺失（例如手工替换 exe）时退回系统默认图标，不留下空图标。
static HICON AppIcon(int cx, int cy) {
    static struct { int cx; HICON h; } s_cache[6] = {};
    for (const auto& c : s_cache) if (c.h && c.cx == cx) return c.h;
    HICON h = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1),
                                IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR);
    if (!h) h = (HICON)LoadImageW(nullptr, (LPCWSTR)IDI_APPLICATION, IMAGE_ICON, cx, cy, LR_SHARED);
    if (h) for (auto& c : s_cache) if (!c.h) { c.cx = cx; c.h = h; break; }
    return h;
}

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
    Color accentSoft;  // 主色浅底（更新横幅）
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
    Color(255, 232, 240, 255),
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
    Color(255, 30, 48, 78),
    Color(255, 44, 48, 56),
    Color(255, 74, 222, 128),
    Color(255, 240, 120, 120),
    L"Microsoft YaHei UI",
    L"Segoe UI"
};

static const Theme* g_theme = &kLight;

// 读系统主题：AppsUseLightTheme=0 表示深色。键缺失（如 Server Core）按浅色处理。
static bool ReadSysDark() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    DWORD v = 1, sz = sizeof(v);
    RegQueryValueExW(k, L"AppsUseLightTheme", nullptr, nullptr, (BYTE*)&v, &sz);
    RegCloseKey(k);
    return v == 0;
}

// 应用主题：先切客户区配色指针，再把 DWM 标题栏切到一致的模式。
// 返回值：主题是否发生了变化（调用方据此决定要不要重绘）。
static bool ApplyTheme(HWND h) {
    bool dark = ReadSysDark();
    const Theme* want = dark ? &kDark : &kLight;
    bool changed = (want != g_theme);
    g_theme = want;

    // 深色标题栏：DWMWA_USE_IMMERSIVE_DARK_MODE（老版本常量是 19，Win11 为 20）。
    // dwmapi 动态加载，不引入新的链接依赖。
    if (h) {
        typedef HRESULT (WINAPI *DwmSetFn)(HWND, DWORD, const void*, DWORD);
        static DwmSetFn fn = nullptr;
        if (!fn) {
            HMODULE dm = GetModuleHandleW(L"dwmapi.dll");
            fn = dm ? (DwmSetFn)(void*)GetProcAddress(dm, "DwmSetWindowAttribute") : nullptr;
        }
        if (fn) {
            BOOL on = dark ? TRUE : FALSE;
            if (fn(h, 20, &on, sizeof(on)) != S_OK)
                fn(h, 19, &on, sizeof(on));
            // 非客户区不会自己重画，动一下 frame 让标题栏立即生效
            SetWindowPos(h, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                         SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
    }
    return changed;
}

// ---------- 数据 ----------
struct AppRow { std::wstring app; std::wstring full; long long chars = 0; long long bulk = 0;
                long long commit = 0, passthru = 0; };
struct DayRow { std::wstring day; long long chars = 0; };

struct Summary {
    bool      ok = false;
    long long chars = 0, commit = 0, passthru = 0, bulk = 0;
    long long pwdSkip = 0, cancel = 0, noop = 0, events = 0;
    std::vector<AppRow> apps;
    std::vector<DayRow> days;
};

// 时间范围（统计页顶部 Tab）；API 参数由 LoadData 的 kRangeApi 等价表给出
static const wchar_t* kRangeName[4] = {L"今日", L"近 7 天", L"近 30 天", L"全部"};

static struct {
    bool        serverUp = false;
    int         port = 0;
    std::string token;
    Summary     today, yest, all, week, r30;
    wchar_t     updated[16] = L"--:--:--";
    wchar_t     err[128] = {0};
    int         retention = 365;
} g_data;

// ---------- 图表悬停 ----------
// DrawTrend 每帧把自己的绘图区与数据源登记在这里；WndProc 的 WM_MOUSEMOVE
// 据此反算悬停的天。只在悬停天变化时重绘，鼠标微动不产生任何绘制。
static bool           g_trackLeave = false;  // TrackMouseEvent 是否已注册
static int            g_hoverDay   = -1;     // 悬停的天（DrawTrend 的 days 下标）
static const Summary* g_plotSum    = nullptr; // 当前可见趋势图的数据源（指向 static 存储）
static RectF          g_plotRect;            // 绘图区（逻辑坐标）

// ---------- 设置页 ----------
struct SettingsState {
    bool ok = false;
    bool paused = false;
    bool autostart = false;
    int  retention = 365;
    std::wstring newapp = L"notify";   // auto / notify / off
    std::wstring proxy;                // 更新用 HTTP 代理，空=直连
    std::wstring mirror = L"ghproxy";  // 更新镜像源（TsMirrorDef::id）
    std::wstring mode;
    std::vector<std::wstring> wl;
    std::wstring err;
    unsigned long long errTick = 0;
};
static SettingsState g_set;
static int          g_view = 0;        // 0=统计 1=设置 2=应用详情 3=网络设置
static int          g_rangeIdx = 0;    // 统计页时间范围（kRangeApi 下标）
static std::wstring g_edit;            // 添加白名单的输入框
static bool         g_editFocus = false;
static std::wstring g_retEdit;         // 自定义保留天数的输入框
static bool         g_retEditFocus = false;
static float        g_setScroll = 0.f; // 设置页滚动偏移
static float        g_setMaxScroll = 0.f;
static std::wstring g_proxyEdit;       // 网络代理输入框
static bool         g_proxyFocus = false;
static float        g_netScroll = 0.f;    // 网络设置页滚动偏移
static float        g_netMaxScroll = 0.f;

// ---------- 应用详情页 ----------
struct AppDetail {
    bool       ok = false;
    bool       loading = false;
    std::wstring full;                 // 查询名（原始进程名，如 chrome.exe）
    std::wstring disp;                 // 显示名（如 chrome）
    int        rangeIdx = 0;           // 详情范围：0=7d 1=30d 2=all
    Summary    sum;
    std::wstring err;
};
static AppDetail g_detail;

// ---------- 应用明细页（第 4 轮）：仅按当前范围缓存列表 + 选中应用详情 ----------
struct AppsPageData {
    bool         loaded = false;
    int          range = 0;            // 0=7d 1=30d 2=all
    std::wstring selectedFull;         // 选中的数据库进程名（空=未选中）
    Summary      list;                 // /api/summary?range=<当前范围>
    bool         detailOk = false;
    Summary      detail;               // /api/app?name=<选中>&range=<当前范围>
};
static AppsPageData g_appsPage;
static const wchar_t* kAppRangeApi[3] = { L"7d", L"30d", L"all" };

// 当前范围对应的 Summary（g_rangeIdx -> g_data）
static const Summary& SumFor(int idx) {
    switch (idx) {
    case 1:  return g_data.week;
    case 2:  return g_data.r30;
    case 3:  return g_data.all;
    default: return g_data.today;
    }
}

// 前向声明：FetchApp 依赖下面的 FillSummary / 民用历补齐，DoAction 先用
static bool FetchApp(int port, const std::string& token, AppDetail& d);
static void LoadData();
static void SyncShellOverview();
static void LoadAppsData();
static void LoadSelectedApp();
static void SyncAppsView();
static void LoadSettingsPage();
static void SyncSettingsView();
static void RunSelfcheck();
static void RefreshRuntimeFlags(bool force);
static void InitOnboarding();
static void HandleShellAction(HWND h, int act);

// ---------- 缩放 ----------
static float g_scale = 1.0f;
static UINT  g_dpi = 0;
static HWND  g_hwnd = nullptr;

// 仅测试用：--dpi 144 / 环境变量 TYPESTAT_UI_DPI 强制按指定 DPI 渲染，
// 便于在 100% 的测试机上复现高缩放布局。发布版无参数时恒为 0。
static UINT g_dpiTest = 0;
static int  g_viewTest = -1;   // 仅测试用：--view 1 直接打开设置页

static inline float S(float v) { return v * g_scale; }
// 逻辑矩形 -> 物理矩形
static inline RectF P(const RectF& r) {
    return RectF(S(r.X), S(r.Y), S(r.Width), S(r.Height));
}

// 逻辑客户区尺寸（DIP，96 DPI 下的像素）是窗口几何的唯一权威：
// 物理尺寸恒等于 逻辑 × DPI。0.5.2 及更早只存"物理像素"，切换缩放后窗口
// 物理大小不变而绘制按新 DPI 放大，逻辑可视区越来越小——300% 时只剩
// 327×220，设置页自然"只剩一个标题"。
static float g_logW = 980.f;
static float g_logH = 660.f;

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

// JSON 解析见 json_min.h（v0.5 起抽到独立头文件，更新清单也用它）

// ---------- HTTP ----------
// 端口探活：非阻塞 connect + 300ms select。某些环境下连"未监听"端口不是快速
// RST 而是 SYN 被丢（实测 >2s 才失败），WinHttp 的 connect 超时不可靠。
// 先用裸 socket 短路，把"服务已死"的代价压到 300ms 以内。
static bool PortAlive(int port) {
    if (port <= 0) return false;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons((u_short)port);
    connect(s, (sockaddr*)&a, sizeof(a));
    fd_set w;
    FD_ZERO(&w);
    FD_SET(s, &w);
    timeval tv = {0, 300000};
    bool ok = select(0, nullptr, &w, nullptr, &tv) > 0;
    closesocket(s);
    return ok;
}

static bool HttpSend(int port, const wchar_t* method, const wchar_t* path,
                     const std::string& body, const std::string& token, std::string& out) {
    if (!PortAlive(port)) return false;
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
    const JVal* na = root.get("newapp");
    if (na && na->t == JVal::STR) g_set.newapp = na->asW();
    const JVal* px = root.get("proxy");
    if (px && px->t == JVal::STR) g_set.proxy = px->asW();
    const JVal* mi = root.get("mirror");
    if (mi && mi->t == JVal::STR && TsMirrorValid(mi->asW().c_str()))
        g_set.mirror = mi->asW();
    if (!g_proxyFocus) g_proxyEdit = g_set.proxy;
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

static void SetErr(const std::wstring& e);

// ---------- 自动更新：状态机 ----------
// 网络与校验在 update_client.h；本段只负责线程、状态、进度和交互。
// 约束：工作线程绝不碰 HWND 以外的 UI 状态；字符串一律在 g_updCs 下读写。
enum UpdPhase {
    UP_IDLE = 0,
    UP_CHECKING,
    UP_UPTODATE,
    UP_AVAIL,
    UP_DOWNLOADING,
    UP_READY,
    UP_ERROR,
};

struct UpdateState {
    volatile LONG phase = UP_IDLE;
    volatile LONG pct = 0;        // 0..1000
    volatile LONG mirror = 0;     // 0=直连 1..=镜像
    volatile LONG busy = 0;
    volatile LONG haveInfo = 0;
    std::wstring proxy;
    std::wstring src;             // 本次检查/下载使用的镜像源 id
    std::wstring ver, changelog, url, sha, err, stage, pageUrl, zipPath;
    unsigned long long size = 0;
    unsigned long long got = 0;
};
static UpdateState g_upd;
static CRITICAL_SECTION g_updCs;
static bool g_updCsInit = false;
static HWND g_updHwnd = nullptr;
static volatile LONG g_updBannerHide = 0;
static bool g_updLaunching = false;
static int  g_autoTries = 0;

#define WM_APP_UPDATE       (WM_APP + 21)
#define WM_APP_UPDATE_POPUP (WM_APP + 22)

static void UpdLock()   { if (g_updCsInit) EnterCriticalSection(&g_updCs); }
static void UpdUnlock() { if (g_updCsInit) LeaveCriticalSection(&g_updCs); }
static int  UpdPhaseNow() { return (int)InterlockedCompareExchange(&g_upd.phase, 0, 0); }
static bool UpdBusy()     { return InterlockedCompareExchange(&g_upd.busy, 0, 0) != 0; }
static bool UpdHaveInfo() { return InterlockedCompareExchange(&g_upd.haveInfo, 0, 0) != 0; }
static void UpdPost()     { if (g_updHwnd) PostMessageW(g_updHwnd, WM_APP_UPDATE, 0, 0); }

static void UpdSetPhase(int ph) {
    InterlockedExchange(&g_upd.phase, ph);
    UpdPost();
}

static unsigned long long UpdNowFt() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

// 启动自动检查：默认开，可在设置页关掉；环境变量只用于自动化测试
static bool UpdAutoCheckEnabled() {
    wchar_t env[8] = {0};
    if (GetEnvironmentVariableW(L"TYPESTAT_UPDATE_NO_AUTOCHECK", env, 8) > 0) return false;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\TypeStat\\UI", 0, KEY_READ, &k) != ERROR_SUCCESS)
        return true;
    DWORD v = 1, cb = sizeof(v), type = 0;
    LONG rc = RegQueryValueExW(k, L"AutoCheck", nullptr, &type, (BYTE*)&v, &cb);
    RegCloseKey(k);
    if (rc != ERROR_SUCCESS || type != REG_DWORD || cb != sizeof(v)) return true;
    return v != 0;
}

static void UpdSetAutoCheck(bool on) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\TypeStat\\UI", 0, nullptr, 0,
                        KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    DWORD v = on ? 1 : 0;
    RegSetValueExW(k, L"AutoCheck", 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
    RegCloseKey(k);
}

static bool UpdShouldAutoCheck() {
    if (!UpdAutoCheckEnabled()) return false;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\TypeStat\\UI", 0, KEY_READ, &k) != ERROR_SUCCESS)
        return true;
    unsigned long long last = 0;
    DWORD cb = sizeof(last), type = 0;
    LONG rc = RegQueryValueExW(k, L"LastUpdateCheck", nullptr, &type, (BYTE*)&last, &cb);
    RegCloseKey(k);
    if (rc != ERROR_SUCCESS || type != REG_QWORD || cb != sizeof(last)) return true;
    const unsigned long long day = 24ull * 60 * 60 * 10000000ull;
    return (UpdNowFt() - last) > day;      // 时钟回拨时差值为负（无符号溢出）→ 直接检查
}

static void UpdSaveLastCheck() {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\TypeStat\\UI", 0, nullptr, 0,
                        KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    unsigned long long now = UpdNowFt();
    RegSetValueExW(k, L"LastUpdateCheck", 0, REG_QWORD, (const BYTE*)&now, sizeof(now));
    RegCloseKey(k);
}

static void UpdOpenPage() {
    std::wstring page;
    UpdLock(); page = g_upd.pageUrl; UpdUnlock();
    if (page.empty()) page = TS_RELEASE_PAGE;
    ShellExecuteW(g_updHwnd, L"open", page.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// 只在"一个 HTTP 响应都没拿到"时提示断网；清单格式错误留给卡片里的错误文案
static void UpdShowNetPopup() {
    std::wstring page;
    UpdLock(); page = g_upd.pageUrl; UpdUnlock();
    if (page.empty()) page = TS_RELEASE_PAGE;
    int r = MessageBoxW(g_updHwnd,
        L"当前网络无法连接更新服务器。\n\n"
        L"jsDelivr 与 GitHub 都不可达，可能是网络受限或代理设置不正确。\n"
        L"是否打开 GitHub 发布页手动下载？",
        L"TypeStat 检查更新", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2);
    if (r == IDYES) UpdOpenPage();
}

static void UpdProgressCb(void*, unsigned long long got, unsigned long long total) {
    unsigned long long denom = total ? total : g_upd.size;
    int pct = denom ? (int)(got * 1000ull / denom) : 0;
    if (pct > 1000) pct = 1000;
    LONG old = InterlockedExchange(&g_upd.pct, pct);
    g_upd.got = got;
    static DWORD last = 0;
    DWORD now = GetTickCount();
    if (pct != old && now - last >= 200) { last = now; UpdPost(); }
}

static void UpdAttemptCb(void*, int mirror) {
    InterlockedExchange(&g_upd.mirror, mirror);
    InterlockedExchange(&g_upd.pct, 0);
    UpdLock();
    if (mirror == 0) {
        g_upd.stage = L"正在直连下载…";
    } else {
        wchar_t b[96];
        swprintf_s(b, L"直连失败，正在通过镜像 %d 重试…", mirror);
        g_upd.stage = b;
    }
    UpdUnlock();
    UpdPost();
}

static DWORD WINAPI UpdCheckThread(LPVOID param) {
    bool manual = param != nullptr;
    TsUpdateInfo info;
    std::wstring err, used, stage, proxy, mirror;
    UpdLock(); proxy = g_upd.proxy; mirror = g_upd.src; UpdUnlock();

    bool netFail = false;
    bool ok = TsFetchLatest(proxy, L"TypeStat/" TS_UI_VER_W, info, err, netFail, used, stage,
                            TS_UI_VER_W, mirror.c_str());
    if (!ok) {
        UpdLock();
        g_upd.err = err;
        g_upd.stage.clear();
        UpdUnlock();
        UpdSetPhase(UP_ERROR);
        InterlockedExchange(&g_upd.busy, 0);
        if (manual && netFail && g_updHwnd)
            PostMessageW(g_updHwnd, WM_APP_UPDATE_POPUP, 0, 0);
        return 0;
    }

    UpdSaveLastCheck();
    UpdLock();
    g_upd.ver = info.version;
    g_upd.changelog = info.changelog;
    g_upd.url = info.url;
    g_upd.sha = info.sha256;
    g_upd.size = info.size;
    g_upd.pageUrl = info.page;
    g_upd.err.clear();
    g_upd.stage = L"清单来源：" + used;
    UpdUnlock();

    bool newer = TsCompareVersion(info.version.c_str(), TS_UI_VER_W) > 0;
    InterlockedExchange(&g_upd.haveInfo, newer ? 1 : 0);
    if (newer) {
        InterlockedExchange(&g_updBannerHide, 0);   // 新检测到版本，重新显示横幅
    }
    UpdSetPhase(newer ? UP_AVAIL : UP_UPTODATE);
    InterlockedExchange(&g_upd.busy, 0);
    return 0;
}

static DWORD WINAPI UpdDownloadThread(LPVOID) {
    TsUpdateInfo info;
    std::wstring proxy, mirror;
    UpdLock();
    info.version = g_upd.ver;
    info.url = g_upd.url;
    info.sha256 = g_upd.sha;
    info.size = g_upd.size;
    info.page = g_upd.pageUrl;
    proxy = g_upd.proxy;
    mirror = g_upd.src;
    UpdUnlock();

    std::wstring dir = TsDataFile(L"update");
    TsDlCb cb;
    cb.attempt = UpdAttemptCb;
    cb.progress = UpdProgressCb;
    TsDownloadOut out;
    bool ok = !dir.empty() &&
              TsDownloadPackage(info, proxy, L"TypeStat/" TS_UI_VER_W, dir,
                                mirror.c_str(), cb, out);

    if (!ok) {
        UpdLock();
        g_upd.err = out.err.empty() ? L"下载失败" : out.err;
        g_upd.stage.clear();
        UpdUnlock();
        UpdSetPhase(UP_ERROR);
        InterlockedExchange(&g_upd.busy, 0);
        if (out.netFail && g_updHwnd)
            PostMessageW(g_updHwnd, WM_APP_UPDATE_POPUP, 0, 0);
        return 0;
    }

    UpdLock(); g_upd.zipPath = out.zipPath; UpdUnlock();
    InterlockedExchange(&g_upd.pct, 1000);
    UpdSetPhase(UP_READY);
    InterlockedExchange(&g_upd.busy, 0);
    return 0;
}

static void StartCheck(bool manual) {
    if (!g_updCsInit) return;
    if (InterlockedCompareExchange(&g_upd.busy, 1, 0) != 0) return;
    InterlockedExchange(&g_upd.phase, UP_CHECKING);
    InterlockedExchange(&g_upd.pct, 0);
    InterlockedExchange(&g_upd.mirror, 0);
    InterlockedExchange(&g_upd.haveInfo, 0);   // 重新检查后以新结果为准
    UpdLock();
    g_upd.proxy = g_set.proxy;
    g_upd.src = g_set.mirror;
    g_upd.err.clear();
    g_upd.stage = L"正在获取更新清单…";
    UpdUnlock();
    UpdPost();

    HANDLE t = CreateThread(nullptr, 0, UpdCheckThread,
                            (LPVOID)(manual ? (INT_PTR)1 : (INT_PTR)0), 0, nullptr);
    if (t) CloseHandle(t);
    else InterlockedExchange(&g_upd.busy, 0);
}

static void StartDownload() {
    if (!g_updCsInit) return;
    if (!UpdHaveInfo()) { StartCheck(true); return; }
    if (UpdPhaseNow() != UP_AVAIL && UpdPhaseNow() != UP_ERROR) return;
    if (InterlockedCompareExchange(&g_upd.busy, 1, 0) != 0) return;
    InterlockedExchange(&g_upd.phase, UP_DOWNLOADING);
    InterlockedExchange(&g_upd.pct, 0);
    InterlockedExchange(&g_upd.mirror, 0);
    UpdLock();
    g_upd.got = 0;
    g_upd.err.clear();
    g_upd.stage = L"正在连接下载服务器…";
    UpdUnlock();
    UpdPost();

    HANDLE t = CreateThread(nullptr, 0, UpdDownloadThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
    else InterlockedExchange(&g_upd.busy, 0);
}

// 下载完成 → 启动 updater → 通知 loader/server 退出 → 本进程立即退出
static void UpdLaunch() {
    if (g_updLaunching) return;
    std::wstring zip;
    UpdLock(); zip = g_upd.zipPath; UpdUnlock();

    std::wstring dir = TsExeDir();
    std::wstring upd = dir + L"\\TypeStatUpdater.exe";
    if (zip.empty() || GetFileAttributesW(zip.c_str()) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(upd.c_str()) == INVALID_FILE_ATTRIBUTES) {
        UpdLock();
        g_upd.err = L"更新程序或安装包缺失，请重新安装或手动下载";
        UpdUnlock();
        UpdSetPhase(UP_ERROR);
        return;
    }
    g_updLaunching = true;

    std::wstring cmd = L"\"" + upd + L"\" --zip \"" + zip + L"\" --dir \"" + dir + L"\" --wait 25";
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(upd.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0,
                        nullptr, dir.c_str(), &si, &pi)) {
        g_updLaunching = false;
        UpdLock();
        g_upd.err = L"无法启动更新程序，请手动下载安装";
        UpdUnlock();
        UpdSetPhase(UP_ERROR);
        TsUpdateLog("CreateProcess updater failed err=%lu", GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    TsUpdateLog("updater launched, zip=%s", TsNarrow(zip).c_str());

    // loader 收到 Stop 会顺带停掉 server；再单独通知一次，防止 loader 不在
    HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, TS_STOP_EVENT);
    if (ev) { SetEvent(ev); CloseHandle(ev); }
    HANDLE se = OpenEventW(EVENT_MODIFY_STATE, FALSE, TS_SERVER_STOP);
    if (se) { SetEvent(se); CloseHandle(se); }

    PostMessageW(g_updHwnd, WM_CLOSE, 0, 0);   // 主程序立即退出，把文件让给 updater
}

static bool ValidProxyText(const std::wstring& s) {
    if (s.empty()) return true;
    if (s.size() > 64) return false;
    std::wstring t = s;
    if (t.rfind(L"http://", 0) == 0) t = t.substr(7);
    if (t.find(L"://") != std::wstring::npos) return false;
    if (t.find(L'/') != std::wstring::npos || t.find(L'@') != std::wstring::npos) return false;
    size_t colon = t.rfind(L':');
    if (colon == std::wstring::npos || colon == 0 || colon + 1 >= t.size()) return false;
    int port = _wtoi(t.c_str() + colon + 1);
    if (port < 1 || port > 65535) return false;
    for (size_t i = 0; i < colon; ++i) {
        wchar_t c = t[i];
        bool okc = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                   (c >= L'0' && c <= L'9') || c == L'.' || c == L'-' ||
                   c == L'_' || c == L'[' || c == L']';
        if (!okc) return false;
    }
    return true;
}

static void SaveProxy() {
    if (!ValidProxyText(g_proxyEdit)) {
        SetErr(L"代理格式应为 host:port，例如 127.0.0.1:7890");
        return;
    }
    std::string p(g_proxyEdit.begin(), g_proxyEdit.end());
    std::string j = "{\"proxy\":\"" + p + "\"}";
    std::wstring err;
    if (PostSetting(L"/api/settings/proxy", j, err)) {
        g_proxyFocus = false;
        g_proxyEdit = g_set.proxy;   // 服务端会去掉 http:// 前缀
    } else {
        SetErr(err);
    }
}

// 选源后立即落盘；失败时把错误显示在设置页顶部（和代理一样）。
static void SaveMirror(const std::wstring& id) {
    if (!TsMirrorValid(id.c_str())) { SetErr(L"未知的镜像源"); return; }
    std::string m(id.begin(), id.end());
    std::string j = "{\"mirror\":\"" + m + "\"}";
    std::wstring err;
    if (!PostSetting(L"/api/settings/mirror", j, err)) SetErr(err);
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

// ---------- 窗口位置记忆 ----------
static UINT WinDpi(HWND h);          // 定义在窗口消息循环之前
// 存 HKCU\Software\TypeStat\UI（UI 本地偏好；config.ini 的唯一写者是 Server，UI 不碰）。
// 保存的是窗口外框（GetWindowRect 的物理像素），恢复前必须校验：
// 拔掉副屏或改分辨率后原坐标可能落在任何屏幕之外，直接恢复会让窗口"消失"。
// 更新器把旧文件改名为 *.old.<pid>，被占用的等到宿主退出后才能删。
// UI 重启时已无占用，顺手清掉；失败就留给下次或重启。
static void CleanUpdateLeftovers() {
    std::wstring dir = TsExeDir();
    if (dir.empty()) return;
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW((dir + L"\\TypeStat*.old.*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring p = dir + L"\\" + fd.cFileName;
        if (DeleteFileW(p.c_str()))
            TsUpdateLog("cleaned leftover %s", TsNarrow(p).c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static void SaveWinPos(HWND h) {
    RECT r;
    if (!h || !GetWindowRect(h, &r)) return;
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\TypeStat\\UI", 0, nullptr,
                        0, KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    DWORD v[4] = { (DWORD)r.left, (DWORD)r.top,
                   (DWORD)(r.right - r.left), (DWORD)(r.bottom - r.top) };
    static const wchar_t* names[4] = { L"WinX", L"WinY", L"WinW", L"WinH" };
    for (int i = 0; i < 4; ++i)
        RegSetValueExW(k, names[i], 0, REG_DWORD, (const BYTE*)&v[i], sizeof(DWORD));
    // 逻辑尺寸单独存：换缩放后按"逻辑尺寸 × 新 DPI"重建窗口，物理像素只作参考。
    // WinDpi 记录保存时窗口所在显示器的 DPI，供 0.5.2 及更早的记录换算。
    DWORD dpi = WinDpi(h);
    RegSetValueExW(k, L"WinDpi", 0, REG_DWORD, (const BYTE*)&dpi, sizeof(DWORD));
    DWORD lw = (DWORD)(g_logW + 0.5f), lh = (DWORD)(g_logH + 0.5f);
    RegSetValueExW(k, L"LogW", 0, REG_DWORD, (const BYTE*)&lw, sizeof(DWORD));
    RegSetValueExW(k, L"LogH", 0, REG_DWORD, (const BYTE*)&lh, sizeof(DWORD));
    RegCloseKey(k);
}

// logW/logH 返回 0 表示"旧记录没有逻辑尺寸"，调用方用默认 980×660 重建。
static bool LoadWinPos(RECT& out, UINT& dpiOut, float& logW, float& logH) {
    HKEY k;
    logW = 0.f; logH = 0.f;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\TypeStat\\UI",
                      0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    DWORD v[4] = { 0, 0, 0, 0 }, sz = sizeof(DWORD);
    static const wchar_t* names[4] = { L"WinX", L"WinY", L"WinW", L"WinH" };
    bool ok = true;
    for (int i = 0; i < 4; ++i)
        if (RegQueryValueExW(k, names[i], nullptr, nullptr, (BYTE*)&v[i], &sz)
                != ERROR_SUCCESS || sz != sizeof(DWORD)) ok = false;
    DWORD dpi = 0, dsz = sizeof(DWORD);
    if (RegQueryValueExW(k, L"WinDpi", nullptr, nullptr, (BYTE*)&dpi, &dsz)
            != ERROR_SUCCESS || dsz != sizeof(DWORD)) dpi = 0;
    DWORD lw = 0, lh = 0, lsz = sizeof(DWORD);
    bool hasLog = RegQueryValueExW(k, L"LogW", nullptr, nullptr, (BYTE*)&lw, &lsz)
                      == ERROR_SUCCESS && lsz == sizeof(DWORD);
    lsz = sizeof(DWORD);
    hasLog = hasLog && RegQueryValueExW(k, L"LogH", nullptr, nullptr, (BYTE*)&lh, &lsz)
                      == ERROR_SUCCESS && lsz == sizeof(DWORD);
    RegCloseKey(k);
    if (!ok) return false;
    dpiOut = dpi;
    out.left   = (LONG)v[0];
    out.top    = (LONG)v[1];
    out.right  = out.left + (LONG)v[2];
    out.bottom = out.top + (LONG)v[3];
    // 明显坏值（未保存过/被写坏）直接回退默认布局
    if (v[2] < 400 || v[3] < 300 || v[2] > 20000 || v[3] > 20000) return false;
    if (hasLog && lw >= 640 && lw <= 4000 && lh >= 420 && lh <= 3000) {
        logW = (float)lw; logH = (float)lh;
    }
    // 没有 LogW/LogH：0.5.2 之前存的是物理像素，换算成逻辑尺寸仅供日志参考，
    // 是否采用由调用方决定（被高 DPI 压扁过的尺寸不可信）。
    else if (dpi >= 96) {
        logW = (float)v[2] * 96.f / (float)dpi;
        logH = (float)v[3] * 96.f / (float)dpi;
    }
    return true;
}

// 校验并钳位：窗口必须落在某个显示器的工作区内（标题栏可见、不超屏）。
// 完全在屏幕外 → 返回 false，调用方回退默认居中布局。
static bool ClampWinRect(RECT& r) {
    HMONITOR mon = MonitorFromRect(&r, MONITOR_DEFAULTTONULL);
    if (!mon) return false;
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;
    int waW = mi.rcWork.right - mi.rcWork.left;
    int waH = mi.rcWork.bottom - mi.rcWork.top;
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w > waW) w = waW;
    if (h > waH) h = waH;
    // 旧版本可能存下过小的窗口；至少恢复到逻辑 640×420（不超过工作区）
    int minW = (int)S(640.f), minH = (int)S(420.f);
    if (minW > waW) minW = waW;
    if (minH > waH) minH = waH;
    if (w < minW) w = minW;
    if (h < minH) h = minH;
    LONG lx = r.left, ly = r.top;
    if (lx < mi.rcWork.left) lx = mi.rcWork.left;
    if (lx > mi.rcWork.right - w) lx = mi.rcWork.right - w;
    if (ly < mi.rcWork.top) ly = mi.rcWork.top;
    if (ly > mi.rcWork.bottom - h) ly = mi.rcWork.bottom - h;
    r.left = lx; r.top = ly;
    r.right = lx + w;
    r.bottom = ly + h;
    return true;
}

static void DoAction(int id) {
    g_hoverDay = -1;    // 任何交互都换屏，悬停态不留到新视图
    if (id == 1) { g_view = 0; return; }
    if (id == 2) { g_view = 1; g_setScroll = 0.f; g_proxyFocus = false; LoadSettings(); return; }
    if (id == 3) { g_view = 0; return; }          // 详情页：返回统计
    if (id == 67) {                               // 更新卡：进入网络设置
        g_view = 3; g_netScroll = 0.f;
        g_proxyFocus = false; g_editFocus = false; g_retEditFocus = false;
        LoadSettings(); return;
    }
    if (id == 68) { g_view = 1; g_setScroll = 0.f; g_proxyFocus = false; return; }
    if (id >= 80 && id <= 86) { SaveMirror(TsMirrorAt(id - 80).id); return; }
    if (id == 41) { g_editFocus = true; g_retEditFocus = false; g_proxyFocus = false; return; }
    if (id == 64) { g_proxyFocus = true; g_retEditFocus = false; g_editFocus = false; return; }
    if (id == 65) { SaveProxy(); return; }

    // 更新相关
    if (id == 60) { StartCheck(true); return; }
    if (id == 61) { StartDownload(); return; }     // 没有清单会先重新检查
    if (id == 62) { StartDownload(); return; }
    if (id == 63) { UpdOpenPage(); return; }
    if (id == 70) { g_view = 1; g_setScroll = 0.f; g_proxyFocus = false; LoadSettings(); return; }
    if (id == 71) { InterlockedExchange(&g_updBannerHide, 1); return; }
    if (id == 66) { UpdSetAutoCheck(!UpdAutoCheckEnabled()); return; }

    // 统计页时间范围 Tab（今日 / 7 天 / 30 天 / 全部）
    if (id >= 5 && id <= 8) {
        int idx = id - 5;
        if (idx != g_rangeIdx) { g_rangeIdx = idx; LoadData(); }
        return;
    }

    // 详情页范围 Tab（7 天 / 30 天 / 全部）
    if (id >= 600 && id <= 602) {
        if (g_view == 2 && g_detail.rangeIdx != id - 600) {
            g_detail.rangeIdx = id - 600;
            int port = 0; std::string token;
            if (ReadServerJson(port, token)) FetchApp(port, token, g_detail);
            else { g_detail.ok = false; g_detail.err = L"统计服务未运行"; }
        }
        return;
    }

    // 应用列表：点击整行进入详情
    if (id >= 500) {
        int i = id - 500;
        const Summary& s = SumFor(g_rangeIdx);
        if (i >= 0 && i < (int)s.apps.size()) {
            g_detail.disp = s.apps[i].app;
            g_detail.full = s.apps[i].full;
            // 今日没有"每日趋势"可看；其余范围直接跟随
            g_detail.rangeIdx = (g_rangeIdx == 0) ? 0 : g_rangeIdx - 1;
            g_view = 2;
            int port = 0; std::string token;
            if (ReadServerJson(port, token)) FetchApp(port, token, g_detail);
            else { g_detail.ok = false; g_detail.err = L"统计服务未运行"; }
        }
        return;
    }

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
    } else if (id == 24) {
        g_retEdit.clear();          // 留空并显示占位提示，避免在旧值后面追加
        g_retEditFocus = true;
        g_editFocus = false;
        return;
    } else if (id == 25) {
        int days = _wtoi(g_retEdit.c_str());
        if (days < 30 || days > 3650) { SetErr(L"保留天数需在 30 到 3650 之间"); return; }
        char j[48];
        sprintf_s(j, "{\"days\":%d}", days);
        ok = PostSetting(L"/api/settings/retention", j, err);
        if (ok) { g_retEditFocus = false; g_retEdit.clear(); }
    } else if (id == 26) {
        g_retEditFocus = false;
        g_retEdit.clear();
        return;
    } else if (id >= 50 && id <= 52) {
        static const char* kNA[3] = {"auto", "notify", "off"};
        std::string j = std::string("{\"mode\":\"") + kNA[id - 50] + "\"}";
        ok = PostSetting(L"/api/settings/newapp", j, err);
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

// ---------- 民用历（与服务端同一算法；只用于把"有记录的天"补齐成连续序列） ----------
static long long UiDaysFromCivil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? (unsigned)-3 : 9u)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (long long)era * 146097LL + (long long)doe - 719468LL;
}

static void UiCivilFromDays(long long z, int& y, unsigned& m, unsigned& d) {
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

static long long UiTodayDays() {
    SYSTEMTIME st; GetLocalTime(&st);
    return UiDaysFromCivil(st.wYear, st.wMonth, st.wDay);
}

// "2026-12-04" -> 天数序号；格式不对返回 LLONG_MIN
static long long UiDayNumOf(const std::wstring& day) {
    if (day.size() != 10 || day[4] != L'-' || day[7] != L'-') return LLONG_MIN;
    int y = (int)_wtoi(day.substr(0, 4).c_str());
    unsigned m = (unsigned)_wtoi(day.substr(5, 2).c_str());
    unsigned d = (unsigned)_wtoi(day.substr(8, 2).c_str());
    if (m < 1 || m > 12 || d < 1 || d > 31) return LLONG_MIN;
    return UiDaysFromCivil(y, m, d);
}

// 把 days 补齐成 [fromDays, toDays] 的连续序列（空天补 0），服务端只返回有记录的天。
// 输入 days 按 day 升序（SQL ORDER BY 保证）；上限保护防止异常数据把图表撑爆。
static void UiFillDays(Summary& s, long long fromDays, long long toDays) {
    if (!s.ok) return;
    if (toDays - fromDays + 1 > 4600) fromDays = toDays - 4599;
    if (fromDays > toDays) return;

    std::vector<DayRow> out;
    out.reserve((size_t)(toDays - fromDays + 1));
    size_t j = 0;
    for (long long d = fromDays; d <= toDays; ++d) {
        while (j < s.days.size()) {
            long long nd = UiDayNumOf(s.days[j].day);
            if (nd == LLONG_MIN || nd < d) { ++j; continue; }   // 范围外/坏数据，跳过
            break;
        }
        DayRow r;
        if (j < s.days.size()) {
            long long nd = UiDayNumOf(s.days[j].day);
            if (nd == d) { r = s.days[j]; ++j; }
        }
        int y; unsigned m, dd;
        UiCivilFromDays(d, y, m, dd);
        wchar_t key[16];
        swprintf_s(key, L"%04d-%02d-%02d", y, m, dd);
        r.day = key;
        out.push_back(std::move(r));
    }
    s.days.swap(out);
}

// 最近 n 天（含今天）
static void UiFillDaysBack(Summary& s, int n) {
    long long today = UiTodayDays();
    UiFillDays(s, today - (n - 1), today);
}

// "全部"：从第一天记录补齐到今天
static void UiFillDaysAll(Summary& s) {
    if (!s.ok || s.days.empty()) return;
    long long first = UiDayNumOf(s.days.front().day);
    if (first == LLONG_MIN) return;
    UiFillDays(s, first, UiTodayDays());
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
    s.pwdSkip = gi("pwd_skip");
    s.cancel = gi("cancel");
    s.noop = gi("noop");
    s.events = gi("events");
    s.ok = true;

    const JVal* apps = root.get("apps");
    if (apps && apps->t == JVal::ARR) {
        for (const auto& a : apps->arr) {
            if (a.t != JVal::OBJ) continue;
            const JVal* n = a.get("app");
            const JVal* c = a.get("chars");
            const JVal* b = a.get("bulk");
            const JVal* cm = a.get("commit");
            const JVal* ps = a.get("passthru");
            if (!n || !c) continue;
            AppRow r;
            r.full = n->asW();               // 查询名：数据库里的原始进程名
            r.app = r.full;                  // 显示名默认同查询名
            r.chars = c->asInt();
            r.bulk = b ? b->asInt() : 0;
            r.commit = cm ? cm->asInt() : 0;
            r.passthru = ps ? ps->asInt() : 0;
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

// 服务端只返回有记录的天；图上要连续序列，这里补齐空天
static void NormalizeWeek(Summary& w) {
    UiFillDaysBack(w, 7);
}

// ---------- 应用详情页：取数 ----------
static bool FetchApp(int port, const std::string& token, AppDetail& d) {
    if (d.full.empty()) return false;
    static const wchar_t* kR[3] = {L"7d", L"30d", L"all"};
    // full 是数据库进程名（[a-z0-9._-]），URL 安全，无需编码
    std::wstring path = std::wstring(L"/api/app?name=") + d.full +
                        L"&range=" + kR[d.rangeIdx];
    std::string body;
    d.loading = true;
    bool netOk = HttpGet(port, path.c_str(), body);
    d.loading = false;
    if (!netOk) { d.ok = false; d.err = L"请求失败：服务无响应"; return false; }
    JVal v;
    if (!ParseJson(body, v)) { d.ok = false; d.err = L"响应解析失败"; return false; }
    FillSummary(v, d.sum);
    if (!d.sum.ok) {
        const JVal* e = v.get("error");
        d.err = e ? e->asW() : L"加载失败";
        return false;
    }
    // 按详情范围补齐连续天序列
    if (d.rangeIdx == 0) UiFillDaysBack(d.sum, 7);
    else if (d.rangeIdx == 1) UiFillDaysBack(d.sum, 30);
    else UiFillDaysAll(d.sum);
    d.ok = true;                     // 成功时置 ok；此前只有 sum.ok 被置位，界面停在"加载中…"
    d.err.clear();
    return true;
}

static bool g_dataLoaded = false;      // 首次 LoadData 是否已完成（区分“加载中”与“服务未运行”）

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
            !FetchOne(port, L"7d", g_data.week) ||
            !FetchOne(port, L"30d", g_data.r30)) {
            wcscpy_s(g_data.err, L"读取统计数据失败");
            g_data.serverUp = false;
        }
        NormalizeWeek(g_data.week);
        UiFillDaysBack(g_data.r30, 30);
        UiFillDaysAll(g_data.all);
    } else {
        wcscpy_s(g_data.err, L"统计服务未运行，请先启动 TypeStatLoader.exe");
        g_data.today = Summary();
        g_data.yest = Summary();
        g_data.all = Summary();
        g_data.week = Summary();
        g_data.r30 = Summary();
    }

    SYSTEMTIME st; GetLocalTime(&st);
    swprintf_s(g_data.updated, L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);

    // 服务死了就别再打 /api/settings——PortAlive 之外的白费一次网络等待
    if (g_data.serverUp) {
        LoadSettings();   // 顺带刷新设置状态（暂停标记要反映到状态栏）
        // 详情页开着时同步刷新，保持定时器与手动 F5 一致
        if (g_view == 2 && !g_detail.full.empty())
            FetchApp(port, token, g_detail);
    } else {
        g_set.ok = false;
    }
    g_dataLoaded = true;
    SyncShellOverview();
    RefreshRuntimeFlags(false);
    SyncSettingsView();          // 同步权限/SAC Banner 所需字段（不触碰输入与焦点）
}

// ---------- D2D 概览数据快照（第 3 轮） ----------
// 只读 g_data / g_set，不改变原有业务逻辑；应用名取数据库中的进程名（无窗口标题/内容）。
static void SyncShellOverview() {
    if (!g_useD2D) return;
    TsShell::Overview o;
    if (!g_dataLoaded)                          o.status = TsShell::ST_LOADING;
    else if (!g_data.serverUp)                  o.status = TsShell::ST_SERVER_DOWN;
    else if (g_set.ok && g_set.paused)          o.status = TsShell::ST_PAUSED;
    else                                        o.status = TsShell::ST_OK;

    o.todayChars = g_data.today.chars; o.todayCommit = g_data.today.commit;
    o.todayPassthru = g_data.today.passthru;
    o.yestChars = g_data.yest.chars;   o.yestCommit = g_data.yest.commit;
    o.yestPassthru = g_data.yest.passthru;
    o.totalChars = g_data.all.chars;   o.totalCommit = g_data.all.commit;
    o.totalPassthru = g_data.all.passthru;

    if (g_data.serverUp) {
        for (const auto& a : g_data.today.apps) {
            if (a.chars <= 0) continue;
            TsShell::AppItem it;
            it.name = a.full.empty() ? a.app : a.full;   // 真实进程名
            it.chars = a.chars;
            it.commit = a.commit;
            it.passthru = a.passthru;
            o.apps.push_back(std::move(it));
        }
        for (const auto& d : g_data.week.days) {
            TsShell::DayItem it;
            it.day = d.day;
            it.chars = d.chars;
            o.days.push_back(std::move(it));
        }
    }
    o.updated = g_data.updated;
    TsShell::SetOverview(o);
}

// ---------- 应用明细页：定向取数（第 4 轮） ----------
// 只读本机现有 HTTP API：/api/health + /api/settings + 当前范围 /api/summary
// + 选中应用 /api/app；不扫描无关范围，不直接访问数据库/事件文件。
static void LoadAppsData() {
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
        LoadSettings();                    // 暂停状态等（应用页 Banner 用）
        Summary ns;
        if (FetchOne(port, kAppRangeApi[g_appsPage.range], ns)) {
            if (g_appsPage.range == 0) UiFillDaysBack(ns, 7);
            else if (g_appsPage.range == 1) UiFillDaysBack(ns, 30);
            else UiFillDaysAll(ns);
            g_appsPage.list = ns;
            // 切换范围后选中应用不在当前范围：清空选中（右侧回引导态）
            if (!g_appsPage.selectedFull.empty()) {
                bool found = false;
                for (const auto& ap : ns.apps) {
                    if (ap.full == g_appsPage.selectedFull && ap.chars > 0) {
                        found = true;
                        break;
                    }
                }
                if (!found) g_appsPage.selectedFull.clear();
            }
            if (!g_appsPage.selectedFull.empty()) {
                AppDetail d;
                d.full = g_appsPage.selectedFull;
                d.disp = g_appsPage.selectedFull;
                if (d.disp.size() > 4 &&
                    d.disp.compare(d.disp.size() - 4, 4, L".exe") == 0)
                    d.disp.resize(d.disp.size() - 4);
                d.rangeIdx = g_appsPage.range;
                if (FetchApp(port, token, d)) {
                    g_appsPage.detail = d.sum;
                    g_appsPage.detailOk = true;
                } else {
                    g_appsPage.detail = Summary();
                    g_appsPage.detailOk = false;
                }
            } else {
                g_appsPage.detail = Summary();
                g_appsPage.detailOk = false;
            }
        } else {
            g_data.serverUp = false;
            g_set.ok = false;
            g_appsPage.list = Summary();
            g_appsPage.detail = Summary();
            g_appsPage.detailOk = false;
        }
    } else {
        g_set.ok = false;
        g_appsPage.list = Summary();
        g_appsPage.detail = Summary();
        g_appsPage.detailOk = false;
    }

    SYSTEMTIME st;
    GetLocalTime(&st);
    swprintf_s(g_data.updated, L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
    g_appsPage.loaded = true;
    SyncAppsView();
    RefreshRuntimeFlags(false);
    SyncSettingsView();
}

// 切换选中应用：只重取 /api/app（当前范围详情），不重拉应用列表
static void LoadSelectedApp() {
    if (g_appsPage.selectedFull.empty()) {
        g_appsPage.detail = Summary();
        g_appsPage.detailOk = false;
        SyncAppsView();
        return;
    }
    int port = 0;
    std::string token;
    if (!ReadServerJson(port, token)) {
        g_data.serverUp = false;
        g_set.ok = false;
        g_appsPage.detail = Summary();
        g_appsPage.detailOk = false;
    } else {
        AppDetail d;
        d.full = g_appsPage.selectedFull;
        d.disp = g_appsPage.selectedFull;
        if (d.disp.size() > 4 &&
            d.disp.compare(d.disp.size() - 4, 4, L".exe") == 0)
            d.disp.resize(d.disp.size() - 4);
        d.rangeIdx = g_appsPage.range;
        if (FetchApp(port, token, d)) {
            g_data.serverUp = true;
            g_appsPage.detail = d.sum;
            g_appsPage.detailOk = true;
        } else {
            g_data.serverUp = false;
            g_set.ok = false;
            g_appsPage.detail = Summary();
            g_appsPage.detailOk = false;
        }
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    swprintf_s(g_data.updated, L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
    SyncAppsView();
}

static void SyncAppsView() {
    if (!g_useD2D) return;
    TsShell::AppsView a;
    if (!g_appsPage.loaded)                         a.status = TsShell::ST_LOADING;
    else if (!g_data.serverUp)                      a.status = TsShell::ST_SERVER_DOWN;
    else if (g_set.ok && g_set.paused)              a.status = TsShell::ST_PAUSED;
    else                                            a.status = TsShell::ST_OK;
    a.range = g_appsPage.range;
    a.updated = g_data.updated;
    if (g_data.serverUp) {
        a.totalChars = g_appsPage.list.chars;
        for (const auto& ap : g_appsPage.list.apps) {
            if (ap.chars <= 0) continue;
            TsShell::AppStat s;
            s.name = ap.full.empty() ? ap.app : ap.full;   // 真实进程名
            s.chars = ap.chars;
            s.commit = ap.commit;
            s.passthru = ap.passthru;
            s.bulk = ap.bulk;
            a.apps.push_back(std::move(s));
        }
        if (g_appsPage.range == 0)      a.rangeDays = 7;
        else if (g_appsPage.range == 1) a.rangeDays = 30;
        else {
            int nd = (int)g_appsPage.list.days.size();
            a.rangeDays = nd > 0 ? nd : 1;
        }
        a.selected = g_appsPage.selectedFull;
        a.detailOk = g_appsPage.detailOk && g_appsPage.detail.ok;
        if (a.detailOk) {
            a.detail.name = g_appsPage.selectedFull;
            a.detail.chars = g_appsPage.detail.chars;
            a.detail.commit = g_appsPage.detail.commit;
            a.detail.passthru = g_appsPage.detail.passthru;
            a.detail.bulk = g_appsPage.detail.bulk;
            a.detail.pwdSkip = g_appsPage.detail.pwdSkip;
            for (const auto& dr : g_appsPage.detail.days) {
                TsShell::DayItem it;
                it.day = dr.day;
                it.chars = dr.chars;
                a.detail.days.push_back(std::move(it));
            }
        }
    }
    TsShell::SetApps(a);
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

// 空态占位：主提示 + 副提示，垂直居中，统一弱化色
static void EmptyState(Graphics& g, const RectF& r, const wchar_t* main,
                       const wchar_t* sub = nullptr) {
    float cy = r.Y + r.Height * 0.5f;
    Txt(g, main, RectF(r.X, cy - 24.f, r.Width, 26.f), g_fRow, g_theme->textMuted, AL_CENTER);
    if (sub && *sub)
        Txt(g, sub, RectF(r.X, cy + 6.f, r.Width, 18.f), g_fAxis, g_theme->textMuted, AL_CENTER);
}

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

// 把多行 changelog 压成一行（卡片里只展示摘要，完整内容去发布页看）
static std::wstring OneLine(const std::wstring& s, size_t maxLen = 120) {
    std::wstring o;
    o.reserve(s.size());
    for (wchar_t c : s) {
        if (c == L'\r') continue;
        if (c == L'\n' || c == L'\t') {
            if (!o.empty() && o.back() != L' ') o += L' ';
        } else {
            o += c;
        }
    }
    while (!o.empty() && o.back() == L' ') o.pop_back();
    if (o.size() > maxLen) { o.resize(maxLen); o += L"…"; }
    return o;
}

static std::wstring SizeText(unsigned long long bytes) {
    wchar_t b[48];
    if (bytes >= 1024ull * 1024) swprintf_s(b, L"%.1f MB", (double)bytes / 1048576.0);
    else if (bytes >= 1024) swprintf_s(b, L"%.0f KB", (double)bytes / 1024.0);
    else swprintf_s(b, L"%llu B", bytes);
    return b;
}

static const wchar_t* MirrorName(const std::wstring& id) {
    for (int i = 0; i < TsMirrorCount(); ++i)
        if (id == TsMirrorAt(i).id) return TsMirrorAt(i).name;
    return TsMirrorAt(0).name;
}

// 更新卡底部操作带：发布页 / 网络设置 / 自动检查。
// 卡片窄（高缩放 + 小屏）时逐级收窄：先换短标签，再压按钮宽度，
// 避免和右侧"立即更新"压在一起（300% + 1080p 时卡片只有 ~312 逻辑宽）。
static float UpdateMainW(const RectF& cu) {
    if (cu.Width < 360.f) return 80.f;
    if (cu.Width < 460.f) return 88.f;
    return 100.f;
}

static void UpdateActions(Graphics& g, const RectF& cu, float by, float bh, bool ac) {
    const bool tiny = cu.Width < 360.f;
    const bool narrow = cu.Width < 460.f;
    const float pubW = tiny ? 64.f : (narrow ? 72.f : 100.f);
    const float netW = tiny ? 72.f : (narrow ? 80.f : 92.f);
    const float labW = tiny ? 22.f : (narrow ? 26.f : 124.f);
    const float inset = (bh < 28.f) ? 16.f : 18.f;
    float x = cu.X + inset;

    // 极窄时省掉"发布页"（设置页宽度 <360 只出现在 300% + 1080p）：
    // 发布页入口改到网络设置页标题栏，那里任何宽度都放得下。
    if (!tiny) {
        RectF rl(x, by, pubW, bh);
        DrawBtn(g, rl, narrow ? L"发布页" : L"打开发布页", false);
        HitAdd(rl, 63);
        x += pubW + 6.f;
    }

    RectF rn(x, by, netW, bh);
    DrawBtn(g, rn, L"网络设置", false);
    HitAdd(rn, 67);
    x += netW + 10.f;

    RectF ck(x, by + (bh - 14.f) * 0.5f, 14.f, 14.f);
    FillRound(g, ck, 3.f, ac ? g_theme->accent : g_theme->bg);
    StrokeRound(g, ck, 3.f, ac ? g_theme->accent : g_theme->cardBorder, 1.f);
    Txt(g, narrow ? L"自检" : L"启动时自动检查",
        RectF(x + 18.f, by - 2.f, labW, bh + 4.f), g_fSub, g_theme->textSec);
    HitAdd(RectF(x - 2.f, by - 2.f, labW + 22.f, bh + 4.f), 66);
}

static void PaintSettings(Graphics& g, float pad, float top, float w, float vh) {
    const float statusH = 34.f, gapX = 14.f;
    const float avail = vh - statusH - 14.f - top;

    // 宽屏两列、窄屏单列。阈值取 620：300% + 1080p 时整屏只剩 ~635 逻辑宽，
    // 双列仍比单列能多露出 3 张卡片，宽度也还放得下保留期按钮组。
    const bool twoCol = (w >= 620.f);

    // ---- 密度：先"舒适"，放不下换"紧凑"，再放不下才滚动 ----
    // 统计页每帧都用客户区高度算卡片/图表的可用高度，剩余空间给趋势图这个弹性
    // 元素，所以窗口多大都能撑满；设置页原来是一摞固定高度的卡片（150+90+84+68），
    // 高度不够时只能把最后几张裁掉。这里补上同样的弹性：
    //   1) 高度不够时整页降一档（卡片压扁、间距收窄、副标题让位）；
    //   2) 应用列表吃掉剩余高度；
    //   3) 压到最紧仍放不下，才退化成滚动。
    struct Metric { float hU, hP, hC, hA, gap; };
    Metric m = { 150.f, 90.f, 84.f, 68.f, 12.f };      // 舒适
    bool compact = false;
    {
        float leftNeed = m.hU + m.gap + m.hP + m.gap + m.hC + m.gap + m.hA;
        float need = twoCol ? leftNeed
                            : leftNeed + m.gap + m.hA + m.gap + m.hA + m.gap + 160.f;
        if (need > avail) {
            // 110+7+70+7+72+7+54 = 327：正好是 200% + 1080p（逻辑 960×540）
            // 能给的可用高度，这一档必须一屏放下，不能再留 9px 滚动。
            m = { 110.f, 70.f, 72.f, 54.f, 7.f };      // 紧凑
            compact = true;
        }
    }
    const float gap = m.gap, hU = m.hU, hP = m.hP, hC = m.hC, hA = m.hA;

    const float leftW  = twoCol ? floorf((w - gapX) * 0.56f + 0.5f) : w;
    const float rightW = twoCol ? (w - gapX - leftW) : w;
    const float colR   = pad + leftW + gapX;

    // 列表是弹性元素：两列时把右列剩余高度全给它
    const float listMin = compact ? 150.f : 180.f;
    float listH = twoCol ? (avail - (hA + gap) * 2.f) : (compact ? 200.f : 240.f);
    if (twoCol && listH < listMin) listH = listMin;

    const float leftH  = hU + gap + hP + gap + hC + gap + hA;
    const float rightH = hA + gap + hA + gap + listH;
    const float contentH = twoCol ? (leftH > rightH ? leftH : rightH)
                                  : (leftH + gap + hA + gap + hA + gap + listH);

    g_setMaxScroll = contentH > avail ? contentH - avail : 0.f;
    if (g_setScroll > g_setMaxScroll) g_setScroll = g_setMaxScroll;
    if (g_setScroll < 0.f) g_setScroll = 0.f;

    // 只在尺寸/密度变化时记一行：每帧都写会把日志刷满
    {
        static float lw = -1.f, lvh = -1.f, lav = -1.f, lch = -1.f;
        static int ltwo = -1, lcomp = -1;
        if (w != lw || vh != lvh || (int)twoCol != ltwo || (int)compact != lcomp ||
            avail != lav || contentH != lch) {
            lw = w; lvh = vh; ltwo = twoCol ? 1 : 0; lcomp = compact ? 1 : 0;
            lav = avail; lch = contentH;
            TsUpdateLog("settings layout: w=%.1f vh=%.1f twoCol=%d compact=%d leftW=%.1f avail=%.1f contentH=%.1f scroll=%.1f",
                        (double)w, (double)vh, twoCol ? 1 : 0, compact ? 1 : 0, (double)leftW,
                        (double)avail, (double)contentH, (double)g_setMaxScroll);
        }
    }

    // 可视区被挤得很矮时也给裁剪高度一个下限，免得 GDI+ 收到负高度整页画不出来。
    // 注意：这里的坐标全是「逻辑像素」，而 Graphics 画在 W×H 的物理位图上，
    // SetClip 不认 g_scale。必须用 P() 换成物理矩形，否则 200% 下裁剪区只有
    // 左上四分之一，页面看起来就像"内容显示不全"——这正是前几版没修掉的原因。
    float clipH = avail > 8.f ? avail + 4.f : 8.f;
    g.SetClip(P(RectF(0.f, top - 2.f, w + pad * 2.f, clipH)));
    float yL = top - g_setScroll;
    float yR = twoCol ? (top - g_setScroll) : (yL + leftH + gap);

    // 0) 软件更新
    {
        RectF cu(pad, yL, leftW, hU);
        SettingsCard(g, cu);

        int ph = UpdPhaseNow();
        bool busy = UpdBusy();
        bool ac = UpdAutoCheckEnabled();
        std::wstring uver, ulog, uerr, ustage;
        unsigned long long usize = 0, ugot = 0;
        UpdLock();
        uver = g_upd.ver; ulog = g_upd.changelog; uerr = g_upd.err;
        ustage = g_upd.stage; usize = g_upd.size; ugot = g_upd.got;
        UpdUnlock();

        std::wstring mainText, detail;
        Color mainColor = g_theme->textPri;
        switch (ph) {
        case UP_CHECKING:
            mainText = L"正在检查更新…";
            detail = ustage.empty() ? L"正在获取清单" : ustage;
            break;
        case UP_UPTODATE:
            mainText = L"已是最新版本";
            mainColor = g_theme->ok;
            detail = L"当前 v" TS_UI_VER_W L"，无需更新";
            break;
        case UP_AVAIL:
            mainText = L"发现新版本 v" + uver;
            mainColor = g_theme->accent;
            detail = ulog.empty() ? L"包含最新改进，建议更新" : OneLine(ulog);
            break;
        case UP_DOWNLOADING: {
            mainText = L"正在下载 v" + uver;
            int pct = (int)InterlockedCompareExchange(&g_upd.pct, 0, 0);
            detail = ustage;
            if (pct > 0) {
                wchar_t b[160];
                swprintf_s(b, L"%d%% · %s / %s", pct / 10,
                           SizeText(ugot).c_str(), SizeText(usize).c_str());
                detail = b;
                if (InterlockedCompareExchange(&g_upd.mirror, 0, 0) > 0) {
                    detail += L" · 镜像 ";
                    detail += (wchar_t)(L'0' + InterlockedCompareExchange(&g_upd.mirror, 0, 0));
                }
            }
            break;
        }
        case UP_READY:
            mainText = L"下载完成，正在重启安装…";
            mainColor = g_theme->ok;
            detail = L"窗口会自动关闭，安装完成后重新打开";
            break;
        case UP_ERROR:
            mainText = uerr.empty() ? L"更新失败" : uerr;
            mainColor = g_theme->off;
            detail = g_set.proxy.empty()
                ? L"可在「网络代理」填 HTTP 端口，或打开发布页手动下载"
                : L"当前代理可能不通；清空代理重试，或打开发布页手动下载";
            break;
        default:
            mainText = L"尚未检查更新";
            detail = L"每天首次启动会自动检查一次，也可以手动检查";
            break;
        }

        if (compact) {
            // 紧凑版：标题、版本、按钮压到同一行，底部只留一条操作带
            Txt(g, L"软件更新", RectF(cu.X + 16.f, cu.Y + 9.f, 84.f, 22.f),
                g_fSection, g_theme->textPri);
            Txt(g, L"v" TS_UI_VER_W, RectF(cu.X + 100.f, cu.Y + 11.f, 56.f, 18.f),
                g_fAxis, g_theme->textMuted);
            RectF bu(cu.X + cu.Width - 16.f - 92.f, cu.Y + 8.f, 92.f, 28.f);
            if (busy) {
                DrawBtn(g, bu, ph == UP_DOWNLOADING ? L"下载中…" : L"检查中…", false);
            } else {
                DrawBtn(g, bu, L"检查更新", false);
                HitAdd(bu, 60);
            }

            float mw = cu.Width - 32.f - 100.f;
            if (mw < 100.f) mw = 100.f;
            Txt(g, mainText.c_str(), RectF(cu.X + 16.f, cu.Y + 34.f, mw, 22.f),
                g_fRow, mainColor);
            Txt(g, detail.c_str(), RectF(cu.X + 16.f, cu.Y + 56.f, cu.Width - 32.f, 16.f),
                g_fAxis, g_theme->textMuted);

            // 紧凑卡没地方放进度条（会被操作带压住），百分比已经在 detail 里
            UpdateActions(g, cu, cu.Y + hU - 34.f, 26.f, ac);

            if (ph == UP_AVAIL && !busy) {
                float mw = UpdateMainW(cu);
                RectF go(cu.X + cu.Width - 16.f - mw, cu.Y + hU - 34.f, mw, 28.f);
                DrawBtn(g, go, L"立即更新", true);
                HitAdd(go, 62);
            } else if (ph == UP_ERROR && !busy) {
                float mw = UpdateMainW(cu);
                RectF rt(cu.X + cu.Width - 16.f - mw, cu.Y + hU - 34.f, mw, 28.f);
                DrawBtn(g, rt, L"重试", true);
                HitAdd(rt, 61);
            }
        } else {
            Txt(g, L"软件更新", RectF(cu.X + 18.f, cu.Y + 12.f, 200.f, 22.f), g_fSection, g_theme->textPri);
            std::wstring usub = std::wstring(L"当前版本 v" TS_UI_VER_W L" · 镜像 ") +
                                MirrorName(g_set.mirror);
            Txt(g, usub.c_str(), RectF(cu.X + 18.f, cu.Y + 34.f, cu.Width - 150.f, 18.f),
                g_fSub, g_theme->textMuted);

            RectF bu(cu.X + cu.Width - 18.f - 96.f, cu.Y + 10.f, 96.f, 30.f);
            if (busy) {
                DrawBtn(g, bu, ph == UP_DOWNLOADING ? L"下载中…" : L"检查中…", false);
            } else {
                DrawBtn(g, bu, L"检查更新", false);
                HitAdd(bu, 60);
            }

            Txt(g, mainText.c_str(), RectF(cu.X + 18.f, cu.Y + 56.f, cu.Width - 36.f, 24.f),
                g_fRow, mainColor);
            if (ph == UP_DOWNLOADING) {
                RectF tr(cu.X + 18.f, cu.Y + 84.f, cu.Width - 36.f, 8.f);
                FillRound(g, tr, 4.f, g_theme->track);
                int pct = (int)InterlockedCompareExchange(&g_upd.pct, 0, 0);
                if (pct > 0) {
                    float fw = tr.Width * (float)pct / 1000.f;
                    if (fw > 2.f) FillRound(g, RectF(tr.X, tr.Y, fw, tr.Height), 4.f, g_theme->accent);
                }
            }
            Txt(g, detail.c_str(), RectF(cu.X + 18.f, cu.Y + 92.f, cu.Width - 36.f, 18.f),
                g_fSub, g_theme->textMuted);

            UpdateActions(g, cu, cu.Y + 112.f, 30.f, ac);

            if (ph == UP_AVAIL && !busy) {
                float mw = UpdateMainW(cu);
                RectF go(cu.X + cu.Width - 18.f - mw, cu.Y + 112.f, mw, 30.f);
                DrawBtn(g, go, L"立即更新", true);
                HitAdd(go, 62);
            } else if (ph == UP_ERROR && !busy) {
                float mw = UpdateMainW(cu);
                RectF rt(cu.X + cu.Width - 18.f - mw, cu.Y + 112.f, mw, 30.f);
                DrawBtn(g, rt, L"重试", true);
                HitAdd(rt, 61);
            }
        }
        yL += hU + gap;
    }

    // 0.5) 网络代理
    {
        RectF cp(pad, yL, leftW, hP);
        SettingsCard(g, cp);

        if (compact) {
            Txt(g, L"网络代理", RectF(cp.X + 16.f, cp.Y + 9.f, 96.f, 22.f), g_fSection, g_theme->textPri);
            Txt(g, L"留空用系统代理", RectF(cp.X + 112.f, cp.Y + 11.f, cp.Width - 128.f, 18.f),
                g_fAxis, g_theme->textMuted);
            RectF pe(cp.X + 16.f, cp.Y + 36.f, cp.Width - 32.f - 82.f, 28.f);
            FillRound(g, pe, 8.f, g_theme->bg);
            StrokeRound(g, pe, 8.f, g_proxyFocus ? g_theme->accent : g_theme->cardBorder,
                        g_proxyFocus ? 1.6f : 1.f);
            if (g_proxyEdit.empty() && !g_proxyFocus) {
                Txt(g, L"如 127.0.0.1:7897", RectF(pe.X + 10.f, pe.Y, pe.Width - 16.f, pe.Height),
                    g_fRow, g_theme->textMuted);
            } else {
                std::wstring shown = g_proxyEdit + (g_proxyFocus ? L"|" : L"");
                Txt(g, shown.c_str(), RectF(pe.X + 10.f, pe.Y, pe.Width - 16.f, pe.Height),
                    g_fRow, g_theme->textPri);
            }
            HitAdd(pe, 64);

            RectF ps(cp.X + cp.Width - 16.f - 74.f, cp.Y + 36.f, 74.f, 28.f);
            DrawBtn(g, ps, L"保存", true);
            HitAdd(ps, 65);
        } else {
            Txt(g, L"网络代理", RectF(cp.X + 18.f, cp.Y + 12.f, 200.f, 22.f), g_fSection, g_theme->textPri);
            Txt(g, L"留空自动使用系统代理；仅支持 HTTP 代理",
                RectF(cp.X + 18.f, cp.Y + 36.f, cp.Width - 36.f, 18.f), g_fSub, g_theme->textMuted);

            RectF pe(cp.X + 18.f, cp.Y + 52.f, cp.Width - 36.f - 84.f, 30.f);
            FillRound(g, pe, 8.f, g_theme->bg);
            StrokeRound(g, pe, 8.f, g_proxyFocus ? g_theme->accent : g_theme->cardBorder,
                        g_proxyFocus ? 1.6f : 1.f);
            if (g_proxyEdit.empty() && !g_proxyFocus) {
                Txt(g, L"如 127.0.0.1:7897（留空自动）",
                    RectF(pe.X + 10.f, pe.Y, pe.Width - 16.f, pe.Height), g_fRow, g_theme->textMuted);
            } else {
                std::wstring shown = g_proxyEdit + (g_proxyFocus ? L"|" : L"");
                Txt(g, shown.c_str(), RectF(pe.X + 10.f, pe.Y, pe.Width - 16.f, pe.Height),
                    g_fRow, g_theme->textPri);
            }
            HitAdd(pe, 64);

            RectF ps(cp.X + cp.Width - 18.f - 74.f, cp.Y + 52.f, 74.f, 30.f);
            DrawBtn(g, ps, L"保存", true);
            HitAdd(ps, 65);
        }
        yL += hP + gap;
    }

    // 1) 数据保留期
    {
        RectF c2(pad, yL, leftW, hC);
        SettingsCard(g, c2);
        {
            wchar_t sub2[96];
            swprintf_s(sub2, L"当前保留 %d 天", g_set.retention);
            if (compact) {
                Txt(g, L"数据保留期", RectF(c2.X + 16.f, c2.Y + 9.f, 96.f, 22.f), g_fSection, g_theme->textPri);
                Txt(g, sub2, RectF(c2.X + 112.f, c2.Y + 11.f, c2.Width - 128.f, 18.f),
                    g_fAxis, g_theme->textMuted);
            } else {
                Txt(g, L"数据保留期", RectF(c2.X + 18.f, c2.Y + 12.f, 200.f, 22.f), g_fSection, g_theme->textPri);
                Txt(g, sub2, RectF(c2.X + 18.f, c2.Y + 38.f, c2.Width - 360.f, 18.f),
                    g_fSub, g_theme->textMuted);
            }
        }

        static const int kDays[4] = {90, 180, 365, 730};
        const float bh = compact ? 28.f : 30.f;
        const float by = compact ? (c2.Y + 38.f) : (c2.Y + (hC - 30.f) * 0.5f);
        const float inset = compact ? 16.f : 18.f;
        if (g_retEditFocus) {
            const float bw = compact ? 54.f : 56.f, eg = 8.f;
            float rx = c2.X + c2.Width - inset;
            RectF cb(rx - bw, by, bw, bh);  rx -= bw + eg;
            RectF sb(rx - bw, by, bw, bh);  rx -= bw + eg;
            RectF eb(rx - 110.f, by, 110.f, bh);
            FillRound(g, eb, 8.f, g_theme->bg);
            StrokeRound(g, eb, 8.f, g_theme->accent, 1.6f);
            if (g_retEdit.empty()) {
                wchar_t ph[48];
                swprintf_s(ph, L"当前 %d 天", g_set.retention);
                Txt(g, ph, RectF(eb.X + 10.f, eb.Y, eb.Width - 16.f, eb.Height),
                    g_fRow, g_theme->textMuted);
            } else {
                std::wstring shown = g_retEdit + L"|";
                Txt(g, shown.c_str(), RectF(eb.X + 10.f, eb.Y, eb.Width - 16.f, eb.Height),
                    g_fRow, g_theme->textPri);
            }
            DrawBtn(g, sb, L"保存", true);
            DrawBtn(g, cb, L"取消", false);
            HitAdd(eb, 25); HitAdd(sb, 25); HitAdd(cb, 26);
        } else {
            const float bw = compact ? 56.f : 60.f, bgap = 6.f;
            const int n = 5;
            float bx = c2.X + c2.Width - inset - (bw * n + bgap * (n - 1));
            for (int i = 0; i < 4; ++i) {
                RectF b(bx + i * (bw + bgap), by, bw, bh);
                wchar_t lab[16];
                swprintf_s(lab, L"%d 天", kDays[i]);
                DrawBtn(g, b, lab, g_set.retention == kDays[i]);
                HitAdd(b, 20 + i);
            }
            bool custom = true;
            for (int i = 0; i < 4; ++i) if (g_set.retention == kDays[i]) custom = false;
            RectF bc(bx + 4.f * (bw + bgap), by, bw, bh);
            DrawBtn(g, bc, L"自定义", custom);
            HitAdd(bc, 24);
        }
        yL += hC + gap;
    }

    // 2) 新应用处理
    {
        RectF c3b(pad, yL, leftW, hA);
        SettingsCard(g, c3b);
        if (compact) {
            Txt(g, L"新应用处理", RectF(c3b.X + 16.f, c3b.Y + 17.f, 120.f, 22.f),
                g_fSection, g_theme->textPri);
        } else {
            const wchar_t* naSub = L"名单外应用弹窗提醒";
            if (g_set.newapp == L"auto") naSub = L"所有应用自动统计";
            else if (g_set.newapp == L"off") naSub = L"只统计名单内应用";
            CardHead(g, c3b, L"新应用处理", naSub);
        }
        {
            static const wchar_t* kLab[3] = {L"自动", L"提醒", L"禁用"};
            static const wchar_t* kVal[3] = {L"auto", L"notify", L"off"};
            const float bw2 = 54.f, bg2 = 6.f;
            const float inset = compact ? 16.f : 18.f;
            float bx2 = c3b.X + c3b.Width - inset - (bw2 * 3.f + bg2 * 2.f);
            for (int i = 0; i < 3; ++i) {
                RectF b(bx2 + i * (bw2 + bg2), c3b.Y + (hA - 30.f) * 0.5f, bw2, 30.f);
                DrawBtn(g, b, kLab[i], g_set.newapp == kVal[i]);
                HitAdd(b, 50 + i);
            }
        }
        yL += hA + gap;
    }

    // 3) 统计开关（右列）
    {
        RectF c1(twoCol ? colR : pad, yR, twoCol ? rightW : w, hA);
        SettingsCard(g, c1);
        if (compact) {
            Txt(g, L"统计开关", RectF(c1.X + 16.f, c1.Y + 17.f, 140.f, 22.f),
                g_fSection, g_theme->textPri);
        } else {
            CardHead(g, c1, L"统计开关",
                     g_set.paused ? L"已暂停：不记录新按键" : L"正在统计：只记字符数");
        }
        RectF bp(c1.X + c1.Width - (compact ? 16.f : 18.f) - 100.f,
                 c1.Y + (hA - 32.f) * 0.5f, 100.f, 32.f);
        DrawBtn(g, bp, g_set.paused ? L"恢复统计" : L"暂停统计", g_set.paused);
        HitAdd(bp, 10);
        yR += hA + gap;
    }

    // 4) 开机自启（右列）
    {
        RectF c3a(twoCol ? colR : pad, yR, twoCol ? rightW : w, hA);
        SettingsCard(g, c3a);
        if (compact) {
            Txt(g, L"开机自启", RectF(c3a.X + 16.f, c3a.Y + 17.f, 140.f, 22.f),
                g_fSection, g_theme->textPri);
        } else {
            CardHead(g, c3a, L"开机自启",
                     g_set.autostart ? L"登录后自动运行" : L"需要手动启动");
        }
        RectF ba(c3a.X + c3a.Width - (compact ? 16.f : 18.f) - 104.f,
                 c3a.Y + (hA - 30.f) * 0.5f, 104.f, 30.f);
        DrawBtn(g, ba, g_set.autostart ? L"关闭自启" : L"开启自启", g_set.autostart);
        HitAdd(ba, 30);
        yR += hA + gap;
    }

    // 5) 名单（右列，占满剩余高度）
    {
        RectF c4(twoCol ? colR : pad, yR, twoCol ? rightW : w, listH);
        SettingsCard(g, c4);

        const bool tight = (c4.Height < 190.f);
        float listTop, listBottom, rowStep;
        if (compact) {
            Txt(g, L"统计的应用", RectF(c4.X + 16.f, c4.Y + 9.f, 200.f, 22.f),
                g_fSection, g_theme->textPri);
            if (!tight) {
                const wchar_t* wlSub = L"移除后立即停止计数";
                if (g_set.newapp == L"auto") wlSub = L"自动模式：名单仅作参考";
                else if (g_set.newapp == L"off") wlSub = L"新应用不会提醒";
                Txt(g, wlSub, RectF(c4.X + 16.f, c4.Y + 30.f, c4.Width - 32.f, 16.f),
                    g_fAxis, g_theme->textMuted);
            }
            listTop = c4.Y + (tight ? 38.f : 50.f);
            listBottom = c4.Y + c4.Height - 46.f;
            rowStep = 28.f;
        } else {
            const wchar_t* wlSub = L"移除后立即停止计数";
            if (g_set.newapp == L"auto") wlSub = L"自动模式：名单仅作参考";
            else if (g_set.newapp == L"off") wlSub = L"新应用不会提醒";
            CardHead(g, c4, L"统计的应用", wlSub);
            listTop = c4.Y + 62.f;
            listBottom = c4.Y + c4.Height - 52.f;
            rowStep = 30.f;
        }

        const bool wideList = c4.Width >= 560.f;
        float colW = wideList ? (c4.Width - 36.f - 16.f) * 0.5f : (c4.Width - 36.f);
        int rows = (int)((listBottom - listTop) / rowStep);
        if (rows < 1) rows = 1;
        int cap = rows * (wideList ? 2 : 1);
        for (size_t i = 0; i < g_set.wl.size() && (int)i < cap; ++i) {
            int col = wideList ? (int)i / rows : 0;
            int row = wideList ? (int)i % rows : (int)i;
            float x = c4.X + 18.f + col * (colW + 16.f);
            float yy = listTop + row * rowStep;
            Txt(g, g_set.wl[i].c_str(), RectF(x, yy, colW - 64.f, 26.f), g_fRow, g_theme->textPri);
            RectF rb(x + colW - 56.f, yy + 2.f, 52.f, 24.f);
            DrawBtn(g, rb, L"移除", false, true);
            HitAdd(rb, 100 + (int)i);
        }
        if (g_set.wl.empty()) {
            EmptyState(g, RectF(c4.X + 18.f, listTop, c4.Width - 36.f, listBottom - listTop),
                       L"名单为空：所有应用都不统计",
                       tight ? L"" : L"在下方输入进程名，例如 idea64.exe");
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

    g.ResetClip();

    // 内容超出可视区时的滚动条：6px，避免"显示不全"却看不出能滚
    if (g_setMaxScroll > 0.f) {
        float trackX = pad + w + 8.f;
        float trackH = avail;
        FillRound(g, RectF(trackX, top, 6.f, trackH), 3.f, g_theme->track);
        float thumbH = trackH * avail / contentH;
        if (thumbH < 40.f) thumbH = 40.f;
        if (thumbH > trackH) thumbH = trackH;
        float thumbY = top + (trackH - thumbH) * (g_setScroll / g_setMaxScroll);
        FillRound(g, RectF(trackX, thumbY, 6.f, thumbH), 3.f, g_theme->textMuted);
    }
}

// ---------- 网络设置（二级页） ----------
// 代理与镜像源只影响「检查更新 / 下载安装包」，和统计无关。
// 入口放在设置页的更新卡片里，跟更新操作挨着，不再单独占一张卡。
static void PaintNetwork(Graphics& g, float pad, float top, float w, float vh) {
    const float statusH = 34.f;
    const float avail = vh - statusH - 14.f - top;

    // 舒适档整页 392 高；放不下就换紧凑档（316 高），200% + 1080p 也能一屏。
    const bool compact = avail < 400.f;
    const float hP = compact ? 88.f : 108.f;
    const float gap = compact ? 8.f : 12.f;

    // 宽够两列（7 项排 4 行），窄屏单列；单列时靠滚动。
    const bool twoCol = w >= 440.f;
    const int cols = twoCol ? 2 : 1;
    const int rows = (TsMirrorCount() + cols - 1) / cols;
    const float rowH = compact ? 34.f : 44.f;
    const float cellGap = 8.f;
    const float headH = compact ? 52.f : 58.f;
    const float hM = headH + rows * rowH + (rows - 1) * cellGap + (compact ? 10.f : 14.f);

    const float contentH = hP + gap + hM;
    g_netMaxScroll = contentH > avail ? contentH - avail : 0.f;
    if (g_netScroll > g_netMaxScroll) g_netScroll = g_netMaxScroll;
    if (g_netScroll < 0.f) g_netScroll = 0.f;

    // 和设置页一样：裁剪矩形必须用 P() 换成物理像素，否则高 DPI 下只画左上角
    float clipH = avail > 8.f ? avail + 4.f : 8.f;
    g.SetClip(P(RectF(0.f, top - 2.f, w + pad * 2.f, clipH)));

    const float inset = compact ? 16.f : 18.f;
    float y = top - g_netScroll;

    // 1) HTTP 代理
    {
        RectF cp(pad, y, w, hP);
        SettingsCard(g, cp);
        Txt(g, L"HTTP 代理", RectF(cp.X + inset, cp.Y + (compact ? 8.f : 10.f), 200.f, 22.f),
            g_fSection, g_theme->textPri);
        if (!compact)
            Txt(g, L"留空则自动使用系统代理；仅支持 HTTP 代理",
                RectF(cp.X + inset, cp.Y + 33.f, cp.Width - inset * 2.f, 18.f),
                g_fSub, g_theme->textMuted);

        const float rowY = cp.Y + (compact ? 38.f : 56.f);
        const float bh = compact ? 28.f : 32.f;
        RectF pe(cp.X + inset, rowY, cp.Width - inset * 2.f - 84.f, bh);
        FillRound(g, pe, 8.f, g_theme->bg);
        StrokeRound(g, pe, 8.f, g_proxyFocus ? g_theme->accent : g_theme->cardBorder,
                    g_proxyFocus ? 1.6f : 1.f);
        if (g_proxyEdit.empty() && !g_proxyFocus) {
            Txt(g, L"如 127.0.0.1:7897（留空自动）",
                RectF(pe.X + 10.f, pe.Y, pe.Width - 16.f, pe.Height), g_fRow, g_theme->textMuted);
        } else {
            std::wstring shown = g_proxyEdit + (g_proxyFocus ? L"|" : L"");
            Txt(g, shown.c_str(), RectF(pe.X + 10.f, pe.Y, pe.Width - 16.f, pe.Height),
                g_fRow, g_theme->textPri);
        }
        HitAdd(pe, 64);

        RectF ps(cp.X + cp.Width - inset - 74.f, rowY, 74.f, bh);
        DrawBtn(g, ps, L"保存", true);
        HitAdd(ps, 65);
        y += hP + gap;
    }

    // 2) 更新镜像源（单选）
    {
        RectF cm(pad, y, w, hM);
        SettingsCard(g, cm);
        Txt(g, L"更新镜像源", RectF(cm.X + inset, cm.Y + (compact ? 8.f : 10.f), 200.f, 22.f),
            g_fSection, g_theme->textPri);
        Txt(g, compact ? L"只在下载更新时生效"
                       : L"优先使用所选源；不可用时自动回退其他通道",
            RectF(cm.X + inset, cm.Y + (compact ? 30.f : 33.f), cm.Width - inset * 2.f,
                  compact ? 16.f : 18.f),
            g_fSub, g_theme->textMuted);

        const float gx = 8.f;
        const float cw = twoCol ? (cm.Width - inset * 2.f - gx) * 0.5f
                                : (cm.Width - inset * 2.f);
        const float gy = cm.Y + headH;
        for (int i = 0; i < TsMirrorCount(); ++i) {
            const TsMirrorDef& m = TsMirrorAt(i);
            const int col = twoCol ? (i % 2) : 0;
            const int row = twoCol ? (i / 2) : i;
            // 奇数项时最后一项横跨两列，避免右下角留一个空格子
            const bool span = twoCol && (i == TsMirrorCount() - 1) && (TsMirrorCount() % 2 == 1);
            const float cellW = span ? (cw * 2.f + gx) : cw;
            RectF r(cm.X + inset + col * (cw + gx), gy + row * (rowH + cellGap), cellW, rowH);
            const bool sel = (g_set.mirror == m.id);
            FillRound(g, r, 8.f, sel ? g_theme->accentSoft : g_theme->bg);
            StrokeRound(g, r, 8.f, sel ? g_theme->accent : g_theme->cardBorder,
                        sel ? 1.4f : 1.f);

            const float cy = r.Y + rowH * 0.5f;
            const float cx = r.X + (compact ? 14.f : 16.f);
            FillRound(g, RectF(cx - 5.5f, cy - 5.5f, 11.f, 11.f), 5.5f,
                      sel ? g_theme->accent : g_theme->cardBorder);
            if (sel)
                FillRound(g, RectF(cx - 2.f, cy - 2.f, 4.f, 4.f), 2.f, Color(255, 255, 255, 255));

            const float tx = cx + 14.f;
            const float tw = r.Width - (tx - r.X) - 10.f;
            if (compact) {
                Txt(g, m.name, RectF(tx, r.Y + 6.f, tw, 22.f), g_fRow,
                    sel ? g_theme->accent : g_theme->textPri);
            } else {
                Txt(g, m.name, RectF(tx, r.Y + 5.f, tw, 20.f), g_fRow,
                    sel ? g_theme->accent : g_theme->textPri);
                Txt(g, m.host, RectF(tx, r.Y + 24.f, tw, 16.f), g_fAxis, g_theme->textMuted);
            }
            // 滚动后滚出可视区的行不再响应点击（否则会点到标题栏背后的按钮）
            if (r.Y >= top && r.Y + r.Height <= top + avail) HitAdd(r, 80 + i);
        }
    }

    g.ResetClip();

    if (g_netMaxScroll > 0.f) {
        float trackX = pad + w + 8.f;
        float trackH = avail;
        FillRound(g, RectF(trackX, top, 6.f, trackH), 3.f, g_theme->track);
        float thumbH = trackH * avail / contentH;
        if (thumbH < 40.f) thumbH = 40.f;
        if (thumbH > trackH) thumbH = trackH;
        float thumbY = top + (trackH - thumbH) * (g_netScroll / g_netMaxScroll);
        FillRound(g, RectF(trackX, thumbY, 6.f, thumbH), 3.f, g_theme->textMuted);
    }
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
    const Summary& s = SumFor(g_rangeIdx);
    wchar_t head[48];
    swprintf_s(head, L"按应用 · %s", kRangeName[g_rangeIdx]);
    Txt(g, head, RectF(x, y, 220.f, 22.f), g_fSection, g_theme->textPri);
    // 可点提示：只在有数据、标题右侧放得下时出现
    if (g_data.serverUp && !s.apps.empty())
        Txt(g, L"点击行查看趋势", RectF(x + 200.f, y + 2.f, w - 200.f, 20.f),
            g_fAxis, g_theme->textMuted, AL_RIGHT);

    float ry = y + 30.f;
    float bottom = y + h;

    if (!g_data.serverUp) {
        EmptyState(g, RectF(x, ry, w, bottom - ry),
                   L"统计服务未运行", L"启动 TypeStatLoader 后会自动连接");
        return;
    }
    if (s.apps.empty()) {
        EmptyState(g, RectF(x, ry, w, bottom - ry),
                   g_rangeIdx == 0 ? L"今天还没有打字记录" : L"这个范围还没有打字记录",
                   L"打字后，应用排行会出现在这里");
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

        // 整行可点：进入该应用的每日趋势（详情页）
        RectF row(x, yy, w, rowH);
        HitAdd(row, 500 + (int)i);

        Txt(g, a.app.c_str(), RectF(x, yy, nameW, rowH), g_fRow, g_theme->textPri);

        float bx = x + nameW + 10.f;
        float bw = w - nameW - valW - 34.f;

        FillRound(g, RectF(bx, yy + rowH * 0.5f - 4.f, bw, 8.f), 4.f, g_theme->track);
        float pct = (float)((double)a.chars / (double)maxV);
        if (pct > 0.01f) {
            float fw = bw * pct;
            if (fw < 8.f) fw = 8.f;
            FillRound(g, RectF(bx, yy + rowH * 0.5f - 4.f, fw, 8.f), 4.f, g_theme->accent);
        }

        Txt(g, Num(a.chars).c_str(), RectF(x + w - valW - 22.f, yy, valW, rowH),
            g_fRowNum, g_theme->textSec, AL_RIGHT);
        Txt(g, L"›", RectF(x + w - 24.f, yy, 20.f, rowH), g_fRowNum,
            g_theme->textMuted, AL_CENTER);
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

static void DrawTrend(Graphics& g, float x, float y, float w, float h,
                      const Summary& s, const wchar_t* title) {
    Txt(g, title, RectF(x, y, 260.f, 22.f), g_fSection, g_theme->textPri);

    const float labelH = 20.f;
    float top = y + 28.f;
    float plotH = h - 28.f - labelH;
    if (plotH < 40.f) plotH = 40.f;

    // 空态：清掉悬停登记，避免命中已消失的图
    if (!g_data.serverUp || !s.ok || s.days.empty()) {
        g_plotSum = nullptr;
        g_hoverDay = -1;
        EmptyState(g, RectF(x, top, w, plotH),
                   g_data.serverUp ? L"暂无历史数据" : L"统计服务未运行",
                   g_data.serverUp ? L"等数据积累后，这里会画出每日趋势" : nullptr);
        return;
    }

    long long maxV = 0;
    for (const auto& d : s.days) if (d.chars > maxV) maxV = d.chars;
    if (maxV <= 0) {
        g_plotSum = nullptr;
        g_hoverDay = -1;
        EmptyState(g, RectF(x, top, w, plotH),
                   L"这个范围还没有打字记录", L"切换到更大的时间范围看看");
        return;
    }

    // 登记绘图区与数据源（都指向 static 存储，WM_MOUSEMOVE 反算悬停天用）
    g_plotSum = &s;
    g_plotRect = RectF(x, top, w, plotH);
    if (g_hoverDay >= (int)s.days.size()) g_hoverDay = -1;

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

    const size_t n = s.days.size();

    auto DayLabel = [](const std::wstring& day) -> std::wstring {
        // 2026-12-02 -> 12-02
        return (day.size() >= 10) ? day.substr(5) : day;
    };

    PointF hoverPt;      // 悬停锚点（柱顶中心 / 折线数据点），tooltip 画在它上方
    bool   hasHover = false;

    if (n <= 16) {
        // ---- 柱状：点少时最直观；宽度随点数收缩，日期标签按最小间距抽稀 ----
        float slot = w / (float)n;
        float bw = slot * 0.55f;
        if (bw > 34.f) bw = 34.f;
        if (bw < 3.f) bw = 3.f;
        int labStep = 1;
        if (slot < 36.f) labStep = (int)ceil(36.f / slot);
        for (size_t i = 0; i < n; ++i) {
            const DayRow& d = s.days[i];
            float cx = x + slot * (float)i + slot * 0.5f;
            float bh = (float)((double)d.chars / (double)niceMax) * plotH;
            if (d.chars > 0 && bh < 3.f) bh = 3.f;

            if (bh > 0.5f)
                FillRound(g, RectF(cx - bw * 0.5f, top + plotH - bh, bw, bh), 2.f,
                          g_theme->accent);

            // 悬停高亮：柱顶加一圈主文字色描边，同时强制显示数值
            if ((int)i == g_hoverDay && bh > 0.5f) {
                StrokeRound(g, RectF(cx - bw * 0.5f - 1.5f, top + plotH - bh - 1.5f,
                                     bw + 3.f, bh + 1.5f), 3.f, g_theme->textPri, 1.6f);
                Txt(g, Compact(d.chars).c_str(),
                    RectF(cx - slot * 0.5f, top + plotH - bh - 16.f, slot, 14.f),
                    g_fAxis, g_theme->textPri, AL_CENTER);
                hoverPt = PointF(cx, top + plotH - bh);
                hasHover = true;
            }

            // 值标签只在柱宽放得下时出现（7 天视图必有，15 天视图按空间取舍）
            if (slot >= 30.f && d.chars > 0)
                Txt(g, Compact(d.chars).c_str(),
                    RectF(cx - slot * 0.5f, top + plotH - bh - 16.f, slot, 14.f),
                    g_fAxis, g_theme->textSec, AL_CENTER);

            if ((int)i % labStep == 0 || i + 1 == n)
                Txt(g, DayLabel(d.day).c_str(),
                    RectF(cx - slot * 0.5f, top + plotH + 3.f, slot, labelH),
                    g_fAxis, g_theme->textMuted, AL_CENTER);
        }
    } else {
        // ---- 折线：点一多柱子就挤成细条，改画连线；最后一点描圆点标数值 ----
        // 坐标系必须分清楚：Txt / FillRound / StrokeRound 内部会把逻辑坐标
        // 乘 g_scale 换成物理像素，而 g.DrawLines / FillEllipse 是 GDI+ 原生
        // 调用、不做任何换算。所以 pts 一律存**逻辑**坐标，只在直接交给 GDI+
        // 的那一刻乘 S()。否则高 DPI 下折线只会画到图表的 1/scale 处——
        // 200% 缩放时正好只占左半边，X 轴标签却是满宽，看起来就是"位置错了"。
        std::vector<PointF> pts;
        pts.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            float px = (n == 1) ? x + w * 0.5f : x + w * (float)i / (float)(n - 1);
            float py = top + plotH - (float)((double)s.days[i].chars / (double)niceMax) * plotH;
            if (py < top) py = top;
            pts.push_back(PointF(px, py));
        }

        std::vector<PointF> phys;
        phys.reserve(pts.size());
        for (const PointF& p : pts) phys.push_back(PointF(S(p.X), S(p.Y)));

        Pen line(g_theme->accent, S(1.8f));
        line.SetStartCap(LineCapRound);
        line.SetEndCap(LineCapRound);
        g.DrawLines(&line, phys.data(), (INT)phys.size());

        {
            const PointF& lp = pts.back();
            SolidBrush b(g_theme->accent);
            float rr = S(2.5f);
            g.FillEllipse(&b, S(lp.X) - rr, S(lp.Y) - rr, rr * 2.f, rr * 2.f);
            // 数值标签钳位在绘图区内，末点贴右缘时不再被裁掉
            float lw = 88.f;
            float lx = lp.X - lw * 0.5f;
            if (lx < x) lx = x;
            if (lx + lw > x + w) lx = x + w - lw;
            Txt(g, Compact(s.days.back().chars).c_str(),
                RectF(lx, lp.Y - 20.f, lw, 15.f),
                g_fAxis, g_theme->textSec, AL_CENTER);
        }

        // 悬停高亮：数据点画成空心圆（accent 外圈 + 底色内芯），在整条折线里跳出来
        if (g_hoverDay >= 0 && g_hoverDay < (int)n) {
            const PointF& hp = pts[g_hoverDay];
            float ro = S(5.5f), ri = S(3.2f);
            SolidBrush ring(g_theme->accent);
            g.FillEllipse(&ring, S(hp.X) - ro, S(hp.Y) - ro, ro * 2.f, ro * 2.f);
            SolidBrush inner(g_theme->card);
            g.FillEllipse(&inner, S(hp.X) - ri, S(hp.Y) - ri, ri * 2.f, ri * 2.f);
            hoverPt = hp;          // 逻辑坐标：tooltip 走 FillRound/Txt，内部会缩放
            hasHover = true;
        }

        // 日期标签按**可用宽度**抽稀：每个标签约需 56 逻辑像素。
        // 原来固定抽成 6 个，窄栏（右栏只有 240 多逻辑像素）下会挤成一团，
        // 「11-12」和「11-17」直接叠成「11-12-17」。
        int labMax = (int)(w / 56.f);
        if (labMax < 2) labMax = 2;
        if (labMax > (int)n) labMax = (int)n;
        int labStep = (int)ceil((float)(n - 1) / (float)(labMax - 1));
        if (labStep < 1) labStep = 1;
        float half = 32.f;
        for (size_t i = 0; i < n; i += (size_t)labStep) {
            float px = x + w * (float)i / (float)(n - 1);
            float lx = px - half;
            if (lx < x) lx = x;
            if (lx + half * 2.f > x + w) lx = x + w - half * 2.f;
            Txt(g, DayLabel(s.days[i].day).c_str(),
                RectF(lx, top + plotH + 3.f, half * 2.f, labelH),
                g_fAxis, g_theme->textMuted, AL_CENTER);
        }
    }

    // 悬停 Tooltip：「12月2日 · 272 字」，卡片底 + 描边，钳位在绘图区内
    if (hasHover && g_hoverDay >= 0 && g_hoverDay < (int)n) {
        const std::wstring& day = s.days[g_hoverDay].day;
        wchar_t tip[48] = L"";
        if (day.size() >= 10) {
            swprintf_s(tip, L"%d月%d日 · %lld 字",
                       _wtoi(day.substr(5, 2).c_str()), _wtoi(day.substr(8, 2).c_str()),
                       s.days[g_hoverDay].chars);
        } else {
            swprintf_s(tip, L"%lld 字", s.days[g_hoverDay].chars);
        }
        const float tw = 128.f, thh = 24.f;
        float tx = hoverPt.X - tw * 0.5f;
        if (tx < x) tx = x;
        if (tx + tw > x + w) tx = x + w - tw;
        // hoverPt 是逻辑坐标（折线分支也改成存逻辑了），这里不能再乘 S()，
        // 否则高 DPI 下 tooltip 会整体上移 30×(scale-1) 像素，跑到图表外面。
        float ty = hoverPt.Y - 30.f;
        if (ty < top) ty = hoverPt.Y + 12.f;
        FillRound(g, RectF(tx, ty, tw, thh), 6.f, g_theme->card);
        StrokeRound(g, RectF(tx, ty, tw, thh), 6.f, g_theme->cardBorder, 1.f);
        Txt(g, tip, RectF(tx, ty, tw, thh), g_fAxis, g_theme->textPri, AL_CENTER);
    }
}

// ---------- 应用详情页 ----------
// 头部（返回按钮 / 应用名 / 副标题）由 Paint 统一画；这里只画 Tab、卡片与趋势。
static void PaintDetail(Graphics& g, float pad, float w, float vh) {
    const float statusH = 34.f;
    float y = 74.f;

    // 详情范围 Tab（7 天 / 30 天 / 全部）
    static const wchar_t* nm[3] = {L"7 天", L"30 天", L"全部"};
    const float tw = 62.f, th = 28.f, tg = 8.f;
    for (int i = 0; i < 3; ++i) {
        RectF tb(pad + i * (tw + tg), y, tw, th);
        DrawBtn(g, tb, nm[i], g_detail.rangeIdx == i);
        HitAdd(tb, 600 + i);
    }
    y += th + 12.f;

    if (!g_detail.ok) {
        Txt(g, !g_data.serverUp ? L"统计服务未运行"
             : (g_detail.err.empty() ? L"加载中…" : g_detail.err.c_str()),
            RectF(pad, y + 20.f, w, 24.f), g_fRow, g_theme->textMuted);
        return;
    }

    const Summary& s = g_detail.sum;
    const float cardH = 92.f, gap = 16.f;
    const float cw = (w - gap * 2.f) / 3.f;

    // 卡 1：范围内合计
    static const wchar_t* rname[3] = {L"近 7 天", L"近 30 天", L"累计"};
    wchar_t sub[96], lab1[56];
    swprintf_s(sub, L"上屏 %lld · 直通 %lld", s.commit, s.passthru);
    swprintf_s(lab1, L"%s · %s", g_detail.disp.c_str(), rname[g_detail.rangeIdx]);
    DrawCard(g, RectF(pad, y, cw, cardH), lab1, s.chars, sub, true);

    // 卡 2：日均（补齐后的连续天数）
    long long nd = (long long)s.days.size();
    long long avg = (nd > 0) ? (s.chars / nd) : 0;
    wchar_t sub2[64];
    swprintf_s(sub2, L"按 %lld 天平均", nd);
    DrawCard(g, RectF(pad + cw + gap, y, cw, cardH), L"日均打字", avg, sub2, false);

    // 卡 3：粘贴参考
    DrawCard(g, RectF(pad + (cw + gap) * 2.f, y, cw, cardH), L"粘贴参考",
             s.bulk, L"粘贴未计入主数字", false);

    // 全宽趋势
    float cy = y + cardH + 18.f;
    float ch = vh - statusH - 12.f - cy;
    if (ch > 60.f)
        DrawTrend(g, pad, cy, w, ch, s,
                  g_detail.rangeIdx == 2 ? L"每日打字量 · 全部历史" : L"每日打字量");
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

    // 诊断开关：TYPESTAT_UI_SCALE=1.5 强制按指定缩放渲染。
    // 用来在 100% DPI 的机器上复现"高 DPI 下折线只画一半"这类坐标换算问题
    // （真机 200% 缩放才暴露的 bug，靠改系统 DPI 复现代价太高）。
    {
        static float forced = -1.f;
        if (forced < 0.f) {
            forced = 0.f;
            char env[16] = "";
            if (GetEnvironmentVariableA("TYPESTAT_UI_SCALE", env, sizeof(env)) > 0) {
                float f = (float)atof(env);
                if (f >= 0.5f && f <= 4.f) forced = f;
            }
        }
        if (forced > 0.f) g_scale = forced;
    }

    const float vw = (float)W / g_scale;      // 逻辑窗口尺寸
    const float vh = (float)H / g_scale;

    // 诊断：尺寸/DPI 变化时记一行，远程排查"窗口到底多大"用
    {
        static int lastW = -1, lastH = -1;
        static UINT lastDpi = 0;
        if (W != lastW || H != lastH || g_dpi != lastDpi) {
            lastW = W; lastH = H; lastDpi = g_dpi;
            TsUpdateLog("paint: px=%dx%d logical=%.0fx%.0f dpi=%u",
                        W, H, (double)vw, (double)vh, g_dpi);
        }
    }
    const float w = vw - pad * 2.f;
    const float statusH = 34.f;

    g_hits.clear();

    // 标题区：详情页换成「返回 + 应用名」，其余视图显示主标题
    if (g_view == 3) {
        RectF bk(pad, 14.f, 108.f, 30.f);
        DrawBtn(g, bk, L"‹ 返回", false);
        HitAdd(bk, 68);
        float tw = w - 460.f;
        if (tw < 120.f) tw = 120.f;          // 窄窗口下别算出负宽度
        Txt(g, L"网络设置", RectF(pad + 122.f, 12.f, tw, 34.f), g_fTitle, g_theme->textPri);
        Txt(g, L"更新下载使用的代理与镜像源", RectF(pad, 46.f, w - 320.f, 20.f),
            g_fSub, g_theme->textMuted);
        RectF pg(pad + w - 100.f, 14.f, 100.f, 30.f);
        DrawBtn(g, pg, L"打开发布页", false);
        HitAdd(pg, 63);
    } else if (g_view == 2) {
        RectF bk(pad, 14.f, 108.f, 30.f);
        DrawBtn(g, bk, L"‹ 返回", false);
        HitAdd(bk, 3);

        static const wchar_t* dnm[3] = {L"近 7 天", L"近 30 天", L"全部"};
        wchar_t dt[96];
        swprintf_s(dt, L"%s · %s", g_detail.disp.c_str(),
                   dnm[g_detail.rangeIdx >= 0 && g_detail.rangeIdx < 3 ? g_detail.rangeIdx : 0]);
        Txt(g, dt, RectF(pad + 122.f, 12.f, w - 340.f, 34.f), g_fTitle, g_theme->textPri);
        Txt(g, L"只统计字符数量，不记录任何输入内容", RectF(pad, 46.f, w - 320.f, 20.f),
            g_fSub, g_theme->textMuted);
    } else {
        Txt(g, g_view == 1 ? L"设置" : L"打字统计", RectF(pad, 16.f, 240.f, 30.f), g_fTitle,
            g_theme->textPri);
        Txt(g, g_data.serverUp ? L"只统计字符数量，不记录任何输入内容" : g_data.err,
            RectF(pad, 46.f, w - 320.f, 20.f), g_fSub,
            g_data.serverUp ? g_theme->textMuted : g_theme->off);
    }

    // 右上角导航（详情页里「统计」保持高亮：它是统计页的下钻视图）
    {
        const float nw = 62.f, nh = 28.f, ng = 8.f;
        float nx = pad + w - (nw * 2.f + ng);
        RectF b1(nx, 16.f, nw, nh), b2(nx + nw + ng, 16.f, nw, nh);
        DrawBtn(g, b1, L"统计", g_view == 0 || g_view == 2);
        DrawBtn(g, b2, L"设置", g_view == 1 || g_view == 3);
        HitAdd(b1, 1);
        HitAdd(b2, 2);
    }

    wchar_t upd[64];
    swprintf_s(upd, L"更新于 %s · F5 刷新", g_data.updated);
    Txt(g, upd, RectF(pad + w - 300.f, 46.f, 300.f, 20.f), g_fSub,
        g_theme->textMuted, AL_RIGHT);

    if (g_view == 1) {
        PaintSettings(g, pad, 78.f, w, vh);
    } else if (g_view == 3) {
        PaintNetwork(g, pad, 78.f, w, vh);
    } else if (g_view == 2) {
        PaintDetail(g, pad, w, vh);
    } else {
    // 发现新版本：统计页顶部横幅；不打断当前视图，点"去更新"再进设置
    float shift = 0.f;
    if (UpdPhaseNow() == UP_AVAIL &&
        InterlockedCompareExchange(&g_updBannerHide, 0, 0) == 0) {
        std::wstring v;
        UpdLock(); v = g_upd.ver; UpdUnlock();
        RectF ban(pad, 72.f, w, 40.f);
        FillRound(g, ban, 10.f, g_theme->accentSoft);
        StrokeRound(g, ban, 10.f, g_theme->accent, 1.f);
        wchar_t bt[160];
        swprintf_s(bt, L"发现新版本 v%s，包含最新改进", v.c_str());
        Txt(g, bt, RectF(ban.X + 14.f, ban.Y, ban.Width - 150.f, ban.Height),
            g_fRow, g_theme->accent);
        RectF go(ban.X + ban.Width - 12.f - 76.f, ban.Y + 7.f, 76.f, 26.f);
        DrawBtn(g, go, L"去更新", true);
        HitAdd(go, 70);
        RectF cl(ban.X + ban.Width - 12.f - 76.f - 24.f, ban.Y + 7.f, 24.f, 26.f);
        Txt(g, L"×", cl, g_fRow, g_theme->textMuted, AL_CENTER);
        HitAdd(cl, 71);
        shift = 48.f;
    }

    // 范围 Tab：今日 / 7 天 / 30 天 / 全部（切换联动卡片、应用列表与趋势图）
    {
        const float tw = 62.f, th = 28.f, tg = 8.f;
        const float ty = 74.f + shift;
        for (int i = 0; i < 4; ++i) {
            RectF tb(pad + i * (tw + tg), ty, tw, th);
            DrawBtn(g, tb, kRangeName[i], g_rangeIdx == i);
            HitAdd(tb, 5 + i);
        }
    }

    // 三张卡片，按当前范围联动
    const float cardY = 112.f + shift, cardH = 104.f, gap = 16.f;
    const float cw = (w - gap * 2.f) / 3.f;
    wchar_t sub[96];

    if (g_rangeIdx == 0) {
        swprintf_s(sub, L"上屏 %lld · 直通 %lld", g_data.today.commit, g_data.today.passthru);
        DrawCard(g, RectF(pad, cardY, cw, cardH), L"今日打字", g_data.today.chars, sub, true);
        swprintf_s(sub, L"上屏 %lld · 直通 %lld", g_data.yest.commit, g_data.yest.passthru);
        DrawCard(g, RectF(pad + cw + gap, cardY, cw, cardH), L"昨日", g_data.yest.chars, sub, false);
        DrawCard(g, RectF(pad + (cw + gap) * 2.f, cardY, cw, cardH), L"累计", g_data.all.chars,
                 L"自开始统计以来", false);
    } else {
        const Summary& s = SumFor(g_rangeIdx);
        wchar_t lab1[24];
        swprintf_s(lab1, L"%s打字", kRangeName[g_rangeIdx]);
        swprintf_s(sub, L"上屏 %lld · 直通 %lld", s.commit, s.passthru);
        DrawCard(g, RectF(pad, cardY, cw, cardH), lab1, s.chars, sub, true);

        long long nd = (g_rangeIdx == 1) ? 7 : (g_rangeIdx == 2 ? 30 : (long long)s.days.size());
        long long avg = (nd > 0) ? (s.chars / nd) : 0;
        wchar_t sub2[64];
        swprintf_s(sub2, L"按 %lld 天平均", nd);
        DrawCard(g, RectF(pad + cw + gap, cardY, cw, cardH), L"日均打字", avg, sub2, false);

        if (g_rangeIdx == 3) {
            // 主卡已经是"累计"，第三张改放粘贴参考，避免同一数字占两张卡
            DrawCard(g, RectF(pad + (cw + gap) * 2.f, cardY, cw, cardH), L"粘贴参考",
                     g_data.all.bulk, L"粘贴未计入主数字", false);
        } else {
            DrawCard(g, RectF(pad + (cw + gap) * 2.f, cardY, cw, cardH), L"累计", g_data.all.chars,
                     L"自开始统计以来", false);
        }
    }

    // 双栏：左「按应用」，右「趋势」（都跟随当前范围）
    const float colY = cardY + cardH + 22.f;
    const float colH = vh - statusH - pad - colY;
    const float gapX = 24.f;
    float leftW = (w - gapX) * 0.58f;
    float rightW = w - gapX - leftW;

    // 中间一条竖向分隔线，视觉上把两栏分开
    FillRound(g, RectF(pad + leftW + gapX * 0.5f, colY + 2.f, 1.f, colH - 6.f), 0.f,
              g_theme->divider);

    DrawApps(g, pad, colY, leftW, colH);

    const Summary& trendSum = (g_rangeIdx <= 1) ? g_data.week
                            : (g_rangeIdx == 2 ? g_data.r30 : g_data.all);
    const wchar_t* trendTitle = (g_rangeIdx == 0) ? L"最近 7 天"
                              : (g_rangeIdx == 1 ? L"近 7 天"
                                                 : (g_rangeIdx == 2 ? L"近 30 天" : L"全部历史"));
    DrawTrend(g, pad + leftW + gapX, colY, rightW, colH, trendSum, trendTitle);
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
// DPI 辅助：全部动态取地址，Win10 1607 以下自动退回 96/系统 DPI。
static UINT WinDpi(HWND h) {
    typedef UINT (WINAPI *Fn)(HWND);
    static Fn fn = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        fn = (Fn)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    }
    UINT dpi = fn ? fn(h) : 96;
    return dpi ? dpi : 96;
}

static UINT SysDpi() {
    if (g_dpiTest >= 96) return g_dpiTest;
    typedef UINT (WINAPI *Fn)();
    static Fn fn = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        fn = (Fn)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForSystem");
    }
    if (fn) {
        UINT d = fn();
        if (d) return d;
    }
    HDC dc = GetDC(nullptr);
    int d = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(nullptr, dc);
    return d > 0 ? (UINT)d : 96;
}

// AdjustWindowRectEx 不感知 DPI；优先用 ForDpi 版本，否则退回旧 API。
static void AdjustWinRect(RECT* r, DWORD style, UINT dpi) {
    typedef BOOL (WINAPI *Fn)(LPRECT, DWORD, BOOL, DWORD, UINT);
    static Fn fn = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        fn = (Fn)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                       "AdjustWindowRectExForDpi");
    }
    if (fn) fn(r, style, FALSE, 0, dpi);
    else AdjustWindowRectEx(r, style, FALSE, 0);
}

// 客户区尺寸 -> 窗口外框尺寸（含边框/标题栏，按 DPI 计算）
static void ClientToOuter(int cw, int ch, UINT dpi, int& ww, int& wh) {
    RECT r = {0, 0, cw, ch};
    AdjustWinRect(&r, WS_OVERLAPPEDWINDOW, dpi);
    ww = r.right - r.left;
    wh = r.bottom - r.top;
}

static void ApplyDpi(HWND h);

static bool g_fitting = false;              // 防止 SetWindowPos 触发的 WM_DPICHANGED 递归
static int g_szMoveW = 0, g_szMoveH = 0;    // WM_ENTERSIZEMOVE 时的客户区尺寸

// 按"逻辑尺寸 × 当前 DPI"重建窗口大小，并限制在所在显示器的工作区内。
// DPI 变化时必须走这里：系统给的建议矩形只保证物理尺寸不变，而我们要的是
// 逻辑尺寸不变；否则缩放倍率越高，可视的逻辑空间越小。
static void FitToLogical(HWND h, bool keepCenter) {
    if (!h || g_fitting || IsIconic(h) || IsZoomed(h)) return;
    ApplyDpi(h);                       // 字体/缩放系数先与新 DPI 对齐
    UINT dpi = (g_dpiTest >= 96) ? g_dpiTest : WinDpi(h);
    float sc = (float)dpi / 96.f;
    HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return;
    const int waW = mi.rcWork.right - mi.rcWork.left;
    const int waH = mi.rcWork.bottom - mi.rcWork.top;

    int cw = (int)(g_logW * sc + 0.5f), ch = (int)(g_logH * sc + 0.5f);
    int ww = 0, wh = 0;
    ClientToOuter(cw, ch, dpi, ww, wh);
    if (ww > waW) ww = waW;
    if (wh > waH) wh = waH;

    RECT cur;
    GetWindowRect(h, &cur);
    int x = keepCenter ? (cur.left + cur.right - ww) / 2 : cur.left;
    int y = keepCenter ? (cur.top + cur.bottom - wh) / 2 : cur.top;
    if (x < mi.rcWork.left) x = mi.rcWork.left;
    if (y < mi.rcWork.top) y = mi.rcWork.top;
    if (x > mi.rcWork.right - ww) x = mi.rcWork.right - ww;
    if (y > mi.rcWork.bottom - wh) y = mi.rcWork.bottom - wh;

    if (cur.left == x && cur.top == y &&
        cur.right - cur.left == ww && cur.bottom - cur.top == wh)
        return;
    g_fitting = true;
    SetWindowPos(h, nullptr, x, y, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
    g_fitting = false;
    TsUpdateLog("fit dpi=%u log=%.0fx%.0f win=%dx%d wa=%dx%d",
                dpi, (double)g_logW, (double)g_logH, ww, wh, waW, waH);
}

static void ApplyDpi(HWND h) {
    UINT dpi = g_dpiTest >= 96 ? g_dpiTest : WinDpi(h);
    if (dpi == g_dpi && g_fTitle) return;
    g_dpi = dpi;
    g_scale = (float)dpi / 96.f;
    CreateFonts();
}

// 第 3 轮：数据/状态刷新时只失效必要区域（顶栏 + 内容区 + 状态栏），
// 保留侧栏（导航/隐私承诺静态）不重绘。D2D 未启用时退回整窗失效（旧路径不变）。
static bool g_shellLiveArmed = false;
static void InvalidateShellAreas(HWND h, bool includeTop) {
    if (!TsShell::Active()) { InvalidateRect(h, nullptr, FALSE); return; }
    RECT rc;
    if (!GetClientRect(h, &rc)) return;
    float sc = TsD2D::Scale();
    if (sc <= 0.f) sc = 1.f;
    RECT content;
    content.left = (LONG)(220.f * sc);
    content.top = (LONG)((includeTop ? 0.f : 56.f) * sc);
    content.right = rc.right;
    content.bottom = rc.bottom - (LONG)(30.f * sc);
    if (content.bottom > content.top && content.right > content.left)
        InvalidateRect(h, &content, FALSE);
    RECT status;
    status.left = 0;
    status.top = (LONG)(rc.bottom - 30.f * sc);
    status.right = rc.right;
    status.bottom = rc.bottom;
    if (status.top < 0) status.top = 0;
    InvalidateRect(h, &status, FALSE);
    if (includeTop) {
        RECT top{ 0, 0, rc.right, (LONG)(56.f * sc) };
        InvalidateRect(h, &top, FALSE);
    }
}

// 当前 Shell 页面是应用明细时走定向刷新，其余保持原 LoadData 链路
static bool ShellOnAppsPage() {
    return TsShell::Active() && TsShell::Nav() == 1;
}
static void RefreshShellPage() {
    RefreshRuntimeFlags(false);
    if (ShellOnAppsPage()) LoadAppsData();
    else if (TsShell::Active() && TsShell::Nav() >= 2) LoadSettingsPage();
    else LoadData();
}

// ---------- 第 5 轮：设置/隐私页数据与动作 ----------
static std::wstring g_shellErr;
static std::vector<TsShell::CheckItem> g_checks;
static bool g_checksRan = false;
static bool g_checksUp = false;   // 第 6 轮：自检时的服务态，服务恢复/掉线后自动重跑一次
static bool g_settingsLoaded = false;
static bool g_loaderRunning = false, g_loaderElevated = false, g_uiElevated = false;
static DWORD g_loaderPid = 0;
static std::wstring g_loaderDetail;
static int g_sacState = -1;            // 第 6 轮：真实 SAC 策略状态
static DWORD g_runtimeFlagsTick = 0;

static std::wstring FriendlyShellErr(const std::wstring& e) {
    if (e.empty()) return L"操作失败";
    if (e == L"invalid name") return L"进程名不合法";
    if (e == L"whitelist full") return L"白名单已满（最多 32 个）";
    if (e == L"write config failed") return L"写入 config.ini 失败，请检查程序目录权限";
    if (e == L"days out of range") return L"保留天数需在 30 到 3650 之间";
    if (e == L"proxy must be host:port") return L"代理格式应为 host:port，例如 127.0.0.1:7890";
    if (e == L"unknown mirror") return L"未知的镜像源";
    if (e == L"mode must be auto|notify|off") return L"新应用模式不合法";
    if (e.find(L"token") != std::wstring::npos) return L"服务令牌校验失败，请重启统计服务";
    return e;
}

static bool TokenElevated(HANDLE hProcess, bool& elev) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(hProcess, TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION te{};
    DWORD sz = sizeof(te);
    bool ok = GetTokenInformation(tok, TokenElevation, &te, sizeof(te), &sz) != 0;
    if (ok) elev = te.TokenIsElevated != 0;
    CloseHandle(tok);
    return ok;
}

static bool ProcessElevated(DWORD pid, bool& elev) {
#ifndef PROCESS_QUERY_LIMITED_INFORMATION
#define PROCESS_QUERY_LIMITED_INFORMATION 0x1000
#endif
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return false;
    bool ok = TokenElevated(hp, elev);
    CloseHandle(hp);
    return ok;
}

static void DetectLoaderProc() {
    g_loaderRunning = false;
    g_loaderElevated = false;
    g_loaderPid = 0;
    g_loaderDetail = L"未检测到进程";
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"TypeStatLoader.exe") == 0) {
                g_loaderRunning = true;
                g_loaderPid = pe.th32ProcessID;
                wchar_t b[64];
                swprintf_s(b, L"PID %lu", (unsigned long)g_loaderPid);
                g_loaderDetail = b;
                bool ev = false;
                if (ProcessElevated(g_loaderPid, ev)) g_loaderElevated = ev;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
}

static void RunSelfcheck() {
    bool uiEv = false;
    HANDLE self = GetCurrentProcess();
    if (TokenElevated(self, uiEv)) g_uiElevated = uiEv;
    DetectLoaderProc();
    g_checks.clear();
    auto add = [&](const wchar_t* label, bool ok, const std::wstring& detail) {
        TsShell::CheckItem c;
        c.label = label;
        c.ok = ok;
        c.detail = detail;
        g_checks.push_back(std::move(c));
    };

    // 1. 统计服务
    add(L"统计服务", g_data.serverUp,
        g_data.serverUp ? std::wstring(L"127.0.0.1 正常") : std::wstring(L"未响应 /api/health"));

    // 2. 加载器进程
    if (g_loaderRunning) {
        wchar_t b[64];
        swprintf_s(b, L"运行中 PID %lu", (unsigned long)g_loaderPid);
        add(L"加载器进程", true, b);
    } else {
        add(L"加载器进程", false, L"未找到 TypeStatLoader");
    }

    // 3. 加载器权限（需 ≥ 当前界面；管理员宿主需加载器也提权）
    bool lEv = false;
    bool lTok = g_loaderRunning && ProcessElevated(g_loaderPid, lEv);
    bool permOk = false;
    std::wstring permDetail;
    if (!g_loaderRunning) {
        permDetail = L"加载器未运行，无法检测";
    } else if (!lTok) {
        permDetail = L"读取进程令牌受限";
    } else if (lEv) {
        permOk = true;
        permDetail = L"已提权（管理员）";
    } else if (g_uiElevated) {
        permOk = false;
        permDetail = L"普通权限 < 当前界面";
    } else {
        permOk = true;
        permDetail = L"普通权限（≥ 当前界面）";
    }
    g_loaderElevated = lTok && lEv;
    add(L"加载器权限", permOk, permDetail);

    // 4. 数据目录可写（真实临时探针，立即删除）
    wchar_t dd[MAX_PATH] = {0};
    bool dirOk = TsDataDir(dd, MAX_PATH);
    bool writable = false;
    if (dirOk) {
        std::wstring probe = std::wstring(dd) + L"\\.ui_selfcheck.tmp";
        HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h != INVALID_HANDLE_VALUE) { writable = true; CloseHandle(h); }
    }
    add(L"数据目录", writable, writable ? std::wstring(L"可写")
                                      : std::wstring(L"不可写（检查目录权限）"));

    // 5. 配置文件（存在、非只读、可打开写入但不改动内容）
    std::wstring ed = TsExeDir();
    std::wstring cfg = ed.empty() ? L"" : (ed + L"\\config.ini");
    bool cfgOk = false;
    if (!cfg.empty()) {
        DWORD attrs = GetFileAttributesW(cfg.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_READONLY)) {
            HANDLE h = CreateFileW(cfg.c_str(), GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) { cfgOk = true; CloseHandle(h); }
        }
    }
    add(L"配置文件", cfgOk, cfgOk ? std::wstring(L"config.ini 可写")
                                  : std::wstring(L"缺失或只读"));

    // 6. 运行时位数
    add(L"系统位数", sizeof(void*) == 8,
        sizeof(void*) == 8 ? std::wstring(L"64 位运行时") : std::wstring(L"非 64 位"));
    g_checksRan = true;
    g_checksUp = g_data.serverUp;
}

// ---------- 第 6 轮：首次启动标记 + 运行态权限/SAC 探测 ----------
static int ReadSacPolicyState() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\CI\\Policy",
                      0, KEY_READ, &k) != ERROR_SUCCESS) return -1;
    DWORD v = 0, cb = sizeof(v), type = 0;
    LONG rc = RegQueryValueExW(k, L"VerifiedAndReputablePolicyState", nullptr, &type,
                               (BYTE*)&v, &cb);
    RegCloseKey(k);
    if (rc != ERROR_SUCCESS || type != REG_DWORD || cb != sizeof(v)) return -1;
    if (v == 0 || v == 1 || v == 2) return (int)v;
    return -1;
}

static void RefreshRuntimeFlags(bool force) {
    DWORD now = GetTickCount();
    if (!force && g_runtimeFlagsTick && (now - g_runtimeFlagsTick) < 1500) return;
    g_runtimeFlagsTick = now;
    bool ev = false;
    if (TokenElevated(GetCurrentProcess(), ev)) g_uiElevated = ev;
    DetectLoaderProc();
    g_sacState = ReadSacPolicyState();
}

static bool OnboardMarkerExists() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\TypeStat\\UI", 0, KEY_READ, &k)
            != ERROR_SUCCESS) return false;
    DWORD v = 0, cb = sizeof(v), type = 0;
    LONG rc = RegQueryValueExW(k, L"Onboarded", nullptr, &type, (BYTE*)&v, &cb);
    RegCloseKey(k);
    return rc == ERROR_SUCCESS && type == REG_DWORD && cb == sizeof(v) && v != 0;
}

static bool SaveOnboardMarker() {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\TypeStat\\UI", 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    DWORD v = 1;
    LONG rc = RegSetValueExW(k, L"Onboarded", 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
    RegCloseKey(k);
    return rc == ERROR_SUCCESS;
}

static std::string TrimAscii(const std::string& in) {
    size_t a = in.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = in.find_last_not_of(" \t\r\n");
    return in.substr(a, b - a + 1);
}

// 默认配置：4 个默认白名单 + newapp=notify + 空代理 + 默认镜像。
// 只读检查，不经 UI 写 config.ini。
static bool ConfigLooksPristine(bool& exists) {
    exists = false;
    std::wstring ed = TsExeDir();
    if (ed.empty()) return true;
    std::wstring path = ed + L"\\config.ini";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return true;
    exists = true;
    char buf[8192] = {0};
    DWORD got = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);

    bool pristine = true;
    bool inGen = false, inWl = false;
    std::vector<std::string> wl;
    std::string all(buf, got), cur;
    for (size_t i = 0; i <= all.size(); ++i) {
        char c = (i < all.size()) ? all[i] : '\n';
        if (c == '\r') continue;
        if (c != '\n') { cur += c; continue; }
        std::string line = TrimAscii(cur);
        cur.clear();
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line[0] == '[') {
            std::string sec = line;
            for (auto& ch : sec) ch = (char)tolower((unsigned char)ch);
            inGen = (sec == "[general]");
            inWl = (sec == "[whitelist]");
            continue;
        }
        if (inGen) {
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = TrimAscii(line.substr(0, eq));
            std::string v = TrimAscii(line.substr(eq + 1));
            for (auto& ch : k) ch = (char)tolower((unsigned char)ch);
            if (k == "newapp") { if (!v.empty() && v != "notify") pristine = false; }
            else if (k == "proxy") { if (!v.empty()) pristine = false; }
            else if (k == "mirror") { if (!v.empty() && v != "ghproxy") pristine = false; }
        } else if (inWl) {
            size_t eq = line.find('=');
            std::string nm = TrimAscii(eq == std::string::npos ? line : line.substr(0, eq));
            for (auto& ch : nm) ch = (char)tolower((unsigned char)ch);
            if (!nm.empty() && wl.size() < 64) wl.push_back(nm);
        }
    }
    std::vector<std::string> def = { "chrome.exe", "msedge.exe", "notepad.exe", "winword.exe" };
    std::sort(wl.begin(), wl.end());
    std::sort(def.begin(), def.end());
    if (wl != def) pristine = false;
    return pristine;
}

static bool HasExistingSetup() {
    // 只以 events.dat 是否有内容判断“已有数据”；空 stats.db 由服务端启动时创建，不作依据
    wchar_t dd[MAX_PATH] = {0};
    if (TsDataDir(dd, MAX_PATH)) {
        std::wstring ev = std::wstring(dd) + L"\\" + TS_EVENT_NAME;
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        if (GetFileAttributesExW(ev.c_str(), GetFileExInfoStandard, &fad) &&
            (fad.nFileSizeHigh != 0 || fad.nFileSizeLow != 0)) return true;
    }
    bool cfgExists = false;
    if (ConfigLooksPristine(cfgExists)) return false;   // 配置存在但仍是默认模板
    return cfgExists ? true : false;
}

// WM_CREATE 调用：已有标记/配置/数据则自动补写标记并跳过；只有真正首次启动才显示引导。
// 不修改白名单与 config.ini，不等待网络或服务。
static void InitOnboarding() {
    if (!g_useD2D || !TsShell::Active()) return;
    if (OnboardMarkerExists()) return;
    if (HasExistingSetup()) {
        SaveOnboardMarker();          // 旧版本升级用户不再看到首次引导
        return;
    }
    TsShell::SetOnboarding(true);
}

static void SyncSettingsView() {
    if (!TsShell::Active()) return;
    TsShell::SettingsView v;
    if (!g_settingsLoaded) v.status = TsShell::ST_LOADING;
    else if (!g_data.serverUp) v.status = TsShell::ST_SERVER_DOWN;
    else if (g_set.ok && g_set.paused) v.status = TsShell::ST_PAUSED;
    else v.status = TsShell::ST_OK;

    v.paused = g_set.paused;
    v.autostart = g_set.autostart;
    v.autostartMode = g_set.mode;
    v.newapp = (g_set.newapp == L"auto") ? 0 : ((g_set.newapp == L"off") ? 2 : 1);
    v.retentionDays = g_set.retention;
    v.proxy = g_set.proxy;
    v.mirror = g_set.mirror;
    v.whitelist = g_set.wl;
    wchar_t dd[MAX_PATH] = {0};
    if (TsDataDir(dd, MAX_PATH)) v.dataDir = dd;
    std::wstring ed = TsExeDir();
    if (!ed.empty()) v.configPath = ed + L"\\config.ini";
    v.loaderRunning = g_loaderRunning;
    v.loaderElevated = g_loaderElevated;
    v.uiElevated = g_uiElevated;
    v.loaderDetail = g_loaderDetail;
    v.selfcheckRan = g_checksRan;
    v.checks = g_checks;
    v.sacState = g_sacState;
    v.permLow = (g_loaderRunning && g_uiElevated && !g_loaderElevated);

    UpdLock();
    v.upd.phase = (int)InterlockedCompareExchange(&g_upd.phase, 0, 0);
    v.upd.pct = (int)InterlockedCompareExchange(&g_upd.pct, 0, 0);
    v.upd.attemptMirror = (int)InterlockedCompareExchange(&g_upd.mirror, 0, 0);
    v.upd.busy = UpdBusy();
    v.upd.got = g_upd.got;
    v.upd.size = g_upd.size;
    v.upd.ver = g_upd.ver;
    v.upd.err = g_upd.err;
    v.upd.stage = g_upd.stage;
    v.upd.changelog = g_upd.changelog;
    UpdUnlock();
    v.upd.autoCheck = UpdAutoCheckEnabled();
    v.error = g_shellErr;
    v.updated = g_data.updated;
    TsShell::SetSettings(v);
}

static void LoadSettingsPage() {
    RefreshRuntimeFlags(false);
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
        if (!LoadSettings()) {
            g_data.serverUp = false;
            g_set.ok = false;
        }
    } else {
        g_set.ok = false;
    }
    SYSTEMTIME st;
    GetLocalTime(&st);
    swprintf_s(g_data.updated, L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
    g_settingsLoaded = true;
    if (TsShell::Active() && TsShell::Nav() == 3 &&
        (!g_checksRan || (g_checksUp != g_data.serverUp))) RunSelfcheck();
    SyncSettingsView();
}

static bool PostResetData(std::wstring& err) {
    int port = 0;
    std::string token;
    if (!ReadServerJson(port, token)) { err = L"统计服务未运行"; return false; }
    std::string body;
    if (!HttpSend(port, L"POST", L"/api/reset", "", token, body)) {
        err = L"请求失败：服务无响应"; return false;
    }
    JVal v;
    if (!ParseJson(body, v)) { err = L"响应解析失败"; return false; }
    const JVal* ok = v.get("ok");
    if (ok && ok->t == JVal::BOOL && ok->b) return true;
    const JVal* e = v.get("error");
    err = e ? e->asW() : L"清空失败";
    return false;
}

static void ShellSetAction(bool ok, const std::wstring& err, int inputField = 0) {
    if (ok) {
        g_shellErr.clear();
        if (inputField) TsShell::InputResult(inputField, true);
    } else {
        g_shellErr = FriendlyShellErr(err);
        if (inputField) TsShell::InputResult(inputField, false);
    }
    SyncSettingsView();
}

static void HandleShellAction(HWND h, int act) {
    if (act <= 0) return;
    if (act != 25) g_shellErr.clear();   // 旧的失败提示不跨操作残留
    if (act == 6) {
        InvalidateRect(h, nullptr, FALSE);
        return;
    }
    if (act == 30) {
        if (SaveOnboardMarker()) {
            TsShell::CompleteOnboarding();
            g_checksRan = false;
            RefreshRuntimeFlags(true);
            RefreshShellPage();
            InvalidateRect(h, nullptr, FALSE);
        } else {
            TsShell::OnboardFailed(L"无法保存首次引导标记，请检查注册表权限");
            InvalidateRect(h, nullptr, FALSE);
        }
        return;
    }
    if (act == 31) {
        g_checksRan = false;
        LoadSettingsPage();          // 会触发 RunSelfcheck（设置页 + 未自检）
        InvalidateRect(h, nullptr, FALSE);
        return;
    }
    if (act == 32) {
        LoadSettingsPage();
        InvalidateRect(h, nullptr, FALSE);
        return;
    }
    if (act == 25) {
        // 先确认系统注册了 windowsdefender: 协议（精简版/无安全中心应用的系统没有），
        // 避免 ShellExecute 弹系统“需要一个新应用”对话框
        HKEY pk = nullptr;
        bool hasProto = RegOpenKeyExW(HKEY_CLASSES_ROOT, L"windowsdefender", 0, KEY_READ, &pk)
                            == ERROR_SUCCESS;
        if (pk) RegCloseKey(pk);
        HINSTANCE r = nullptr;
        if (hasProto)
            r = ShellExecuteW(h, L"open", L"windowsdefender://", nullptr, nullptr, SW_SHOWNORMAL);
        if (!hasProto || (INT_PTR)r <= 32) {
            g_shellErr = L"无法打开 Windows 安全中心，请手动打开「Windows 安全中心 → 应用和浏览器控制」";
            SyncSettingsView();
        } else {
            g_shellErr.clear();
            SyncSettingsView();
        }
        InvalidateRect(h, nullptr, FALSE);
        return;
    }
    if (act == 1) {
        int nav = TsShell::Nav();
        if (nav == 1) LoadAppsData();
        else if (nav == 0) LoadData();
        else {
            g_checksRan = false;
            LoadSettingsPage();
        }
        InvalidateRect(h, nullptr, FALSE);
        return;
    }
    if (act == 2) {
        std::wstring err;
        bool wantPause = !(g_set.ok && g_set.paused);
        if (PostSetting(L"/api/settings/pause",
                        wantPause ? "{\"paused\":true}" : "{\"paused\":false}", err)) {
            g_shellErr.clear();
        } else {
            g_shellErr = FriendlyShellErr(err);
        }
        if (TsShell::Active() && TsShell::Nav() >= 2) {
            SyncSettingsView();
            InvalidateShellAreas(h, true);
        } else {
            RefreshShellPage();
            InvalidateShellAreas(h, true);
        }
        return;
    }
    if (act == 3) {
        RefreshShellPage();
        InvalidateShellAreas(h, true);
        return;
    }
    if (act == 4) {
        g_appsPage.range = TsShell::AppRange();
        if (g_appsPage.range < 0 || g_appsPage.range > 2) g_appsPage.range = 0;
        LoadAppsData();
        InvalidateShellAreas(h, true);
        return;
    }
    if (act == 5) {
        g_appsPage.selectedFull = TsShell::ClickedApp();
        LoadSelectedApp();
        InvalidateShellAreas(h, true);
        return;
    }

    std::wstring err;
    bool ok = true;
    switch (act) {
    case 10:
        ok = PostSetting(L"/api/settings/pause",
                         g_set.paused ? "{\"paused\":false}" : "{\"paused\":true}", err);
        ShellSetAction(ok, err);
        break;
    case 11:
        ok = PostSetting(L"/api/settings/autostart",
                         g_set.autostart ? "{\"enabled\":false}" : "{\"enabled\":true}", err);
        ShellSetAction(ok, err);
        break;
    case 12: {
        static const char* kNA[3] = { "auto", "notify", "off" };
        int idx = TsShell::ActionIndex();
        if (idx < 0 || idx > 2) idx = 1;
        std::string j = std::string("{\"mode\":\"") + kNA[idx] + "\"}";
        ok = PostSetting(L"/api/settings/newapp", j, err);
        ShellSetAction(ok, err);
        break;
    }
    case 13: {
        std::wstring name = TsShell::ActionText();
        bool valid = !name.empty() && name.size() <= 31 &&
                     name.find(L'.') != std::wstring::npos;
        for (wchar_t c : name) {
            bool okc = (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') ||
                       c == L'.' || c == L'_' || c == L'-';
            if (!okc) valid = false;
        }
        if (!valid) {
            ShellSetAction(false, L"进程名不合法", 1);
            break;
        }
        std::string nm(name.begin(), name.end());
        std::string j = "{\"add\":\"" + nm + "\"}";
        ok = PostSetting(L"/api/settings/whitelist", j, err);
        ShellSetAction(ok, err, 1);
        break;
    }
    case 14: {
        int idx = TsShell::ActionIndex();
        if (idx >= 0 && idx < (int)g_set.wl.size()) {
            std::string nm(g_set.wl[(size_t)idx].begin(), g_set.wl[(size_t)idx].end());
            std::string j = "{\"remove\":\"" + nm + "\"}";
            ok = PostSetting(L"/api/settings/whitelist", j, err);
            ShellSetAction(ok, err);
        }
        break;
    }
    case 15: {
        int days = TsShell::ActionIndex();
        char j[48];
        sprintf_s(j, "{\"days\":%d}", days);
        ok = PostSetting(L"/api/settings/retention", j, err);
        ShellSetAction(ok, err);
        break;
    }
    case 16: {
        std::wstring t = TsShell::ActionText();
        int days = _wtoi(t.c_str());
        if (t.empty() || days < 30 || days > 3650) {
            ShellSetAction(false, L"保留天数需在 30 到 3650 之间", 2);
            break;
        }
        char j[48];
        sprintf_s(j, "{\"days\":%d}", days);
        ok = PostSetting(L"/api/settings/retention", j, err);
        ShellSetAction(ok, err, 2);
        break;
    }
    case 17:
        StartCheck(true);
        SyncSettingsView();
        break;
    case 18:
        StartDownload();
        SyncSettingsView();
        break;
    case 19: {
        std::wstring p = TsShell::ActionText();
        if (!ValidProxyText(p)) {
            ShellSetAction(false, L"代理格式应为 host:port", 3);
            break;
        }
        std::string ps(p.begin(), p.end());
        std::string j = "{\"proxy\":\"" + ps + "\"}";
        ok = PostSetting(L"/api/settings/proxy", j, err);
        ShellSetAction(ok, err, 3);
        break;
    }
    case 20: {
        std::wstring rerr;
        if (PostResetData(rerr)) {
            g_shellErr.clear();
            g_appsPage.loaded = false;
            g_appsPage.selectedFull.clear();
            g_appsPage.detailOk = false;
            LoadData();
            LoadSettingsPage();
        } else {
            g_shellErr = FriendlyShellErr(rerr);
            SyncSettingsView();
        }
        break;
    }
    case 21:
        RunSelfcheck();
        SyncSettingsView();
        break;
    case 22:
        UpdSetAutoCheck(!UpdAutoCheckEnabled());
        g_shellErr.clear();
        SyncSettingsView();
        break;
    case 23:
        UpdOpenPage();
        return;
    case 24: {
        int idx = TsShell::ActionIndex();
        if (idx < 0 || idx >= TsMirrorCount()) break;
        std::wstring id = TsMirrorAt(idx).id;
        std::string ms(id.begin(), id.end());
        std::string j = "{\"mirror\":\"" + ms + "\"}";
        ok = PostSetting(L"/api/settings/mirror", j, err);
        ShellSetAction(ok, err);
        break;
    }
    default:
        return;
    }
    InvalidateRect(h, nullptr, FALSE);
}

static void ShellPasteFromClipboard(HWND h) {
    if (!TsShell::Active() || !TsShell::InputFocused()) return;
    if (!OpenClipboard(h)) return;
    HANDLE hd = GetClipboardData(CF_UNICODETEXT);
    if (hd) {
        const wchar_t* p = (const wchar_t*)GlobalLock(hd);
        if (p) {
            std::wstring txt(p);
            GlobalUnlock(hd);
            if (TsShell::InputPaste(txt)) InvalidateShellAreas(h, false);
        }
    }
    CloseClipboard();
}

static void PositionImeForInput(HWND h) {
    if (!TsShell::Active() || !TsShell::InputFocused()) return;
    float x = 0, y = 0, hh = 0;
    if (!TsShell::InputFocusRect(x, y, hh)) return;
    static HMODULE imm = nullptr;
    static HIMC (WINAPI *pGet)(HWND) = nullptr;
    static BOOL (WINAPI *pSet)(HIMC, LPCOMPOSITIONFORM) = nullptr;
    static BOOL (WINAPI *pRel)(HWND, HIMC) = nullptr;
    if (!imm) {
        imm = LoadLibraryW(L"imm32.dll");
        if (imm) {
            pGet = (HIMC (WINAPI *)(HWND))(void*)GetProcAddress(imm, "ImmGetContext");
            pSet = (BOOL (WINAPI *)(HIMC, LPCOMPOSITIONFORM))(void*)GetProcAddress(imm, "ImmSetCompositionWindow");
            pRel = (BOOL (WINAPI *)(HWND, HIMC))(void*)GetProcAddress(imm, "ImmReleaseContext");
        }
    }
    if (!pGet || !pSet || !pRel) return;
    HIMC hc = pGet(h);
    if (!hc) return;
    float sc = TsD2D::Scale();
    if (sc <= 0.f) sc = 1.f;
    COMPOSITIONFORM cf{};
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos.x = (LONG)(x * sc);
    cf.ptCurrentPos.y = (LONG)((y + hh) * sc);
    pSet(hc, &cf);
    pRel(h, hc);
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g_hwnd = h;
        g_updHwnd = h;
        if (g_viewTest >= 0 && g_viewTest <= 3) g_view = g_viewTest;
        ApplyDpi(h);
        // v0.6：优先初始化 D2D 底座；失败自动回退 GDI+（骨架仅在 D2D 下生效）
        if (g_useD2D) {
            UINT d2dpi = g_dpiTest >= 96 ? g_dpiTest : 0;
            g_useD2D = TsShell::Init(h, d2dpi, g_forceDcrt);
            TsUpdateLog("ui backend=%s (%s)",
                        g_useD2D ? "d2d" : "gdi (d2d init failed)",
                        TsD2D::Diag());
        } else {
            TsUpdateLog("ui backend=gdi (forced)");
        }
        {
            RECT cr; GetClientRect(h, &cr);
            TsUpdateLog("ui start: dpi=%u scale=%.2f log=%.0fx%.0f client=%ldx%ld",
                        g_dpi, (double)g_scale, (double)g_logW, (double)g_logH,
                        (long)cr.right, (long)cr.bottom);
        }
        // 第 6 轮：首次启动检测 + 权限/SAC 快照。只读本地文件/注册表，
        // 不发网络请求，不阻塞下面的定时器、管道与 loader/server。
        RefreshRuntimeFlags(true);
        if (g_useD2D && TsShell::Active()) {
            SyncSettingsView();
            InitOnboarding();
        }
        // 首次 1.2s 拉数据（开窗不阻塞），之后正常 10s 兜底轮询；
        // 管道实时通知到达时走 300ms 节流定时器（WM_TIMER 4）立即刷新概览
        SetTimer(h, 1, 1200, nullptr);
        // 启动 6s 后检查一次更新（24h 内不重复），不阻塞开窗
        SetTimer(h, 2, 6000, nullptr);
        // 2.5s 后回写一次 D2D 首帧诊断（frame1 hr 追加在 Diag() 尾部）
        if (g_useD2D) {
            SetTimer(h, 3, 2500, nullptr);
            TsLive::Start(h);            // 命名管道客户端线程；失败自动回退轮询
        }
        return 0;

    case WM_SIZE:
        // D2D 的 HwndRenderTarget 需要在尺寸变化时同步 Resize；
        // GDI+ 路径保持原行为（CS_HREDRAW|CS_VREDRAW 触发整窗重绘）。
        if (TsShell::Active())
            TsShell::Resize((UINT)(LOWORD(lp)), (UINT)(HIWORD(lp)));
        break;

    case WM_DPICHANGED: {
        RECT* sug = (RECT*)lp;
        ApplyDpi(h);
        if (TsShell::Active())
            TsShell::DpiChanged(h);           // SetDpi 对齐新缩放，缓存全是 DIP 无需清
        // 系统的建议矩形保持"物理尺寸不变"，在高缩放上会把窗口挤成巴掌大
        // （300% 时 980×660 物理 = 327×220 逻辑）。这里只借它确定落点，
        // 尺寸一律按逻辑尺寸重建。
        if (sug) SetWindowPos(h, nullptr, sug->left, sug->top, 0, 0,
                              SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSIZE);
        FitToLogical(h, true);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }

    case WM_GETMINMAXINFO: {
        MINMAXINFO* mm = (MINMAXINFO*)lp;
        // 工作区必须取窗口所在显示器：SPI_GETWORKAREA 只返回主屏，副屏会算错
        MONITORINFO mi;
        mi.cbSize = sizeof(mi);
        HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
        if (!GetMonitorInfoW(mon, &mi)) {
            mi.rcWork.left = 0; mi.rcWork.top = 0;
            mi.rcWork.right = 1024; mi.rcWork.bottom = 768;
        }
        LONG maxW = mi.rcWork.right - mi.rcWork.left;
        LONG maxH = mi.rcWork.bottom - mi.rcWork.top;
        LONG minW = (LONG)S(640.f), minH = (LONG)S(420.f);
        // 高 DPI 小屏上 S(640) 可能比屏幕还宽，最小尺寸不能超过工作区
        if (minW > maxW) minW = maxW;
        if (minH > maxH) minH = maxH;
        mm->ptMinTrackSize.x = minW;
        mm->ptMinTrackSize.y = minH;
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(h, &ps);
        if (TsShell::Active()) {
            // D2D 底座：本地 HwndRenderTarget 直绘 / 远程会话 DCRT+GDI 呈现
            RECT rc;
            GetClientRect(h, &rc);
            TsShell::Frame(h, hdc, rc.right, rc.bottom);
        } else {
            Paint(h, hdc);                    // GDI+ 回退路径（v0.5.15 原样）
        }
        EndPaint(h, &ps);
        return 0;
    }

    case WM_TIMER:
        if (wp == 3) {
            KillTimer(h, 3);
            TsUpdateLog("d2d diag:%s", TsD2D::Diag());
        } else if (wp == 4) {
            // 管道通知的节流刷新（周期调用；持续打字时也按最多 200ms 一次更新）
            KillTimer(h, 4);
            g_shellLiveArmed = false;
            RefreshShellPage();
            InvalidateShellAreas(h, true);
            static int liveDiag = 0;
            if (liveDiag < 3) {
                ++liveDiag;
                TsUpdateLog("ui live refresh #%d (pipe=%d)", liveDiag,
                            TsLive::Connected() ? 1 : 0);
            }
        } else if (wp == 1) {
            RefreshShellPage();
            if (TsShell::Active()) InvalidateShellAreas(h, true);
            else InvalidateRect(h, nullptr, FALSE);
            // 服务端没起来时 2s 后重试（更新重启后 server 可能比 UI 慢半拍），
            // 正常且管道在线回到 10s 兜底；管道不可用（旧服务/权限/启动顺序）
            // 时保持 2s HTTP 轮询回退（不新增端口）
            bool fast = !g_data.serverUp;
            if (g_useD2D && !fast && !TsLive::Connected()) fast = true;
            SetTimer(h, 1, fast ? 2000 : 10000, nullptr);
        } else if (wp == 2) {
            KillTimer(h, 2);
            // 自动检查要读代理设置；服务端刚起来时可能还没就绪，最多重试 3 次
            if (!LoadSettings() && g_autoTries < 3) {
                ++g_autoTries;
                SetTimer(h, 2, 5000, nullptr);
                return 0;
            }
            if (UpdShouldAutoCheck()) StartCheck(false);
        }
        return 0;

    // ---------- 第 3 轮：命名管道实时通知（仅后台线程 PostMessage 到这里） ----------
    case WM_APP_LIVE:
        if (TsShell::Active()) {
            if (wp) {
                TsUpdateLog("ui live: pipe connected");
                RefreshShellPage();
                SetTimer(h, 1, 10000, nullptr);
            } else {
                TsUpdateLog("ui live: pipe disconnected -> 2s HTTP polling fallback");
                SetTimer(h, 1, 2000, nullptr);
            }
            InvalidateShellAreas(h, true);
        }
        return 0;

    case WM_APP_STATS:
        if (TsShell::Active() && !g_shellLiveArmed) {
            g_shellLiveArmed = true;
            SetTimer(h, 4, 200, nullptr);
        }
        return 0;

    // 工作线程只投递"状态变了"，绘制仍在本线程
    case WM_APP_UPDATE:
        if (UpdPhaseNow() == UP_READY) UpdLaunch();
        if (TsShell::Active() && TsShell::Nav() >= 2) {
            SyncSettingsView();
            InvalidateShellAreas(h, true);
        } else {
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;

    case WM_APP_UPDATE_POPUP:
        UpdShowNetPopup();
        return 0;

    // 系统主题/颜色变化：重读 AppsUseLightTheme，变了就立即重绘（不重启进程）
    case WM_SETTINGCHANGE:
        if (TsShell::Active()) {
            TsShell::ThemeChanged();          // token 重读 + 清画刷缓存
            InvalidateRect(h, nullptr, FALSE);
        }
        if (ApplyTheme(h)) InvalidateRect(h, nullptr, FALSE);
        return 0;

    case WM_MOUSEMOVE: {
        float x = (float)(short)LOWORD(lp) / g_scale;
        float y = (float)(short)HIWORD(lp) / g_scale;
        if (!g_trackLeave) {
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, h, 0 };
            if (TrackMouseEvent(&tme)) g_trackLeave = true;
        }
        // 反算悬停天：仅 GDI+ 旧趋势图路径使用；D2D 概览的柱形悬停单独处理
        if (TsShell::Active()) {
            if (TsShell::MouseMove(x, y)) InvalidateShellAreas(h, false);
            return 0;
        }
        // 反算悬停天：只认当前趋势图的绘图区；出了绘图区立刻清掉。
        // 只在天索引变化时失效重绘——柱内/点间微动不触发任何绘制。
        int want = -1;
        bool inside = (x >= g_plotRect.X && x <= g_plotRect.X + g_plotRect.Width &&
                       y >= g_plotRect.Y - 6.f && y <= g_plotRect.Y + g_plotRect.Height + 6.f);
        if (g_plotSum && !g_plotSum->days.empty() && inside) {
            const size_t n = g_plotSum->days.size();
            if (n <= 16) {
                float slot = g_plotRect.Width / (float)n;
                int idx = (int)((x - g_plotRect.X) / slot);
                if (idx < 0) idx = 0;
                if (idx >= (int)n) idx = (int)n - 1;
                want = idx;
            } else {
                float best = 1e9f;
                for (size_t i = 0; i < n; ++i) {
                    float px = (n == 1) ? g_plotRect.X + g_plotRect.Width * 0.5f
                             : g_plotRect.X + g_plotRect.Width * (float)i / (float)(n - 1);
                    float d = fabsf(px - x);
                    if (d < best) { best = d; want = (int)i; }
                }
                float half = (n > 1) ? (g_plotRect.Width / (float)(n - 1)) * 0.5f
                                     : g_plotRect.Width * 0.5f;
                if (best > half) want = -1;   // 离最近的数据点太远，不算悬停
            }
        }
        if (want != g_hoverDay) { g_hoverDay = want; InvalidateRect(h, nullptr, FALSE); }
        return 0;
    }

    case WM_MOUSELEAVE:
        g_trackLeave = false;
        if (TsShell::Active()) {
            TsShell::MouseLeave();
            InvalidateShellAreas(h, false);
            return 0;
        }
        if (g_hoverDay != -1) { g_hoverDay = -1; InvalidateRect(h, nullptr, FALSE); }
        return 0;

    // 拖动/缩放结束：立即记住"逻辑尺寸"与位置（用户可能随后直接关机）
    case WM_ENTERSIZEMOVE: {
        RECT cr = {0, 0, 0, 0};
        GetClientRect(h, &cr);
        g_szMoveW = cr.right;
        g_szMoveH = cr.bottom;
        return 0;
    }

    case WM_EXITSIZEMOVE: {
        RECT cr;
        GetClientRect(h, &cr);
        // 只移动不改尺寸时不回写，避免在 300% 这类"窗口顶到工作区"的屏上
        // 把逻辑尺寸一点点磨小
        bool resized = (cr.right != g_szMoveW || cr.bottom != g_szMoveH);
        if (resized && !IsZoomed(h) && !IsIconic(h)) {
            UINT dpi = WinDpi(h);
            if (cr.right > 0 && cr.bottom > 0 && dpi >= 96) {
                float sc = (float)dpi / 96.f;
                g_logW = (float)cr.right / sc;
                g_logH = (float)cr.bottom / sc;
                // 下限与 WM_GETMINMAXINFO 一致，避免存下画不出内容的尺寸
                if (g_logW < 640.f) g_logW = 640.f;
                if (g_logH < 420.f) g_logH = 420.f;
            }
        }
        SaveWinPos(h);
        return 0;
    }

    case WM_LBUTTONDOWN: {
        float x = (float)(short)LOWORD(lp) / g_scale;
        float y = (float)(short)HIWORD(lp) / g_scale;
        if (TsShell::Active()) {
            int act = TsShell::Click(x, y);
            if (act) HandleShellAction(h, act);
            if (TsShell::InputFocused()) PositionImeForInput(h);
            return 0;
        }
        int id = HitTest(x, y);
        if (!id) {
            if (g_view == 1 || g_view == 3) {
                g_editFocus = false;
                g_proxyFocus = false;
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        }
        DoAction(id);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }

    case WM_KEYDOWN:
        if (TsShell::Active()) {
            bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (ctrl && (wp == 'V' || wp == 'v') && TsShell::InputFocused()) {
                ShellPasteFromClipboard(h);
                return 0;
            }
            int act = TsShell::KeyEx(wp, ctrl);
            if (act < 0) return 0;
            if (act > 0) {
                HandleShellAction(h, act);
                if (TsShell::InputFocused()) PositionImeForInput(h);
                return 0;
            }
            if (wp == VK_F5) {
                RefreshShellPage();
                InvalidateShellAreas(h, true);
            }
            return 0;
        }
        if (wp == VK_F5) {
            if (ShellOnAppsPage()) LoadAppsData();
            else LoadData();
            InvalidateRect(h, nullptr, FALSE);
        }
        else if (wp == VK_RETURN && (g_view == 1 || g_view == 3) && g_proxyFocus) {
            DoAction(65);
            InvalidateRect(h, nullptr, FALSE);
        } else if (wp == VK_ESCAPE && g_proxyFocus) {
            g_proxyFocus = false;
            g_proxyEdit = g_set.proxy;
            InvalidateRect(h, nullptr, FALSE);
        } else if (wp == VK_RETURN && g_view == 1 && g_retEditFocus) {
            DoAction(25);
            InvalidateRect(h, nullptr, FALSE);
        } else if (wp == VK_ESCAPE && g_retEditFocus) {
            g_retEditFocus = false;
            InvalidateRect(h, nullptr, FALSE);
        } else if (wp == VK_RETURN && g_view == 1 && g_editFocus) {
            DoAction(40);
            InvalidateRect(h, nullptr, FALSE);
        } else if (wp == VK_ESCAPE && g_editFocus) {
            g_editFocus = false;
            InvalidateRect(h, nullptr, FALSE);
        } else if (wp == VK_ESCAPE && g_view == 3) {
            DoAction(68);                      // 网络设置：Esc 返回设置
            InvalidateRect(h, nullptr, FALSE);
        } else if (wp == VK_ESCAPE && g_view == 2) {
            DoAction(3);                       // 详情页：Esc 返回统计
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;

    case WM_CHAR:
        if (TsShell::Active()) {
            if (TsShell::InputChar((wchar_t)wp)) InvalidateShellAreas(h, false);
            return 0;
        }
        if ((g_view == 1 || g_view == 3) && g_proxyFocus) {
            if (wp == 8) {
                if (!g_proxyEdit.empty()) g_proxyEdit.pop_back();
            } else if (wp >= 32 && wp < 127 && g_proxyEdit.size() < 64) {
                g_proxyEdit.push_back((wchar_t)wp);
            }
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        if (g_view == 1 && g_retEditFocus) {
            if (wp == 8) {
                if (!g_retEdit.empty()) g_retEdit.pop_back();
            } else if (wp >= L'0' && wp <= L'9' && g_retEdit.size() < 4) {
                g_retEdit.push_back((wchar_t)wp);
            }
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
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

    case WM_PRINTCLIENT: {
        // 供测试/诊断把完整界面画到内存 DC（窗口可以大于屏幕）。
        // 仅 GDI+ 回退路径支持；D2D 直绘不走 GDI DC，D2D 生效时直接忽略。
        if (!TsShell::Active())
            Paint(h, (HDC)wp);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (TsShell::Active()) {
            if (TsShell::Wheel(GET_WHEEL_DELTA_WPARAM(wp)))
                InvalidateShellAreas(h, false);
            return 0;
        }
        int d = GET_WHEEL_DELTA_WPARAM(wp);
        float step = -(float)d / (float)WHEEL_DELTA * 90.f;
        if (g_view == 1 && g_setMaxScroll > 0.f) {
            g_setScroll += step;
            if (g_setScroll < 0.f) g_setScroll = 0.f;
            if (g_setScroll > g_setMaxScroll) g_setScroll = g_setMaxScroll;
            InvalidateRect(h, nullptr, FALSE);
        } else if (g_view == 3 && g_netMaxScroll > 0.f) {
            g_netScroll += step;
            if (g_netScroll < 0.f) g_netScroll = 0.f;
            if (g_netScroll > g_netMaxScroll) g_netScroll = g_netMaxScroll;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }

    case WM_PASTE:
        if (TsShell::Active()) {
            ShellPasteFromClipboard(h);
            return 0;
        }
        break;

    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
        // 输入框聚焦时把候选/组合窗口定位到输入框下方；输入法提交字符经
        // TranslateMessage 转成 WM_CHAR 进入 TsShell::InputChar
        if (TsShell::Active()) PositionImeForInput(h);
        break;

    case WM_CLOSE:
        SaveWinPos(h);            // 关窗前最后存一次（点 × 关闭不经过 EXITSIZEMOVE）
        DestroyWindow(h);
        return 0;

    case WM_DESTROY:
        SaveWinPos(h);
        KillTimer(h, 1);
        KillTimer(h, 2);
        KillTimer(h, 3);
        KillTimer(h, 4);
        TsLive::Stop();
        TsShell::Shutdown();
        g_updHwnd = nullptr;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int show) {
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);   // PortAlive 用裸 socket

    // COM（STA）：DWrite/D2D 的宿主要求；GDI+ 不受影响。
    // 与消息循环同线程初始化/释放。
    HRESULT cohr = CoInitializeEx(nullptr,
                                  COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    // 测试钩子：强制 DPI（如 --dpi 144），只在显式传参时生效；--gdi 强制回退
    {
        wchar_t eb[32] = {0};
        DWORD n = GetEnvironmentVariableW(L"TYPESTAT_UI_DPI", eb, 32);
        if (n > 0 && n < 32) g_dpiTest = (UINT)_wtoi(eb);
        n = GetEnvironmentVariableW(L"TYPESTAT_UI_GDI", eb, 32);
        if (n > 0 && n < 32 && eb[0] == L'1') g_useD2D = false;
        n = GetEnvironmentVariableW(L"TYPESTAT_UI_DCRT", eb, 32);
        if (n > 0 && n < 32 && eb[0] == L'1') g_forceDcrt = true;
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv) {
            for (int i = 1; i + 1 < argc; ++i) {
                if (!_wcsicmp(argv[i], L"--dpi")) g_dpiTest = (UINT)_wtoi(argv[i + 1]);
                if (!_wcsicmp(argv[i], L"--view")) g_viewTest = _wtoi(argv[i + 1]);
            }
            for (int i = 1; i < argc; ++i) {
                if (!_wcsicmp(argv[i], L"--gdi")) g_useD2D = false;
                if (!_wcsicmp(argv[i], L"--dcrt")) g_forceDcrt = true;
            }
            LocalFree(argv);
        }
        if (g_dpiTest < 96 || g_dpiTest > 480) g_dpiTest = 0;
    }

    // 更新状态机：线程与绘制共享 g_upd，先建锁再开窗
    InitializeCriticalSection(&g_updCs);
    g_updCsInit = true;
    g_upd.pageUrl = TS_RELEASE_PAGE;
    CleanUpdateLeftovers();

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
    // 注册时用系统当前图标尺寸取图；建窗后再按窗口所在显示器的 DPI 重设一次
    wc.hIcon = AppIcon(GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON));
    wc.hIconSm = AppIcon(GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON));
    wc.lpszClassName = kClass;
    if (!RegisterClassExW(&wc)) { GdiplusShutdown(gdip); return 1; }

    // 窗口几何以「逻辑尺寸」为准（默认 980×660 DIP），物理尺寸 = 逻辑 × DPI。
    // 0.5.2 及更早把物理像素当尺寸存，切到高缩放后窗口不长大、绘制却按新
    // DPI 放大，可视的逻辑空间越来越小（300% 只剩 327×220），设置页就只剩标题。
    RECT saved;
    UINT savedDpi = 0;
    float savedW = 0.f, savedH = 0.f;
    bool useSaved = LoadWinPos(saved, savedDpi, savedW, savedH);
    // 旧记录（无 LogW/LogH）的尺寸不可信：0.5.2 在 300% 下会把被 WM_DPICHANGED
    // 压到最小尺寸的窗口原样写回，换算后正好是 640×420，看起来"合法"却永远
    // 画不全。只有换算后明显大于默认值（≥900×600）才采用，其余一律重建。
    // 位置始终沿用。
    if (useSaved && savedW >= 900.f && savedH >= 600.f) {
        g_logW = savedW;
        g_logH = savedH;
        if (g_logW > 1920.f) g_logW = 1920.f;
        if (g_logH > 1200.f) g_logH = 1200.f;
    }

    UINT sysDpi = SysDpi();
    g_scale = (float)sysDpi / 96.f;

    // 工作区优先取上次窗口所在显示器，否则主屏
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    HMONITOR mon = useSaved ? MonitorFromRect(&saved, MONITOR_DEFAULTTONEAREST)
                            : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!GetMonitorInfoW(mon, &mi)) {
        mi.rcWork.left = 0; mi.rcWork.top = 0;
        mi.rcWork.right = 1024; mi.rcWork.bottom = 768;
    }
    const int waW = mi.rcWork.right - mi.rcWork.left;
    const int waH = mi.rcWork.bottom - mi.rcWork.top;

    int cw = (int)(g_logW * g_scale + 0.5f), ch = (int)(g_logH * g_scale + 0.5f);
    int ww = 0, wh = 0;
    ClientToOuter(cw, ch, sysDpi, ww, wh);
    if (ww > waW) ww = waW;
    if (wh > waH) wh = waH;

    // 默认居中（CW_USEDEFAULT 会按"级联"摆放，容易压到任务栏）；有记忆用记忆坐标
    int wx = mi.rcWork.left + (waW - ww) / 2;
    int wy = mi.rcWork.top + (waH - wh) / 2;
    if (useSaved) {
        // 只复用坐标，尺寸已经按逻辑尺寸重算；坐标越界时 ClampWinRect 会拉回来
        RECT want = { saved.left, saved.top, saved.left + ww, saved.top + wh };
        if (ClampWinRect(want)) { wx = want.left; wy = want.top; }
    }

    HWND h = CreateWindowExW(0, kClass, L"TypeStat 打字统计", WS_OVERLAPPEDWINDOW,
                             wx, wy, ww, wh,
                             nullptr, nullptr, inst, nullptr);
    if (!h) { GdiplusShutdown(gdip); return 1; }
    ApplyTheme(h);            // 客户区配色 + DWM 深色标题栏（跟随系统当前主题）

    // 注册窗口类时的图标是按系统 DPI 取的；窗口可能落在另一块缩放不同的屏上，
    // 这里按窗口实际 DPI 再设一次（32×scale 给任务栏/Alt+Tab，16×scale 给标题栏）。
    {
        UINT wdpi = 96;
        typedef UINT (WINAPI *GetDpiForWinFn)(HWND);
        GetDpiForWinFn gd = (GetDpiForWinFn)(void*)GetProcAddress(
            GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
        if (gd) wdpi = gd(h);
        int big = MulDiv(32, (int)wdpi, 96), small = MulDiv(16, (int)wdpi, 96);
        SendMessageW(h, WM_SETICON, ICON_BIG, (LPARAM)AppIcon(big, big));
        SendMessageW(h, WM_SETICON, ICON_SMALL, (LPARAM)AppIcon(small, small));
    }

    // 建窗之后才拿得到"窗口实际所在显示器"的 DPI，按逻辑尺寸再校正一次
    FitToLogical(h, false);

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
    WSACleanup();
    if (SUCCEEDED(cohr)) CoUninitialize();
    return 0;
}
