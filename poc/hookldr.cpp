// hookldr.cpp —— 正式加载路径的 PoC：用全局窗口钩子把统计 DLL 送进目标进程
//
// 与 injector.exe（CreateRemoteThread）的区别：
//   - 不申请目标进程句柄、不写对方内存、不建远程线程
//   - 只调用 SetWindowsHookEx(WH_GETMESSAGE, dwThreadId=0)，
//     由系统在目标进程下一次取消息时把 DLL 映射进去
//   - 这是"窗口钩子加载"，也正是 D3-c 选定的方式
//
// 编译：
//   zig c++ -target x86_64-windows-gnu -O2 -municode -o hookldr.exe hookldr.cpp
//
// 用法：
//   hookldr.exe <dll绝对路径> [持续秒数]
//
// 注意：全局钩子只能注入"同一位宽 + 同一桌面 + 完整性不高于自己"的进程。
//       x64 钩子无法进入 x86 进程（WOW64），这是硬限制。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

typedef LRESULT (CALLBACK *HOOKPROC_EX)(int, WPARAM, LPARAM);

// 独立日志：避免 stdout 重定向被父进程独占
static void HLog(const wchar_t* fmt, ...) {
    wchar_t buf[1024];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    wchar_t dir[MAX_PATH] = {0}, path[MAX_PATH] = {0};
    if (GetEnvironmentVariableW(L"ProgramData", dir, MAX_PATH) == 0) return;
    wcscat_s(dir, MAX_PATH, L"\\TypeStat");
    CreateDirectoryW(dir, nullptr);
    swprintf_s(path, MAX_PATH, L"%s\\hookldr.log", dir);
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    int need = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
    if (need > 1) {
        char* u = (char*)_alloca((size_t)need);
        int got = WideCharToMultiByte(CP_UTF8, 0, buf, -1, u, need, nullptr, nullptr);
        if (got > 1) { u[got-1] = L'\n'; DWORD w = 0; WriteFile(h, u, (DWORD)got, &w, nullptr); }
    }
    CloseHandle(h);
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        wprintf(L"用法: hookldr.exe <dll绝对路径> [持续秒数]\n");
        HLog(L"ERR 参数不足");
        return 1;
    }
    const wchar_t* dllPath = argv[1];
    int secs = (argc > 2) ? _wtoi(argv[2]) : 60;
    if (secs <= 0) secs = 60;

    // 钩子 DLL 必须已在磁盘上；LoadLibrary 只是为了拿导出地址和模块句柄
    HMODULE hDll = LoadLibraryW(dllPath);
    if (!hDll) {
        wprintf(L"LoadLibrary 失败: %s err=%lu\n", dllPath, GetLastError());
        HLog(L"ERR LoadLibrary=%lu", GetLastError());
        return 2;
    }
    HOOKPROC_EX proc = (HOOKPROC_EX)GetProcAddress(hDll, "TypeStatHookProc");
    if (!proc) {
        wprintf(L"找不到导出 TypeStatHookProc\n");
        HLog(L"ERR 找不到导出");
        return 3;
    }

    // dwThreadId = 0 -> 全局钩子，对所有同桌面进程生效
    HHOOK hook = SetWindowsHookExW(WH_GETMESSAGE, (HOOKPROC)proc, hDll, 0);
    if (!hook) {
        DWORD e = GetLastError();
        wprintf(L"SetWindowsHookEx 失败 err=%lu", e);
        if (e == 1428) wprintf(L" (ERR_REQUIRES_INTERACTIVE_WINDOWSTATION: 不在交互式窗口站)");
        if (e == 5)    wprintf(L" (ERROR_ACCESS_DENIED: 权限/完整性不足)");
        wprintf(L"\n");
        HLog(L"ERR SetWindowsHookEx=%lu", e);
        return 4;
    }

    wprintf(L"hook=0x%p dll=%s duration=%ds\n", (void*)hook, dllPath, secs);
    HLog(L"OK hook=0x%p pid=%lu duration=%ds", (void*)hook, GetCurrentProcessId(), secs);
    fflush(stdout);

    // 保持存活并泵消息：钩子由系统在目标进程侧调用，本进程只需不退出
    DWORD t0 = GetTickCount();
    MSG msg;
    while ((GetTickCount() - t0) < (DWORD)secs * 1000) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(50);
    }

    UnhookWindowsHookEx(hook);
    wprintf(L"hook removed\n");
    HLog(L"OK unhooked");
    fflush(stdout);
    return 0;
}
