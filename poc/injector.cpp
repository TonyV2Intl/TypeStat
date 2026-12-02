// injector.cpp —— PoC 专用加载器
// 用 CreateRemoteThread + LoadLibraryW 把探针 DLL 送进目标进程。
// 这不是最终方案的加载器，只是为了把"能不能捕获"这个变量单独隔离出来。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string>

static bool EnableDebugPriv() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok))
        return false;
    TOKEN_PRIVILEGES tp = {};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValueW(nullptr, SE_DEBUG_NAME, &tp.Privileges[0].Luid) != 0;
    if (ok) ok = AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr) != 0;
    CloseHandle(tok);
    return ok;
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        wprintf(L"usage: injector.exe <pid> <absolute-path-to-dll>\n");
        return 2;
    }
    DWORD pid = (DWORD)wcstoul(argv[1], nullptr, 10);
    std::wstring dll = argv[2];

    EnableDebugPriv();

    HANDLE h = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                           PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                           FALSE, pid);
    if (!h) {
        wprintf(L"OpenProcess(%lu) failed: %lu\n", pid, GetLastError());
        return 3;
    }

    SIZE_T bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(h, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) { wprintf(L"VirtualAllocEx failed: %lu\n", GetLastError()); CloseHandle(h); return 4; }

    if (!WriteProcessMemory(h, remote, dll.c_str(), bytes, nullptr)) {
        wprintf(L"WriteProcessMemory failed: %lu\n", GetLastError()); CloseHandle(h); return 5;
    }

    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    auto loadLib = (LPTHREAD_START_ROUTINE)GetProcAddress(k32, "LoadLibraryW");
    if (!loadLib) { wprintf(L"GetProcAddress failed\n"); CloseHandle(h); return 6; }

    HANDLE t = CreateRemoteThread(h, nullptr, 0, loadLib, remote, 0, nullptr);
    if (!t) { wprintf(L"CreateRemoteThread failed: %lu\n", GetLastError()); CloseHandle(h); return 7; }

    WaitForSingleObject(t, 10000);
    DWORD ec = 0;
    GetExitCodeThread(t, &ec);
    wprintf(L"injected into pid=%lu, module base=0x%p (0 = LoadLibrary failed)\n", pid, (void*)(ULONG_PTR)ec);

    CloseHandle(t);
    VirtualFreeEx(h, remote, 0, MEM_RELEASE);
    CloseHandle(h);
    return ec ? 0 : 8;
}
