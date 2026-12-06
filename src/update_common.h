// update_common.h —— UI 与 updater 共用的更新基础设施
//
// 只放两边都要用的东西：版本号比较、文件 SHA-256、按进程名探活、更新日志。
// 不涉及网络（网络在 UI 侧），也不依赖第三方库。
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincrypt.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <string>
#include <vector>

// ---------- 版本号 ----------
// 只认点分十进制（可带前缀 v、后缀 -beta 之类会被忽略）：
//   "v0.5.0" -> {0,5,0}；"1.2" -> {1,2,0}
inline bool TsParseVersion(const wchar_t* s, int out[3]) {
    if (!s) return false;
    out[0] = out[1] = out[2] = 0;
    while (*s == L' ' || *s == L'\t' || *s == L'v' || *s == L'V') ++s;
    int part = 0;
    bool any = false;
    while (*s && part < 3) {
        if (*s >= L'0' && *s <= L'9') {
            if (out[part] < 100000) out[part] = out[part] * 10 + (int)(*s - L'0');
            any = true;
            ++s;
        } else if (*s == L'.') {
            ++part;
            ++s;
        } else {
            break;
        }
    }
    return any;
}

// a > b 返回 1，相等 0，a < b 返回 -1；任一侧解析失败按相等处理。
inline int TsCompareVersion(const wchar_t* a, const wchar_t* b) {
    int va[3], vb[3];
    if (!TsParseVersion(a, va) || !TsParseVersion(b, vb)) return 0;
    for (int i = 0; i < 3; ++i) {
        if (va[i] > vb[i]) return 1;
        if (va[i] < vb[i]) return -1;
    }
    return 0;
}

// ---------- UTF-8 / UTF-16 ----------
inline std::wstring TsWiden(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

inline std::string TsNarrow(const std::wstring& s) {
    if (s.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string a((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &a[0], n, nullptr, nullptr);
    return a;
}

// ---------- 路径 ----------
inline std::wstring TsExeDir() {
    wchar_t path[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return std::wstring();
    wchar_t* slash = wcsrchr(path, L'\\');
    if (slash) *slash = 0;
    return std::wstring(path);
}

// %ProgramData%\TypeStat\<name>；目录不存在时创建
inline std::wstring TsDataFile(const wchar_t* name) {
    wchar_t base[MAX_PATH] = {0};
    DWORD n = GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH);
    if (!n || n >= MAX_PATH) n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (!n || n >= MAX_PATH) return std::wstring();
    std::wstring dir = std::wstring(base) + L"\\TypeStat";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\" + name;
}

// ---------- 日志 ----------
// 单行单次 WriteFile，进程间追加不会互相截断；超过 512KB 轮转一次。
inline void TsUpdateLog(const char* fmt, ...) {
    static CRITICAL_SECTION cs;
    static bool init = false;
    if (!init) { InitializeCriticalSection(&cs); init = true; }
    EnterCriticalSection(&cs);

    std::wstring path = TsDataFile(L"update.log");
    if (!path.empty()) {
        HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz;
            if (GetFileSizeEx(h, &sz) && sz.QuadPart > 512 * 1024) {
                CloseHandle(h);
                std::wstring old = path + L".old";
                MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
                h = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            }
        }
        if (h != INVALID_HANDLE_VALUE) {
            SYSTEMTIME st;
            GetLocalTime(&st);
            char head[64];
            int hn = sprintf_s(head, sizeof(head), "%04d-%02d-%02d %02d:%02d:%02d ",
                               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            char body[2048];
            va_list ap;
            va_start(ap, fmt);
            int bn = vsnprintf(body, sizeof(body), fmt, ap);
            va_end(ap);
            if (bn < 0) bn = 0;
            if (bn > (int)sizeof(body) - 1) bn = (int)sizeof(body) - 1;
            DWORD wrote = 0;
            WriteFile(h, head, (DWORD)hn, &wrote, nullptr);
            WriteFile(h, body, (DWORD)bn, &wrote, nullptr);
            WriteFile(h, "\r\n", 2, &wrote, nullptr);
            CloseHandle(h);
        }
    }
    LeaveCriticalSection(&cs);
}

// ---------- 进程探活 ----------
inline bool TsProcessRunning(const wchar_t* exeName) {
    if (!exeName || !*exeName) return false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) == 0) { found = true; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

// 结束指定名字的进程（更新兜底用；只按名字，调用方保证只用于自家进程）
inline int TsKillProcess(const wchar_t* exeName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    int n = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) != 0) continue;
            if (pe.th32ProcessID == GetCurrentProcessId()) continue;
            HANDLE p = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
            if (!p) continue;
            if (TerminateProcess(p, 1)) {
                WaitForSingleObject(p, 2000);
                ++n;
            }
            CloseHandle(p);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return n;
}

// ---------- SHA-256 ----------
// 返回小写十六进制；失败时 err 带可读原因。文件按 64KB 流式读取，内存占用恒定。
inline bool TsSha256File(const wchar_t* path, std::string& hex, std::string& err) {
    hex.clear();
    HCRYPTPROV prov = 0;
    HCRYPTHASH hash = 0;
    HANDLE file = INVALID_HANDLE_VALUE;
    bool ok = false;

    if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_AES,
                              CRYPT_VERIFYCONTEXT | CRYPT_SILENT)) {
        err = "无法初始化哈希组件";
        return false;
    }
    if (!CryptCreateHash(prov, CALG_SHA_256, 0, 0, &hash)) {
        err = "无法创建 SHA-256 上下文";
        goto done;
    }
    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        err = "无法打开安装包";
        goto done;
    }
    {
        std::vector<BYTE> buf(64 * 1024);
        for (;;) {
            DWORD got = 0;
            if (!ReadFile(file, buf.data(), (DWORD)buf.size(), &got, nullptr)) {
                err = "读取安装包失败";
                goto done;
            }
            if (!got) break;
            if (!CryptHashData(hash, buf.data(), got, 0)) {
                err = "哈希计算失败";
                goto done;
            }
        }
    }
    {
        BYTE digest[32];
        DWORD cb = sizeof(digest);
        if (!CryptGetHashParam(hash, HP_HASHVAL, digest, &cb, 0) || cb != sizeof(digest)) {
            err = "读取哈希结果失败";
            goto done;
        }
        static const char* kHex = "0123456789abcdef";
        hex.resize(64);
        for (int i = 0; i < 32; ++i) {
            hex[(size_t)i * 2]     = kHex[digest[i] >> 4];
            hex[(size_t)i * 2 + 1] = kHex[digest[i] & 0x0F];
        }
        ok = true;
    }

done:
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (hash) CryptDestroyHash(hash);
    if (prov) CryptReleaseContext(prov, 0);
    return ok;
}
