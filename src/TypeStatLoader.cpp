// TypeStatLoader.cpp —— 白名单加载器（产品代码 v0.1，对应决策 E1 = c-1）
//
// 行为：
//   * 常驻托盘，只在前台窗口属于白名单进程时，给"该进程里拥有窗口的线程"装
//     WH_GETMESSAGE 线程钩子（不做远程线程注入，不碰非白名单进程）。
//   * 应用启动时窗口还没建出来 → 拿不到线程；靠前台窗口事件 + 500ms 兜底轮询
//     延迟补挂，窗口一出现就能挂上。
//   * 非白名单应用获得焦点时，托盘气泡提示"当前应用未启用统计，点击添加"。
//   * 退出/停止：置位 Local\TypeStat.Stop，DLL 在下次回调里注销 sink；
//     加载器随即 UnhookWindowsHookEx 全部钩子（DLL 模块按 E2 驻留到宿主退出）。
//
// 命令行：
//   TypeStatLoader.exe                 常驻
//   TypeStatLoader.exe --stats         输出 events.dat 聚合结果（JSON）
//   TypeStatLoader.exe --stats --reset 输出后清空
//   TypeStatLoader.exe --stop          通知运行中的加载器退出

#define __USE_MINGW_ANSI_STDIO 1
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "common.h"
#include "json_min.h"

#define TS_LOADER_VER "0.6.0"

#define WM_TRAY       (WM_APP + 1)
#define TIMER_POLL    1
#define TIMER_TRAY    2
#define MAX_HOOKS     96
#define MAX_WL        64

struct HookRec { DWORD pid; DWORD tid; HHOOK hook; };
static HookRec g_hooks[MAX_HOOKS];
static int     g_hookCount = 0;

static wchar_t g_dir[MAX_PATH];        // 安装目录：exe / config.ini / loader.log
static wchar_t g_dataDir[MAX_PATH];    // 数据目录（%ProgramData%\TypeStat）：events.dat 必须与 DLL 一致
static wchar_t g_dll[MAX_PATH];
static HINSTANCE g_inst;
static HWND    g_wnd;
static HMODULE g_hDll;
static HANDLE  g_evtStop;
static HANDLE  g_evtReload = nullptr;
static HANDLE  g_sharedMap = nullptr;
static TsShared* g_shared = nullptr;
static bool    g_enabled = true;
static char    g_curApp[64] = {0};          // 当前前台应用（已小写）
static char    g_lastUnknown[64] = {0};      // 最后一个未启用应用（点托盘时前台会变成 shell）
static char    g_prompted[32][64];          // 已提示过的应用，避免刷屏（每应用每次运行一次）
static int     g_promptedN = 0;
static char    g_wl[MAX_WL][64];
static int     g_wlN = 0;
static bool    g_verbose = false;

// 新应用处理模式（config.ini 的 [general] newapp）
//   NA_AUTO   : 所有应用都统计（不依赖名单）
//   NA_NOTIFY : 名单外应用弹气泡提醒，点击加入
//   NA_OFF    : 只统计名单内应用，不提醒
enum NewAppMode { NA_OFF = 0, NA_NOTIFY = 1, NA_AUTO = 2 };
static NewAppMode g_newApp = NA_NOTIFY;
static bool    g_trayOk = false;
static UINT    g_taskbarMsg = 0;
static wchar_t g_trayTip[128] = L"TypeStat 输入统计";
static wchar_t g_lastSentTip[128] = {0};
static char    g_balloonApp[64] = {0};      // 当前提醒气泡对应的应用（点击气泡时使用）
static void TraySetTip();
static PROCESS_INFORMATION g_srv = {};   // 聚合服务子进程（父进程退出即自退）

// 挂钩失败缓存：32 位宿主/受保护进程会持续失败，避免每 300ms 重试+刷日志
struct HookFail { DWORD pid, tid, tick; };
static HookFail g_fails[48];
static int      g_failN = 0;

// ---------- 日志 ----------
static void Log(const char* fmt, ...) {
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\loader.log", g_dir);
    // 500KB 轮转一次：长时间运行 + 反复挂载失败时日志可能很大，别让它无限长
    static DWORD lastRotate = 0;
    DWORD nowTick = GetTickCount();
    if (nowTick - lastRotate > 60000) {
        lastRotate = nowTick;
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        if (GetFileAttributesExW(path, GetFileExInfoStandard, &fad) &&
            fad.nFileSizeHigh == 0 && fad.nFileSizeLow > 500u * 1024u) {
            wchar_t old[MAX_PATH + 8];
            swprintf_s(old, MAX_PATH + 8, L"%s.1", path);
            MoveFileExW(path, old, MOVEFILE_REPLACE_EXISTING);
        }
    }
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
    if (g_verbose) { fputs(buf, stdout); }
}

static void LowerAscii(char* s) { for (; *s; ++s) *s = (char)tolower((unsigned char)*s); }

// ---------- 配置 ----------
static void WriteDefaultConfig() {
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\%s", g_dir, TS_CONFIG_NAME);
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) return;
    const char* def =
        "# TypeStat 配置\r\n"
        "# newapp: auto=自动统计所有应用 / notify=新应用提醒 / off=仅统计名单\r\n"
        "# proxy:  检查更新用的 HTTP 代理，如 127.0.0.1:7890；留空直连\r\n"
        "[general]\r\n"
        "newapp=notify\r\n"
        "proxy=\r\n"
        "\r\n"
        "# 一行一个 exe 名，不区分大小写\r\n"
        "[whitelist]\r\n"
        "chrome.exe\r\n"
        "msedge.exe\r\n"
        "notepad.exe\r\n"
        "winword.exe\r\n";
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD w = 0; WriteFile(h, def, (DWORD)strlen(def), &w, nullptr);
    CloseHandle(h);
}

static NewAppMode ParseNewAppMode(const char* v) {
    if (_stricmp(v, "auto") == 0) return NA_AUTO;
    if (_stricmp(v, "off") == 0) return NA_OFF;
    return NA_NOTIFY;
}

static void LoadConfig() {
    g_wlN = 0;
    g_newApp = NA_NOTIFY;
    WriteDefaultConfig();
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\%s", g_dir, TS_CONFIG_NAME);
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    char buf[8192] = {0};
    DWORD got = 0; ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr); CloseHandle(h);

    char section[32] = {0};   // 当前段名（小写）；空段名按旧格式当白名单处理
    char* p = buf;
    while (*p) {
        char* line = p;
        while (*p && *p != '\r' && *p != '\n') ++p;
        if (*p) { *p++ = 0; while (*p == '\r' || *p == '\n') ++p; }

        while (*line == ' ' || *line == '\t') ++line;
        if (!*line || *line == '#' || *line == ';') continue;

        if (*line == '[') {
            char* e = strchr(line, ']');
            if (e) *e = 0;
            strncpy_s(section, sizeof(section), line + 1, _TRUNCATE);
            LowerAscii(section);
            continue;
        }

        if (strcmp(section, "general") == 0) {
            char* eq = strchr(line, '=');
            if (!eq) continue;
            *eq = 0;
            char* key = line;
            while (*key == ' ' || *key == '\t') ++key;
            char* v = eq + 1;
            while (*v == ' ' || *v == '\t') ++v;
            LowerAscii(key);
            if (strcmp(key, "newapp") == 0) g_newApp = ParseNewAppMode(v);
            continue;
        }
        if (*section && strcmp(section, "whitelist") != 0) continue;   // 其他段忽略

        char* eq = strchr(line, '=');
        if (eq) *eq = 0;
        LowerAscii(line);
        if (g_wlN < MAX_WL) { strncpy_s(g_wl[g_wlN], sizeof(g_wl[0]), line, sizeof(g_wl[0]) - 1); g_wlN++; }
    }
    Log("config: %d whitelist entries, newapp=%d", g_wlN, (int)g_newApp);
}

static bool IsWhitelisted(const char* exe) {
    for (int i = 0; i < g_wlN; ++i) if (_stricmp(g_wl[i], exe) == 0) return true;
    return false;
}

// 是否应挂钩该进程：自动模式全收，其余模式只看名单
static bool ShouldHook(const char* exe) {
    return g_newApp == NA_AUTO || IsWhitelisted(exe);
}

// ---------- 共享状态（供已注入的 DLL 读取） ----------
static void CreateShared() {
    g_sharedMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                     sizeof(TsShared), TS_SHARED_NAME);
    if (!g_sharedMap) { Log("shared map failed err=%lu", GetLastError()); return; }
    g_shared = (TsShared*)MapViewOfFile(g_sharedMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(TsShared));
    if (!g_shared) { Log("map view failed err=%lu", GetLastError()); return; }
    memset(g_shared, 0, sizeof(*g_shared));
    g_shared->magic = TS_SHARED_MAGIC;
    g_shared->ver   = 1;
}

static void PublishShared() {
    if (!g_shared) return;
    LONG n = 0;
    // 自动模式发布 0：DLL 侧约定 wlCount==0 表示"不限名单"
    for (int i = 0; g_newApp != NA_AUTO && i < g_wlN && n < TS_WL_MAX; ++i) {
        size_t len = strlen(g_wl[i]);
        if (len == 0 || len >= TS_WL_LEN) continue;
        memcpy((void*)g_shared->wl[n], g_wl[i], len + 1);
        ++n;
    }
    g_shared->wlCount = n;
    InterlockedIncrement(&g_shared->gen);
    Log("shared published: wl=%ld paused=%ld gen=%ld", (long)n, (long)g_shared->paused,
        (long)g_shared->gen);
}

// ---------- 进程信息 ----------
static bool ExeNameOf(DWORD pid, char* out, size_t cch) {
    out[0] = 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[MAX_PATH] = {0};
    DWORD n = MAX_PATH;
    bool ok = QueryFullProcessImageNameW(h, 0, path, &n) != 0;
    CloseHandle(h);
    if (!ok) return false;
    const wchar_t* base = wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    char tmp[128] = {0};
    WideCharToMultiByte(CP_ACP, 0, base, -1, tmp, sizeof(tmp) - 1, nullptr, nullptr);
    LowerAscii(tmp);
    strncpy_s(out, cch, tmp, cch - 1);
    return true;
}

struct TidAcc { DWORD pid; DWORD tids[8]; wchar_t cls[8][64]; HWND roots[8]; int n; };

// 只收集"拥有可见顶层窗口"的线程——这是 UI 线程的可靠标志。
// 必须过滤隐藏窗口：Chrome / Edge 有大量隐藏的消息窗口，把它们的工作线程
// 也挂上 TSF 会拖慢浏览器，甚至让浏览器在 26H2 上崩溃。
// 每个进程最多 4 个线程，避免一个浏览器占满整张钩子表。
static BOOL CALLBACK CollectTidProc(HWND h, LPARAM lp) {
    TidAcc* a = (TidAcc*)lp;
    if (!IsWindowVisible(h)) return TRUE;
    if (GetAncestor(h, GA_ROOT) != h) return TRUE;
    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(h, &pid);
    if (pid != a->pid || !tid) return TRUE;
    for (int i = 0; i < a->n; ++i) if (a->tids[i] == tid) return TRUE;
    if (a->n < 4) {
        a->cls[a->n][0] = 0;
        GetClassNameW(h, a->cls[a->n], 64);
        a->roots[a->n] = h;
        a->tids[a->n++] = tid;
    }
    return TRUE;
}

// 子窗口线程：新版记事本的编辑区（RichEditD2DPT）是主窗口的子窗口，
// 与主窗口不在同一线程。EnumChildWindows 会递归枚举全部后代。
// 只对"顶层窗口线程很少"的进程调用，浏览器这类多进程多线程应用不进这条路。
static BOOL CALLBACK CollectChildTidProc(HWND h, LPARAM lp) {
    TidAcc* a = (TidAcc*)lp;
    DWORD pid = 0;
    DWORD tid = GetWindowThreadProcessId(h, &pid);
    if (pid != a->pid || !tid) return TRUE;
    for (int i = 0; i < a->n; ++i) if (a->tids[i] == tid) return TRUE;
    if (a->n < 8) {
        a->cls[a->n][0] = 0;
        GetClassNameW(h, a->cls[a->n], 64);
        a->roots[a->n] = h;
        a->tids[a->n++] = tid;
    }
    return TRUE;
}

// 返回 true 表示 60 秒内已失败过，直接跳过
static bool HookFailedRecently(DWORD pid, DWORD tid) {
    DWORD now = GetTickCount();
    for (int i = 0; i < g_failN; ++i) {
        if (g_fails[i].pid == pid && g_fails[i].tid == tid) {
            if (now - g_fails[i].tick < 60000) return true;
            g_fails[i].tick = now;
            return false;
        }
    }
    if (g_failN < 48) g_fails[g_failN++] = { pid, tid, now };
    return false;
}

static bool AlreadyHooked(DWORD pid, DWORD tid) {
    for (int i = 0; i < g_hookCount; ++i)
        if (g_hooks[i].pid == pid && g_hooks[i].tid == tid) return true;
    return false;
}

// 给单个线程装 WH_GETMESSAGE 钩子。抽出来是因为"该挂哪个线程"有三个来源：
// 顶层窗口线程、子窗口线程、真正的键盘焦点线程（见 HookFocusThread）。
// 钩子过程只在该线程真正调用 GetMessage/PeekMessage 时才执行，挂错线程
// 没有副作用，最坏情况只是多重试一次 TSF 初始化。
static bool HookThread(DWORD pid, DWORD tid, const char* app, const char* why) {
    if (!g_enabled || !g_hDll || !pid || !tid) return false;
    if (AlreadyHooked(pid, tid)) return false;
    if (HookFailedRecently(pid, tid)) return false;
    if (g_hookCount >= MAX_HOOKS) { Log("hook table full"); return false; }

    // 单进程上限：浏览器有上百个线程，全挂会拖慢甚至拖崩它。
    // 8 个足够覆盖"主窗口 + 编辑区 island + 一两个辅助线程"。
    int mine = 0;
    for (int i = 0; i < g_hookCount; ++i) if (g_hooks[i].pid == pid) ++mine;
    if (mine >= 8) return false;

    HHOOK hk = SetWindowsHookExW(WH_GETMESSAGE,
                                 (HOOKPROC)GetProcAddress(g_hDll, "TypeStatHookProc"),
                                 g_hDll, tid);
    if (!hk) {
        Log("hook tid=%lu app=%s why=%s FAILED err=%lu",
            (unsigned long)tid, app ? app : "?", why, GetLastError());
        return false;
    }
    g_hooks[g_hookCount++] = { pid, tid, hk };
    PostThreadMessageW(tid, WM_NULL, 0, 0);   // 叫醒阻塞在 GetMessage 的线程
    Log("hook tid=%lu app=%s why=%s total=%d", (unsigned long)tid, app ? app : "?", why, g_hookCount);
    return true;
}

// WinUI 3 / UWP 的文本输入站点不一定在"拥有可见顶层窗口"的线程上：
// 真机日志里 notepad.exe 的窗口线程 init ok，但 GetFocus 连续 41 次为空、
// 一条 WM_KEYDOWN 都没有——输入根本不经过那条线程。这里对只有单个窗口
// 线程的进程补挂最多 3 个线程，让输入线程也能被接管。钩子过程只在该线程
// 真正调用 GetMessage 时才执行，挂错线程没有副作用（最多多重试一次初始化）。
static void HookExtraThreads(DWORD pid, const char* app) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te; te.dwSize = sizeof(te);
    int extra = 0;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            if (HookThread(pid, te.th32ThreadID, app, "extra")) {
                if (++extra >= 3) break;
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    if (extra)
        Log("pid=%lu app=%s hooked %d extra thread(s)", (unsigned long)pid, app ? app : "?", extra);
}

// 前台窗口的线程**不一定**是打字发生的线程。
// Windows 11 的新版记事本（Microsoft.WindowsNotepad 11.x，WinUI 3）把编辑区
// 放在独立的 ContentIsland 线程上，主窗口线程的 TSF 里 dm 是有的，但
// GetFocus 恒为 S_FALSE——真机日志就是这一行：
//   init ok app=notepad.exe cls=Notepad dm=1
//   attach miss app=notepad.exe why=init hr=0x00000001
//   attach fail ... after 101 tries
// 而同一台机器上挂在 RichEditD2DPT 线程的实例一次就 attach ok。
// GetGUIThreadInfo 能问出"这个前台线程此刻真正持有键盘焦点的 HWND"，
// 那个 HWND 的线程才是输入线程，直接挂它，不用再猜。
static void HookFocusThread(HWND fg, DWORD pid, const char* app) {
    if (!fg || !pid) return;
    DWORD fgTid = GetWindowThreadProcessId(fg, nullptr);
    if (!fgTid) return;

    GUITHREADINFO gi = {};
    gi.cbSize = sizeof(gi);
    if (!GetGUIThreadInfo(fgTid, &gi) || !gi.hwndFocus) return;

    DWORD fpid = 0;
    DWORD ftid = GetWindowThreadProcessId(gi.hwndFocus, &fpid);
    if (fpid != pid || !ftid || ftid == fgTid) return;   // 焦点就在窗口线程上，无需补

    char cls[64] = "-";
    GetClassNameA(gi.hwndFocus, cls, 64);
    if (HookThread(pid, ftid, app, "focus"))
        Log("focus hwnd cls=%s tid=%lu (fg tid=%lu) app=%s", cls, (unsigned long)ftid,
            (unsigned long)fgTid, app ? app : "?");
}

static void HookPid(DWORD pid, const char* app) {
    if (!g_enabled || !g_hDll) return;

    int mine = 0;
    for (int i = 0; i < g_hookCount; ++i)
        if (g_hooks[i].pid == pid) ++mine;
    if (mine >= 8) return;

    TidAcc acc;
    acc.pid = pid; acc.n = 0;
    EnumWindows(CollectTidProc, (LPARAM)&acc);
    if (acc.n == 0) { Log("pid=%lu app=%s 暂无窗口线程，等待下次前台事件", (unsigned long)pid, app ? app : "?"); return; }

    // 顶层窗口线程很少的进程：编辑区很可能是**子窗口**，且和主窗口不在同一线程
    // （Windows 11 新版记事本正是如此）。把子窗口线程也收进来。
    // 顶层窗口多的进程（浏览器、IDE）不走这条路，避免挂上几十个线程。
    int roots = acc.n;
    if (roots < 3)
        for (int i = 0; i < roots; ++i)
            EnumChildWindows(acc.roots[i], CollectChildTidProc, (LPARAM)&acc);

    int installed = 0;
    for (int i = 0; i < acc.n; ++i)
        if (HookThread(pid, acc.tids[i], app, "win")) installed++;

    // 真正的键盘焦点线程：WinUI 3 的 ContentIsland 编辑区可能既没有顶层窗口、
    // 也不在子窗口树里，只有 GetGUIThreadInfo 能问出来。
    HWND fg = GetForegroundWindow();
    if (fg) {
        DWORD fpid = 0;
        GetWindowThreadProcessId(fg, &fpid);
        if (fpid == pid) HookFocusThread(fg, pid, app);
    }

    if (installed) {
        char clsA[64] = "-";
        if (acc.n > 0) WideCharToMultiByte(CP_ACP, 0, acc.cls[0], -1, clsA, 64, nullptr, nullptr);
        Log("pid=%lu app=%s hooked %d new thread(s), total=%d cls=%s",
            (unsigned long)pid, app ? app : "?", installed, g_hookCount, clsA);
        // 单窗口线程的进程（记事本、计算器这类）很可能是 WinUI 3 应用，
        // 输入线程不在窗口线程上，补挂几个线程兜底。
        if (roots == 1) HookExtraThreads(pid, app);
    }
}

static void UnhookAll() {
    for (int i = 0; i < g_hookCount; ++i) {
        if (g_hooks[i].hook) UnhookWindowsHookEx(g_hooks[i].hook);
        g_hooks[i].hook = nullptr;
    }
    Log("unhooked %d thread(s)", g_hookCount);
    g_hookCount = 0;
}

// 目标进程退出后 HHOOK 仍然占着表项；定期清掉，避免长时间运行后钩子表满。
static void PruneHooks() {
    int w = 0, dropped = 0;
    for (int i = 0; i < g_hookCount; ++i) {
        bool dead = false;
        HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, g_hooks[i].pid);
        if (p) {
            if (WaitForSingleObject(p, 0) == WAIT_OBJECT_0) dead = true;
            CloseHandle(p);
        }
        if (dead) {
            if (g_hooks[i].hook) UnhookWindowsHookEx(g_hooks[i].hook);
            ++dropped;
        } else {
            g_hooks[w++] = g_hooks[i];
        }
    }
    if (dropped) {
        g_hookCount = w;
        Log("pruned %d dead hook(s), %d left", dropped, g_hookCount);
    }
}

// 设置页改了白名单后：重读配置，把新加入的应用补挂上（移除的靠共享内存即时生效）
static BOOL CALLBACK RescanProc(HWND h, LPARAM) {
    if (!IsWindowVisible(h)) return TRUE;
    if (GetAncestor(h, GA_ROOT) != h) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!pid) return TRUE;
    char app[64];
    if (!ExeNameOf(pid, app, sizeof(app)) || !*app) return TRUE;
    if (ShouldHook(app)) HookPid(pid, app);
    return TRUE;
}

static void ReloadConfig() {
    int before = g_wlN;
    LoadConfig();
    PublishShared();
    TraySetTip();
    Log("config reload: %d -> %d entries, newapp=%d", before, g_wlN, (int)g_newApp);
    EnumWindows(RescanProc, 0);
}

// ---------- 聚合服务 ----------
static void StartServer() {
    wchar_t exe[MAX_PATH];
    swprintf_s(exe, MAX_PATH, L"%s\\TypeStatServer.exe", g_dir);
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
        Log("server exe not found, stats API disabled");
        return;
    }
    wchar_t cmd[MAX_PATH + 64];
    swprintf_s(cmd, MAX_PATH + 64, L"\"%s\" --parent %lu", exe, (unsigned long)GetCurrentProcessId());
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                       nullptr, g_dir, &si, &g_srv)) {
        Log("server started pid=%lu", (unsigned long)g_srv.dwProcessId);
    } else {
        Log("server start failed err=%lu", GetLastError());
    }
}

// 服务端守护：正常情况下 g_srv 一直活着；一旦退出（被杀、数据库异常、
// 上次更新残留的 already running 竞态），10 秒退避后重新拉起一次。
static DWORD g_lastSrvTry = 0;
static void EnsureServer() {
    if (g_srv.hProcess) {
        if (WaitForSingleObject(g_srv.hProcess, 0) != WAIT_OBJECT_0) return;   // 还活着
        DWORD code = 0;
        GetExitCodeProcess(g_srv.hProcess, &code);
        CloseHandle(g_srv.hProcess);
        if (g_srv.hThread) CloseHandle(g_srv.hThread);
        g_srv.hProcess = nullptr;
        g_srv.hThread = nullptr;
        Log("server exited code=%lu, scheduling restart", (unsigned long)code);
    }
    DWORD now = GetTickCount();
    if (g_lastSrvTry && now - g_lastSrvTry < 10000) return;
    g_lastSrvTry = now;
    StartServer();
}

static void StopServer() {
    // 让服务端尽快退出；若它不在，父进程句柄失效也会让它自己退
    HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, TS_SERVER_STOP);
    if (ev) { SetEvent(ev); CloseHandle(ev); }
    if (g_srv.hProcess) {
        WaitForSingleObject(g_srv.hProcess, 1500);
        CloseHandle(g_srv.hProcess);
        CloseHandle(g_srv.hThread);
        g_srv.hProcess = nullptr;
        g_srv.hThread = nullptr;
    }
}

// ---------- 托盘 ----------
static bool TrayPausedNow() {
    return g_shared && g_shared->paused != 0;
}

static void BuildTrayTip() {
    // 暂停状态只读共享内存（服务端 SetPaused 同步写入），状态栏与托盘双处可见
    if (TrayPausedNow()) {
        wcscpy_s(g_trayTip, L"TypeStat · 已暂停");
        return;
    }
    const wchar_t* mode = L"仅名单模式";
    if (g_newApp == NA_AUTO) mode = L"自动统计所有应用";
    else if (g_newApp == NA_NOTIFY) mode = L"新应用会提醒";
    swprintf_s(g_trayTip, L"TypeStat · %s", mode);
}

// 托盘图标：资源 ID 1（src/app.rc）。按通知区域实际尺寸取图（100%=16，200%=32），
// 直接取 SM_CXSMICON 避免系统二次缩放；资源缺失时退回系统默认图标。
static HICON TrayIcon() {
    static HICON s_ico = nullptr;
    if (s_ico) return s_ico;
    int cx = GetSystemMetrics(SM_CXSMICON), cy = GetSystemMetrics(SM_CYSMICON);
    HICON h = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1),
                                IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR);
    if (!h) h = LoadIconW(nullptr, (LPCWSTR)IDI_APPLICATION);
    s_ico = h;
    return h;
}

static void TrayAdd() {
    BuildTrayTip();
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_wnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon = TrayIcon();
    wcscpy_s(nid.szTip, g_trayTip);
    g_trayOk = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    if (g_trayOk) {
        wcscpy_s(g_lastSentTip, g_trayTip);
        KillTimer(g_wnd, TIMER_TRAY);
        Log("tray icon added");
    } else {
        g_lastSentTip[0] = 0;
        // 登录自启常常早于 explorer 的托盘就绪，NIM_ADD 会失败：定时重试直到成功
        SetTimer(g_wnd, TIMER_TRAY, 2000, nullptr);
        Log("tray add failed, retry in 2s");
    }
}

static void TraySetTip() {
    if (!g_trayOk) return;
    BuildTrayTip();
    if (wcscmp(g_lastSentTip, g_trayTip) == 0) return;
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_wnd;
    nid.uID = 1;
    nid.uFlags = NIF_TIP;
    wcscpy_s(nid.szTip, g_trayTip);
    if (Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        wcscpy_s(g_lastSentTip, g_trayTip);
        Log("tray tip updated: paused=%d newapp=%d wl=%d", TrayPausedNow() ? 1 : 0, g_newApp, (int)g_wlN);
    }
}

static void TrayBalloon(const wchar_t* title, const wchar_t* text) {
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_wnd;
    nid.uID = 1;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_USER | NIIF_RESPECT_QUIET_TIME;
    wcsncpy_s(nid.szInfoTitle, title, _TRUNCATE);
    wcsncpy_s(nid.szInfo, text, _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

static bool PromptedBefore(const char* app) {
    for (int i = 0; i < g_promptedN; ++i) if (_stricmp(g_prompted[i], app) == 0) return true;
    return false;
}

// 系统外壳类进程：既不是用户真正打字的宿主，弹"未启用统计"只会变成噪音
// （点一下桌面就提示一次 shellExperienceHost，体验很差）。这里只做"不提示"，
// 不影响用户手动把它们加进白名单。
static const char* kShellNoise[] = {
    "explorer.exe", "shellexperiencehost.exe", "startmenuexperiencehost.exe",
    "searchhost.exe", "searchapp.exe", "textinputhost.exe", "ctfmon.exe",
    "taskhostw.exe", "sihost.exe", "conhost.exe", "dwm.exe", "lockapp.exe",
    "applicationframehost.exe", "backgroundtaskhost.exe", "runtimebroker.exe",
    "shelldllhost.exe", "shellexperiencehostapp.exe",
};

static bool IsShellNoise(const char* app) {
    for (const char* n : kShellNoise)
        if (_stricmp(app, n) == 0) return true;
    return false;
}

static void HandleForeground(HWND hwnd) {
    if (!hwnd) return;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid || pid == GetCurrentProcessId()) return;

    // 窗口没变、但**焦点在窗口内部换了线程**（主窗口 → 编辑区 island）时，
    // 也必须重新处理：这正是新版记事本从"零统计"变成"能统计"的那一步。
    // 所以去重键是「前台窗口 + 焦点窗口」，不再是窗口一个维度。
    DWORD fgTid = GetWindowThreadProcessId(hwnd, nullptr);
    GUITHREADINFO gi = {};
    gi.cbSize = sizeof(gi);
    HWND focus = (fgTid && GetGUIThreadInfo(fgTid, &gi)) ? gi.hwndFocus : nullptr;

    static HWND lastFg = nullptr;
    static HWND lastFocus = nullptr;
    static DWORD lastTick = 0;
    DWORD now = GetTickCount();
    if (hwnd == lastFg && focus == lastFocus && now - lastTick < 800) return;
    lastFg = hwnd;
    lastFocus = focus;
    lastTick = now;

    char app[64];
    if (!ExeNameOf(pid, app, sizeof(app)) || !*app) return;

    // 自己的进程不参与统计，也不弹"未启用"气泡：
    // UI 是从托盘点出来的，前台会短暂变成 TypeStatUI.exe，不拦住就会自己提示自己。
    if (_strnicmp(app, "typestat", 8) == 0) return;
    if (IsShellNoise(app)) return;

    if (strcmp(app, g_curApp) != 0) {
        strncpy_s(g_curApp, app, _TRUNCATE);
        Log("fg app=%s hook=%d", app, ShouldHook(app) ? 1 : 0);
    }

    if (ShouldHook(app)) {
        HookPid(pid, app);
        HookFocusThread(hwnd, pid, app);
        if (g_newApp == NA_AUTO) return;   // 自动模式不打扰
        return;
    }

    strncpy_s(g_lastUnknown, app, _TRUNCATE);

    // 名单外：只有"提醒"模式弹气泡，且每个应用每次运行只提示一次
    if (g_newApp == NA_NOTIFY && !PromptedBefore(app) && g_promptedN < 32) {
        strncpy_s(g_prompted[g_promptedN++], sizeof(g_prompted[0]), app, sizeof(g_prompted[0]) - 1);
        strncpy_s(g_balloonApp, sizeof(g_balloonApp), app, _TRUNCATE);
        wchar_t msg[256];
        swprintf_s(msg, L"「%S」未启用统计，点击此提示添加到白名单", app);
        TrayBalloon(L"TypeStat", msg);
        Log("prompt for non-whitelisted: %s", app);
    }
}

// ---------- 统计聚合 ----------
struct Agg {
    char app[16];
    unsigned commit, passthru, bulk, cancel, pwd, noop, init, events;
};

static int ReadEvents(Agg* out, int maxOut, unsigned long long* totalRecords, unsigned long long* fileBytes) {
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\%s", g_dataDir, TS_EVENT_NAME);
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    *totalRecords = 0; *fileBytes = 0; 
    if (h == INVALID_HANDLE_VALUE) return 0;

    LARGE_INTEGER sz; GetFileSizeEx(h, &sz); *fileBytes = (unsigned long long)sz.QuadPart;

    int n = 0;
    TsEvent e;
    DWORD got = 0;
    while (ReadFile(h, &e, sizeof(e), &got, nullptr) && got == sizeof(e)) {
        if (e.magic != TS_MAGIC) continue;
        (*totalRecords)++;
        int idx = -1;
        for (int i = 0; i < n; ++i) if (strncmp(out[i].app, e.app, 15) == 0) { idx = i; break; }
        if (idx < 0) {
            if (n >= maxOut) continue;
            idx = n++;
            memset(&out[idx], 0, sizeof(out[idx]));
            strncpy_s(out[idx].app, sizeof(out[idx].app), e.app, 15);
        }
        Agg& a = out[idx];
        a.events++;
        switch (e.kind) {
        case TK_COMMIT:   a.commit   += e.chars; break;
        case TK_PASSTHRU: a.passthru += e.chars; break;
        case TK_BULK:     a.bulk     += e.chars; break;
        case TK_CANCEL:   a.cancel++;            break;
        case TK_PWD_SKIP: a.pwd++;               break;
        case TK_NOOP:     a.noop++;              break;
        case TK_INIT:     a.init++;              break;
        default: break;
        }
    }
    CloseHandle(h);
    return n;
}

static void PrintStats(bool reset) {
    Agg aggs[32];
    unsigned long long recs = 0, bytes = 0;
    int n = ReadEvents(aggs, 32, &recs, &bytes);

    unsigned long long tc = 0, tp = 0, tb = 0, tcan = 0, tpwd = 0, tnoop = 0, tinit = 0;
    for (int i = 0; i < n; ++i) {
        tc += aggs[i].commit; tp += aggs[i].passthru; tb += aggs[i].bulk;
        tcan += aggs[i].cancel; tpwd += aggs[i].pwd; tnoop += aggs[i].noop; tinit += aggs[i].init;
    }
    printf("{\"records\":%llu,\"bytes\":%llu,\"totals\":{\"chars\":%llu,\"commit\":%llu,\"passthru\":%llu,"
           "\"bulk\":%llu,\"cancel\":%llu,\"pwd_skip\":%llu,\"noop\":%llu,\"init\":%llu},\"apps\":[",
           recs, bytes, tc + tp, tc, tp, tb, tcan, tpwd, tnoop, tinit);
    for (int i = 0; i < n; ++i) {
        printf("%s{\"app\":\"%s\",\"chars\":%u,\"commit\":%u,\"passthru\":%u,\"bulk\":%u,\"cancel\":%u,"
               "\"pwd_skip\":%u,\"noop\":%u,\"init\":%u}",
               i ? "," : "", aggs[i].app, aggs[i].commit + aggs[i].passthru,
               aggs[i].commit, aggs[i].passthru, aggs[i].bulk,
               aggs[i].cancel, aggs[i].pwd, aggs[i].noop, aggs[i].init);
    }
    printf("]}\n");
    fflush(stdout);

    if (reset) {
        // 数据库由服务端持有：优先让服务端一起清掉，避免"文件清了、库还在"
        wchar_t srv[MAX_PATH];
        swprintf_s(srv, MAX_PATH, L"%s\\TypeStatServer.exe", g_dir);
        if (GetFileAttributesW(srv) != INVALID_FILE_ATTRIBUTES) {
            wchar_t cmd[MAX_PATH + 32];
            swprintf_s(cmd, MAX_PATH + 32, L"\"%s\" --reset", srv);
            STARTUPINFOW si = {}; si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi = {};
            if (CreateProcessW(srv, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                               nullptr, g_dir, &si, &pi)) {
                WaitForSingleObject(pi.hProcess, 4000);
                CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
            }
        }
        wchar_t path[MAX_PATH];
        swprintf_s(path, MAX_PATH, L"%s\\%s", g_dataDir, TS_EVENT_NAME);
        // 必须允许共享：DLL 正持有 FILE_APPEND_DATA 句柄
        HANDLE h = CreateFileW(path, GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) { SetEndOfFile(h); CloseHandle(h); }
    }
}

// ---------- 窗口过程 ----------
// ---------- 第 6 轮：托盘经本机 API 添加白名单（复用服务端校验） ----------
// 与 TypeStatServer.cpp CleanExe 同规则：转小写、1..31 字符、必须含点、仅 [a-z0-9._-]。
static bool ValidWlName(const char* raw, char* out, size_t cch) {
    if (!raw || !*raw || !out || cch < 4) return false;
    size_t n = strlen(raw);
    if (n > 31) return false;
    bool hasDot = false;
    char tmp[96] = {0};
    for (size_t i = 0; i < n; ++i) {
        char c = raw[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-';
        if (!ok) return false;
        if (c == '.') hasDot = true;
        tmp[i] = c;
    }
    if (!hasDot) return false;
    strncpy_s(out, cch, tmp, _TRUNCATE);
    return true;
}

static bool ReadServerInfo(int& port, std::string& token) {
    wchar_t path[MAX_PATH];
    swprintf_s(path, MAX_PATH, L"%s\\%s", g_dataDir, TS_SERVER_JSON);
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
    const JVal* tk = v.get("token");
    if (!p || p->t != JVal::NUM) return false;
    port = (int)p->asInt();
    token = (tk && tk->t == JVal::STR) ? tk->str : "";
    return port > 0 && port < 65536;
}

// 只访问 127.0.0.1；返回 false 时 err 为简短中文（用于气泡反馈）
static bool ApiWhitelistAdd(const char* name, std::wstring& err) {
    int port = 0;
    std::string token;
    if (!ReadServerInfo(port, token)) {
        err = L"统计服务未运行";
        return false;
    }
    HINTERNET ses = WinHttpOpen(L"TypeStatLoader", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) { err = L"无法初始化本机连接"; return false; }
    WinHttpSetTimeouts(ses, 600, 600, 600, 1200);
    bool ok = false;
    HINTERNET con = WinHttpConnect(ses, L"127.0.0.1", (INTERNET_PORT)port, 0);
    if (con) {
        HINTERNET req = WinHttpOpenRequest(con, L"POST", L"/api/settings/whitelist", nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
        if (req) {
            std::wstring hdrs = L"X-TypeStat-Token: ";
            hdrs.append(token.begin(), token.end());
            hdrs += L"\r\nContent-Type: application/json\r\n";
            std::string body = std::string("{\"add\":\"") + name + "\"}";
            if (WinHttpSendRequest(req, hdrs.c_str(), (DWORD)-1L,
                                   (LPVOID)body.data(), (DWORD)body.size(),
                                   (DWORD)body.size(), 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                std::string out;
                for (;;) {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(req, &avail)) break;
                    if (!avail) break;
                    std::string chunk(avail, '\0');
                    DWORD got = 0;
                    if (!WinHttpReadData(req, &chunk[0], avail, &got)) break;
                    chunk.resize(got);
                    out += chunk;
                    if (out.size() > (1u << 18)) break;
                }
                JVal v;
                if (ParseJson(out, v)) {
                    const JVal* o = v.get("ok");
                    if (o && o->t == JVal::BOOL && o->b) {
                        ok = true;
                    } else {
                        const JVal* e = v.get("error");
                        std::wstring we = e ? e->asW() : L"";
                        if (we == L"invalid name") err = L"进程名不合法";
                        else if (we == L"whitelist full") err = L"白名单已满（最多 32 个）";
                        else if (we == L"write config failed") err = L"写入配置失败";
                        else if (we.find(L"token") != std::wstring::npos) err = L"服务令牌校验失败";
                        else err = we.empty() ? L"添加失败" : we;
                    }
                } else {
                    err = L"服务响应异常";
                }
            } else {
                err = L"统计服务未响应";
            }
            WinHttpCloseHandle(req);
        }
        WinHttpCloseHandle(con);
    } else {
        err = L"统计服务未运行";
    }
    WinHttpCloseHandle(ses);
    return ok;
}

// 托盘添加：校验 → 本机 API → 立即重载配置/共享名单/托盘提示 → 气泡反馈
static bool TrayAddApp(const char* raw, const wchar_t* source) {
    char norm[64] = {0};
    if (!ValidWlName(raw, norm, sizeof(norm))) {
        TrayBalloon(L"TypeStat", L"无法添加：进程名不符合白名单规则（含扩展名，最多 31 字符）");
        Log("tray add (%S): invalid name", source ? source : L"?");
        return false;
    }
    if (IsWhitelisted(norm)) {
        Log("tray add (%S): %s already whitelisted", source ? source : L"?", norm);
        return true;
    }
    std::wstring err;
    if (!ApiWhitelistAdd(norm, err)) {
        wchar_t msg[192];
        swprintf_s(msg, L"添加失败：%s", err.c_str());
        TrayBalloon(L"TypeStat", msg);
        Log("tray add (%S) failed: %s", source ? source : L"?", norm);
        return false;
    }
    ReloadConfig();       // 白名单、共享名单、菜单判断立即生效
    wchar_t msg[160];
    swprintf_s(msg, L"已添加「%S」，立即生效", norm);
    TrayBalloon(L"TypeStat", msg);
    Log("tray add (%S): %s", source ? source : L"?", norm);
    return true;
}

// 拉起独立的 UI 进程（S9：原生 Win32，独立进程，只走 HTTP API）。
// 单实例由 UI 自己用互斥体保证：第二次启动会把已有窗口提到前台。
static void LaunchUI() {
    wchar_t exe[MAX_PATH];
    swprintf_s(exe, MAX_PATH, L"%s\\TypeStatUI.exe", g_dir);
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
        TrayBalloon(L"TypeStat", L"统计界面组件 TypeStatUI.exe 缺失");
        Log("ui exe not found");
        return;
    }
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(exe, nullptr, nullptr, nullptr, FALSE, 0, nullptr, g_dir, &si, &pi)) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    } else {
        Log("ui launch failed err=%lu", GetLastError());
    }
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    // explorer 重启后会广播 TaskbarCreated：托盘图标需要重新注册，否则永久消失
    if (g_taskbarMsg && msg == g_taskbarMsg) {
        g_trayOk = false;
        TrayAdd();
        return 0;
    }
    switch (msg) {
    case WM_TRAY:
        if (LOWORD(lp) == NIN_BALLOONUSERCLICK) {
            // 只处理"点击提醒气泡"：加入该气泡对应的应用（而非后来变化的最近未知应用）
            char app[64] = {0};
            strncpy_s(app, g_balloonApp, _TRUNCATE);
            g_balloonApp[0] = 0;
            if (*app && !IsWhitelisted(app)) {
                TrayAddApp(app, L"balloon");
            }
        } else if (LOWORD(lp) == WM_LBUTTONUP) {
            LaunchUI();          // 左键：打开/唤出统计窗口（UI 单实例负责前置）
        } else if (LOWORD(lp) == WM_RBUTTONUP) {
            // 先捕获当前前台进程名（只取进程名，不读窗口标题）；菜单弹出后前台会变成 loader
            char fgApp[64] = {0};
            bool canAdd = false;
            HWND fg = GetForegroundWindow();
            DWORD fgPid = 0;
            if (fg) GetWindowThreadProcessId(fg, &fgPid);
            if (fgPid && fgPid != GetCurrentProcessId() &&
                ExeNameOf(fgPid, fgApp, sizeof(fgApp)) && *fgApp) {
                char norm[64] = {0};
                if (ValidWlName(fgApp, norm, sizeof(norm)) &&
                    !IsWhitelisted(norm) && !IsShellNoise(norm) &&
                    _strnicmp(norm, "typestat", 8) != 0) {
                    strncpy_s(fgApp, sizeof(fgApp), norm, _TRUNCATE);
                    canAdd = true;
                }
            }
            Log("tray menu: fg=%s canAdd=%d", fgApp[0] ? fgApp : "-", canAdd ? 1 : 0);
            HMENU m = CreatePopupMenu();
            if (canAdd) AppendMenuW(m, MF_STRING, 1, L"添加当前应用到白名单");
            AppendMenuW(m, MF_STRING, 2, L"查看统计");
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(m, MF_STRING, 3, L"退出");
            POINT pt; GetCursorPos(&pt);
            SetForegroundWindow(h);
            int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
            PostMessageW(h, WM_NULL, 0, 0);   // 让菜单正确收起（MS 推荐）
            DestroyMenu(m);
            if (cmd == 1 && canAdd) {
                TrayAddApp(fgApp, L"menu");
            } else if (cmd == 2) {
                LaunchUI();
            } else if (cmd == 3) {
                PostMessageW(h, WM_CLOSE, 0, 0);
            }
        }
        return 0;

    case WM_TIMER:
        if (wp == TIMER_TRAY) {
            if (!g_trayOk) TrayAdd();
            else KillTimer(h, TIMER_TRAY);
            return 0;
        }
        if (wp == TIMER_POLL) {
            if (g_evtStop && WaitForSingleObject(g_evtStop, 0) == WAIT_OBJECT_0) {
                Log("stop event signaled, exiting");
                DestroyWindow(h);
                return 0;
            }
            if (g_evtReload && WaitForSingleObject(g_evtReload, 0) == WAIT_OBJECT_0) {
                ReloadConfig();
            }
            // 暂停/恢复由服务端写入共享内存，托盘提示最迟 300ms 内同步
            static bool lastPaused = false;
            bool nowPaused = TrayPausedNow();
            if (nowPaused != lastPaused) {
                lastPaused = nowPaused;
                TraySetTip();
            }
            static int pollTick = 0;
            if (++pollTick >= 10) {          // 约 3 秒一次
                pollTick = 0;
                PruneHooks();
                EnsureServer();
            }
            HandleForeground(GetForegroundWindow());
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow(h);
        return 0;

    case WM_DESTROY:
        KillTimer(h, TIMER_POLL);
        KillTimer(h, TIMER_TRAY);
        UnhookAll();
        StopServer();
        if (g_evtStop) SetEvent(g_evtStop);
        NOTIFYICONDATAW nid = {};
        nid.cbSize = sizeof(nid); nid.hWnd = h; nid.uID = 1;
        BOOL trayDel = Shell_NotifyIconW(NIM_DELETE, &nid);
        g_trayOk = false;
        g_lastSentTip[0] = 0;
        Log("tray icon removed ok=%d", trayDel ? 1 : 0);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (_stricmp(argv[i], "-v") == 0 || _stricmp(argv[i], "--verbose") == 0) g_verbose = true;
    }

    wchar_t exe[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wchar_t* slash = wcsrchr(exe, L'\\');
    if (slash) { *slash = 0; wcscpy_s(g_dir, exe); } 

    // 数据目录固定用 %ProgramData%\TypeStat（DLL 与加载器必须一致）
    wchar_t dataDir[MAX_PATH];
    if (!TsDataDir(dataDir, MAX_PATH)) return 2;
    wcscpy_s(g_dataDir, dataDir);   // 事件文件在数据目录，与 DLL 写入位置保持一致

    for (int i = 1; i < argc; ++i) {
        if (_stricmp(argv[i], "--stats") == 0) {
            bool reset = false;
            for (int j = 1; j < argc; ++j) if (_stricmp(argv[j], "--reset") == 0) reset = true;
            PrintStats(reset);
            return 0;
        }
        if (_stricmp(argv[i], "--stop") == 0) {
            bool any = false;
            HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, TS_STOP_EVENT);
            if (ev) { SetEvent(ev); CloseHandle(ev); any = true; }
            HANDLE se = OpenEventW(EVENT_MODIFY_STATE, FALSE, TS_SERVER_STOP);
            if (se) { SetEvent(se); CloseHandle(se); any = true; }
            if (!any) { printf("{\"ok\":false,\"error\":\"not running\"}\n"); return 1; }
            printf("{\"ok\":true}\n");
            return 0;
        }
    }

    SetConsoleOutputCP(CP_UTF8);

    HANDLE inst = CreateMutexW(nullptr, FALSE, TS_INSTANCE);
    if (inst && GetLastError() == ERROR_ALREADY_EXISTS) {
        printf("{\"ok\":false,\"error\":\"already running\"}\n");
        return 0;
    }

    // 停止事件由加载器创建并复位（上一个实例可能留下置位状态）
    g_evtStop = CreateEventW(nullptr, TRUE, FALSE, TS_STOP_EVENT);
    if (g_evtStop) ResetEvent(g_evtStop);

    // 设置变更通知（服务端写完 config.ini 后置位）
    g_evtReload = CreateEventW(nullptr, FALSE, FALSE, TS_RELOAD_EVENT);
    if (g_evtReload) ResetEvent(g_evtReload);

    LoadConfig();
    CreateShared();
    PublishShared();

    swprintf_s(g_dll, MAX_PATH, L"%s\\TypeStatCore.dll", g_dir);
    // 更新刚替换完 DLL 时可能被杀软/索引器短暂占用，重试几次再放弃
    for (int attempt = 0; attempt < 4 && !g_hDll; ++attempt) {
        if (attempt) Sleep(800);
        g_hDll = LoadLibraryW(g_dll);
        if (!g_hDll) Log("LoadLibrary(%S) attempt %d failed err=%lu",
                         g_dll, attempt + 1, GetLastError());
    }
    if (!g_hDll) {
        printf("{\"ok\":false,\"error\":\"core dll load failed\"}\n");
        return 3;
    }

    g_inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = g_inst;
    wc.lpszClassName = L"TypeStatLoaderWnd";
    RegisterClassExW(&wc);
    // 必须是真实顶层窗口（不能是 HWND_MESSAGE），否则托盘气泡不显示
    g_wnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"TypeStat", WS_POPUP,
                            0, 0, 0, 0, nullptr, nullptr, g_inst, nullptr);
    if (!g_wnd) { Log("CreateWindow failed err=%lu", GetLastError()); return 4; }

    g_taskbarMsg = RegisterWindowMessageW(L"TaskbarCreated");
    TrayAdd();
    SetTimer(g_wnd, TIMER_POLL, 300, nullptr);

    // 前台窗口变化：EVENT_SYSTEM_FOREGROUND 是"窗口激活"级别，比轮询更及时
    SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                    [](HWINEVENTHOOK, DWORD, HWND hwnd, LONG, LONG, DWORD, DWORD) {
                        HandleForeground(hwnd);
                    }, 0, 0, WINEVENT_OUTOFCONTEXT);

    // 焦点变化：新版记事本（WinUI 3）的编辑区是**后来才建**的独立线程，
    // 前台窗口事件比它早，靠前台事件只能踩空。EVENT_OBJECT_FOCUS 在焦点
    // 真正落到编辑控件的那一刻通知，这时把它的线程挂上，一次就中。
    SetWinEventHook(EVENT_OBJECT_FOCUS, EVENT_OBJECT_FOCUS, nullptr,
                    [](HWINEVENTHOOK, DWORD, HWND hwnd, LONG idObject, LONG, DWORD, DWORD) {
                        if (!hwnd) return;
                        if (idObject != OBJID_CLIENT && idObject != OBJID_WINDOW) return;
                        DWORD pid = 0, tid = GetWindowThreadProcessId(hwnd, &pid);
                        if (!pid || !tid || pid == GetCurrentProcessId()) return;
                        // 只关心当前前台应用：开始菜单、任务栏、通知中心的焦点
                        // 变化极其频繁，没必要为它们反复 OpenProcess。
                        HWND fg = GetForegroundWindow();
                        if (fg) {
                            DWORD fpid = 0;
                            GetWindowThreadProcessId(fg, &fpid);
                            if (fpid != pid) return;
                        }
                        char app[64];
                        if (!ExeNameOf(pid, app, sizeof(app)) || !*app) return;
                        if (_strnicmp(app, "typestat", 8) == 0) return;
                        if (!ShouldHook(app)) return;
                        HookThread(pid, tid, app, "focus-ev");
                    }, 0, 0, WINEVENT_OUTOFCONTEXT);

    StartServer();
    Log("loader version %s", TS_LOADER_VER);
    Log("loader started, dll=%S, %d whitelist entries", g_dll, g_wlN);
    HandleForeground(GetForegroundWindow());

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_hDll) FreeLibrary(g_hDll);
    return 0;
}

// GUI 子系统入口：避免登录自启时闪出控制台窗口；命令行参数经由 __argc/__argv 透传。
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) { return main(__argc, __argv); }
