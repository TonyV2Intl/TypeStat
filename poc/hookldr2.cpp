// hookldr2.cpp —— 线程级钩子加载器：只 hook 指定进程的 UI 线程
//
// 与 hookldr.exe（全局钩子 dwThreadId=0）的区别：
//   全局钩子会把 DLL 送进"所有同桌面 GUI 进程"——实测包括 ctfmon.exe、
//   explorer.exe、sihost.exe、以及第三方远控。作用域完全不可控。
//   本版本按 PID 枚举该进程的全部线程，逐线程 SetWindowsHookEx，
//   作用域收敛到目标进程。
//
// 用法：
//   hookldr2.exe <dll绝对路径> <目标PID> [持续秒数]
//
// 编译：
//   zig c++ -target x86_64-windows-gnu -O2 -municode -o hookldr2.exe hookldr2.cpp

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>

typedef LRESULT (CALLBACK *HOOKPROC_EX)(int, WPARAM, LPARAM);

#define MAX_HOOKS 256
static HHOOK g_hooks[MAX_HOOKS];
static int   g_hookCount = 0;

static void HLog(const wchar_t* fmt, ...) {
    wchar_t buf[1024];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    wchar_t dir[MAX_PATH] = {0}, path[MAX_PATH] = {0};
    if (GetEnvironmentVariableW(L"ProgramData", dir, MAX_PATH) == 0) return;
    wcscat_s(dir, MAX_PATH, L"\\TypeStat");
    CreateDirectoryW(dir, nullptr);
    swprintf_s(path, MAX_PATH, L"%s\\hookldr2.log", dir);
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    int need = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
    if (need > 1) {
        char* u = (char*)_alloca((size_t)need);
        int got = WideCharToMultiByte(CP_UTF8, 0, buf, -1, u, need, nullptr, nullptr);
        if (got > 1) { u[got-1] = '\n'; DWORD w = 0; WriteFile(h, u, (DWORD)got, &w, nullptr); }
    }
    CloseHandle(h);
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        wprintf(L"用法: hookldr2.exe <dll绝对路径> <目标PID> [持续秒数]\n");
        return 1;
    }
    const wchar_t* dllPath = argv[1];
    DWORD pid = (DWORD)_wtoi(argv[2]);
    int secs = (argc > 3) ? _wtoi(argv[3]) : 60;
    if (secs <= 0) secs = 60;

    HMODULE hDll = LoadLibraryW(dllPath);
    if (!hDll) { HLog(L"ERR LoadLibrary=%lu", GetLastError()); return 2; }
    HOOKPROC_EX proc = (HOOKPROC_EX)GetProcAddress(hDll, "TypeStatHookProc");
    if (!proc) { HLog(L"ERR no export"); return 3; }

    // 枚举目标进程的全部线程
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) { HLog(L"ERR snapshot=%lu", GetLastError()); return 4; }

    THREADENTRY32 te; te.dwSize = sizeof(te);
    int total = 0, hooked = 0;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            total++;
            if (g_hookCount >= MAX_HOOKS) break;
            HHOOK h = SetWindowsHookExW(WH_GETMESSAGE, (HOOKPROC)proc, hDll, te.th32ThreadID);
            if (h) {
                g_hooks[g_hookCount++] = h;
                hooked++;
            } else {
                HLog(L"WARN hook tid=%lu err=%lu", te.th32ThreadID, GetLastError());
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);

    HLog(L"OK pid=%lu threads=%d hooked=%d duration=%ds", pid, total, hooked, secs);
    wprintf(L"pid=%lu threads=%d hooked=%d\n", pid, total, hooked);
    fflush(stdout);
    if (hooked == 0) { HLog(L"ERR 没有成功挂钩任何线程"); return 5; }

    DWORD t0 = GetTickCount();
    MSG msg;
    while ((GetTickCount() - t0) < (DWORD)secs * 1000) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(50);
    }

    for (int i = 0; i < g_hookCount; i++) UnhookWindowsHookEx(g_hooks[i]);
    HLog(L"OK unhooked %d", g_hookCount);
    wprintf(L"unhooked %d\n", g_hookCount);
    return 0;
}
