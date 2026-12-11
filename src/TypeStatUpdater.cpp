// TypeStatUpdater.cpp —— 独立替换器
//
// 职责单一：不联网、不做版本判断，只负责"安全地把新文件换上去"。
//   * UI 下载并校验完 zip 后启动本程序，随即退出；
//   * 本程序等待 Loader / Server / UI 退出（超时则强制结束）；
//   * 从 zip 的 payload/ 中取出 5 个二进制，解到 <安装目录>\<名字>.new；
//   * MoveFileEx 先重命名旧文件、再把新文件改名到位，失败逐项回滚；
//   * 清理备份与安装包，拉起新版 Loader 和 UI。
//
// 为什么可以替换正在被加载的 DLL：Windows 允许重命名已映射的映像文件
// （不允许删除）。旧 DLL 留在宿主进程里继续用旧代码，新进程加载新文件，
// 直至宿主重启——这是设计约束，不是失败。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>
#include "update_common.h"
#include "third_party/miniz/miniz.h"

#define TS_UPD_VER "0.5.14"

static const wchar_t* kPayload[] = {
    L"TypeStatLoader.exe",
    L"TypeStatServer.exe",
    L"TypeStatUI.exe",
    L"TypeStatCore.dll",
    L"TypeStatUpdater.exe",     // 自己也换：下次更新由新版负责
};
static const int kPayloadN = 5;

struct Options {
    std::wstring zip;
    std::wstring dir;
    bool restart = true;
    int waitSec = 25;
};

static void Fail(const wchar_t* msg) {
    TsUpdateLog("FATAL: %s", TsNarrow(msg).c_str());
    MessageBoxW(nullptr, msg, L"TypeStat 更新失败", MB_ICONERROR | MB_OK);
}

static bool FileExists(const std::wstring& p) {
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

static bool ReadWholeFile(const std::wstring& path, std::vector<unsigned char>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz;
    bool ok = false;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 128LL * 1024 * 1024) {
        out.resize((size_t)sz.QuadPart);
        DWORD got = 0, total = 0;
        ok = true;
        while (total < out.size()) {
            DWORD want = (DWORD)(out.size() - total);
            if (!ReadFile(h, out.data() + total, want, &got, nullptr) || got == 0) { ok = false; break; }
            total += got;
        }
    }
    CloseHandle(h);
    return ok;
}

static bool WriteWholeFile(const std::wstring& path, const void* data, size_t len) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const unsigned char* p = (const unsigned char*)data;
    size_t total = 0;
    bool ok = true;
    while (total < len) {
        DWORD wrote = 0;
        DWORD want = (DWORD)((len - total) > (1u << 20) ? (1u << 20) : (len - total));
        if (!WriteFile(h, p + total, want, &wrote, nullptr) || wrote == 0) { ok = false; break; }
        total += wrote;
    }
    if (ok) ok = FlushFileBuffers(h) != FALSE;
    CloseHandle(h);
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

// zip 内查找：优先 */payload/<name>，其次根目录 <name>。
// 包结构由 package.sh 固定，这里不猜任意路径，避免被构造包引到别处。
static int FindEntry(mz_zip_archive& zip, const wchar_t* name) {
    std::string want = TsNarrow(name);
    int fallback = -1;
    mz_uint n = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < n; ++i) {
        mz_zip_archive_file_stat st = {};
        if (!mz_zip_reader_file_stat(&zip, i, &st) || st.m_is_directory) continue;
        std::string fn = st.m_filename;
        size_t slash = fn.find_last_of('/');
        std::string base = (slash == std::string::npos) ? fn : fn.substr(slash + 1);
        if (_stricmp(base.c_str(), want.c_str()) != 0) continue;
        if (fn.find("/payload/") != std::string::npos) return (int)i;
        if (slash == std::string::npos) fallback = (int)i;
    }
    return fallback;
}

struct Replaced {
    std::wstring target;
    std::wstring backup;
    bool hadOld = false;
    bool done = false;
};

static void Rollback(std::vector<Replaced>& list) {
    for (size_t i = list.size(); i-- > 0;) {
        Replaced& r = list[i];
        if (!r.done) continue;
        DeleteFileW(r.target.c_str());                    // 新文件
        if (r.hadOld) MoveFileExW(r.backup.c_str(), r.target.c_str(), MOVEFILE_REPLACE_EXISTING);
        TsUpdateLog("rollback %s", TsNarrow(r.target).c_str());
        r.done = false;
    }
}

static bool WaitOldProcesses(int seconds) {
    static const wchar_t* kNames[] = {
        L"TypeStatUI.exe", L"TypeStatServer.exe", L"TypeStatLoader.exe"
    };
    DWORD deadline = GetTickCount() + (DWORD)seconds * 1000;
    for (;;) {
        bool any = false;
        for (const wchar_t* n : kNames) if (TsProcessRunning(n)) any = true;
        if (!any) return true;
        if ((int)(GetTickCount() - deadline) >= 0) break;
        Sleep(200);
    }
    // 兜底：更新期间强制结束自家进程，避免用户卡在"等待退出"
    for (const wchar_t* n : kNames) {
        int k = TsKillProcess(n);
        if (k) TsUpdateLog("force killed %s x%d", TsNarrow(n).c_str(), k);
    }
    for (const wchar_t* n : kNames)
        if (TsProcessRunning(n)) return false;
    return true;
}

static bool StartProcess(const std::wstring& exe, const std::wstring& dir, bool waitBriefly,
                         int showCmd = SW_HIDE) {
    if (!FileExists(exe)) {
        TsUpdateLog("restart skipped, missing %s", TsNarrow(exe).c_str());
        return false;
    }
    std::wstring cmd = L"\"" + exe + L"\"";
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = (WORD)showCmd;
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0,
                        nullptr, dir.c_str(), &si, &pi)) {
        TsUpdateLog("CreateProcess(%s) failed err=%lu", TsNarrow(exe).c_str(), GetLastError());
        return false;
    }
    TsUpdateLog("restarted %s pid=%lu", TsNarrow(exe).c_str(), pi.dwProcessId);
    if (waitBriefly) WaitForSingleObject(pi.hProcess, 300);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

static void ScheduleDelete(const std::wstring& path) {
    if (!FileExists(path)) return;
    if (DeleteFileW(path.c_str())) return;
    MoveFileExW(path.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
}

static bool IsUnderUpdateDir(const std::wstring& path) {
    wchar_t lower[MAX_PATH * 2] = {0};
    if (path.size() >= sizeof(lower) / sizeof(lower[0])) return false;
    wcscpy_s(lower, path.c_str());
    CharLowerW(lower);
    return wcsstr(lower, L"\\typestat\\update\\") != nullptr;
}

static int Run() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    Options o;
    o.dir = TsExeDir();
    for (int i = 1; argv && i < argc; ++i) {
        if (_wcsicmp(argv[i], L"--zip") == 0 && i + 1 < argc) o.zip = argv[++i];
        else if (_wcsicmp(argv[i], L"--dir") == 0 && i + 1 < argc) o.dir = argv[++i];
        else if (_wcsicmp(argv[i], L"--no-restart") == 0) o.restart = false;
        else if (_wcsicmp(argv[i], L"--wait") == 0 && i + 1 < argc) o.waitSec = _wtoi(argv[++i]);
    }
    if (argv) LocalFree(argv);

    if (o.waitSec < 5) o.waitSec = 5;
    if (o.waitSec > 120) o.waitSec = 120;
    while (!o.dir.empty() && (o.dir.back() == L'\\' || o.dir.back() == L'/')) o.dir.pop_back();

    TsUpdateLog("updater %s start: zip=%s dir=%s restart=%d", TS_UPD_VER,
                TsNarrow(o.zip).c_str(), TsNarrow(o.dir).c_str(), (int)o.restart);

    if (o.zip.empty() || o.dir.empty()) {
        Fail(L"更新参数不完整。\n\n请重新在设置页检查更新。");
        return 2;
    }
    if (!FileExists(o.zip)) {
        Fail(L"安装包不存在，可能已被清理。\n\n请重新下载。");
        return 3;
    }

    // 1) 等旧进程退出
    TsUpdateLog("waiting for old processes");
    if (!WaitOldProcesses(o.waitSec)) {
        Fail(L"旧进程没有退出，更新已取消。\n\n请手动退出 TypeStat 后重试。");
        if (o.restart) StartProcess(o.dir + L"\\TypeStatLoader.exe", o.dir, false);
        return 4;
    }
    TsUpdateLog("all old processes exited");

    // 2) 读 zip（整体读内存，绕开 miniz 的 ANSI 文件名限制）
    std::vector<unsigned char> blob;
    if (!ReadWholeFile(o.zip, blob)) {
        Fail(L"无法读取安装包，文件可能已损坏。\n\n请重新下载。");
        if (o.restart) StartProcess(o.dir + L"\\TypeStatLoader.exe", o.dir, false);
        return 5;
    }
    mz_zip_archive zip;
    memset(&zip, 0, sizeof(zip));
    if (!mz_zip_reader_init_mem(&zip, blob.data(), blob.size(), 0)) {
        Fail(L"安装包不是有效的 zip，校验未通过。\n\n请重新下载。");
        if (o.restart) StartProcess(o.dir + L"\\TypeStatLoader.exe", o.dir, false);
        return 6;
    }

    // 3) 解出 5 个新文件到 .new
    std::vector<std::wstring> newFiles(kPayloadN);
    bool extractOk = true;
    for (int i = 0; i < kPayloadN; ++i) {
        int idx = FindEntry(zip, kPayload[i]);
        if (idx < 0) {
            TsUpdateLog("missing entry %s", TsNarrow(kPayload[i]).c_str());
            extractOk = false;
            break;
        }
        mz_zip_archive_file_stat st = {};
        if (!mz_zip_reader_file_stat(&zip, (mz_uint)idx, &st) ||
            st.m_uncomp_size == 0 || st.m_uncomp_size > 64ull * 1024 * 1024) {
            TsUpdateLog("bad entry %s size=%llu", TsNarrow(kPayload[i]).c_str(),
                        (unsigned long long)st.m_uncomp_size);
            extractOk = false;
            break;
        }
        std::vector<unsigned char> data((size_t)st.m_uncomp_size);
        if (!mz_zip_reader_extract_to_mem(&zip, (mz_uint)idx, data.data(), data.size(), 0)) {
            TsUpdateLog("extract failed %s", TsNarrow(kPayload[i]).c_str());
            extractOk = false;
            break;
        }
        // 最低限度的合理性检查：PE 文件必须以 MZ 开头
        if (data.size() < 1024 || data[0] != 'M' || data[1] != 'Z') {
            TsUpdateLog("entry %s is not a PE file", TsNarrow(kPayload[i]).c_str());
            extractOk = false;
            break;
        }
        std::wstring tmp = o.dir + L"\\" + kPayload[i] + L".new";
        if (!WriteWholeFile(tmp, data.data(), data.size())) {
            TsUpdateLog("write %s failed err=%lu", TsNarrow(tmp).c_str(), GetLastError());
            extractOk = false;
            break;
        }
        newFiles[i] = tmp;
        TsUpdateLog("extracted %s (%llu bytes)", TsNarrow(kPayload[i]).c_str(),
                    (unsigned long long)data.size());
    }
    mz_zip_reader_end(&zip);

    if (!extractOk) {
        for (const auto& f : newFiles) if (!f.empty()) DeleteFileW(f.c_str());
        Fail(L"安装包内容不完整或已损坏，更新已取消。\n\n请重新下载。");
        if (o.restart) StartProcess(o.dir + L"\\TypeStatLoader.exe", o.dir, false);
        return 7;
    }

    // 4) 原子替换：先改名旧文件，再改名新文件；任一步失败全部回滚
    std::vector<Replaced> done;
    bool replaceOk = true;
    DWORD pid = GetCurrentProcessId();
    for (int i = 0; i < kPayloadN && replaceOk; ++i) {
        Replaced r;
        r.target = o.dir + L"\\" + kPayload[i];
        r.backup = r.target + L".old." + std::to_wstring(pid);
        if (FileExists(r.target)) {
            DeleteFileW(r.backup.c_str());
            if (!MoveFileExW(r.target.c_str(), r.backup.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                TsUpdateLog("rename old %s failed err=%lu", TsNarrow(r.target).c_str(), GetLastError());
                replaceOk = false;
                break;
            }
            r.hadOld = true;
        }
        if (!MoveFileExW(newFiles[i].c_str(), r.target.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            TsUpdateLog("move new %s failed err=%lu", TsNarrow(r.target).c_str(), GetLastError());
            if (r.hadOld) MoveFileExW(r.backup.c_str(), r.target.c_str(), MOVEFILE_REPLACE_EXISTING);
            replaceOk = false;
            break;
        }
        r.done = true;
        done.push_back(r);
        TsUpdateLog("replaced %s", TsNarrow(r.target).c_str());
    }

    if (!replaceOk) {
        Rollback(done);
        for (const auto& f : newFiles) if (!f.empty()) DeleteFileW(f.c_str());
        Fail(L"替换文件失败，可能是安装目录没有写权限。\n\n已回滚到旧版本，请尝试用管理员身份运行或手动覆盖安装。");
        if (o.restart) StartProcess(o.dir + L"\\TypeStatLoader.exe", o.dir, false);
        return 8;
    }

    // 5) 清理备份、安装包
    for (const auto& r : done) {
        if (!r.hadOld) continue;
        if (!DeleteFileW(r.backup.c_str())) {
            TsUpdateLog("backup still locked, schedule delete: %s", TsNarrow(r.backup).c_str());
            MoveFileExW(r.backup.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        }
    }
    if (IsUnderUpdateDir(o.zip)) ScheduleDelete(o.zip);
    TsUpdateLog("update applied (updater %s)", TS_UPD_VER);

    // 6) 拉起新版：先 Loader（会带起 Server），稍等再开 UI
    if (o.restart) {
        StartProcess(o.dir + L"\\TypeStatLoader.exe", o.dir, true);
        Sleep(1200);
        // 主程序必须正常显示：用 SW_HIDE 会让重启后的 UI 藏起来
        StartProcess(o.dir + L"\\TypeStatUI.exe", o.dir, false, SW_SHOWNORMAL);
    }
    return 0;
}

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    return Run();
}
