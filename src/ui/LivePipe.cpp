// LivePipe.cpp —— 命名管道客户端线程实现
#include "LivePipe.h"
#include "../pipe_proto.h"
#include "../update_common.h"

namespace TsLive {
namespace {

HANDLE volatile s_thread = nullptr;
HANDLE          s_stop   = nullptr;
HWND            s_hwnd   = nullptr;
volatile LONG   s_connected = 0;

void PostLive(bool up) {
    if (!s_hwnd) return;
    PostMessageW(s_hwnd, WM_APP_LIVE, up ? 1 : 0, 0);
}

// 读一段可用数据；返回 true 读到 n>0，false 表示断开/停止（*stopped 区分）
bool ReadSome(HANDLE pipe, HANDLE stopEv, char* buf, DWORD cap, DWORD& got, bool& stopped) {
    got = 0;
    stopped = false;
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return false;
    BOOL ok = ReadFile(pipe, buf, cap, &got, &ov);
    if (!ok) {
        DWORD e = GetLastError();
        if (e == ERROR_IO_PENDING) {
            HANDLE hs[2] = { ov.hEvent, stopEv };
            DWORD w = WaitForMultipleObjects(2, hs, FALSE, INFINITE);
            if (w == WAIT_OBJECT_0) {
                ok = GetOverlappedResult(pipe, &ov, &got, FALSE);
            } else {
                stopped = true;
                CancelIoEx(pipe, &ov);
                GetOverlappedResult(pipe, &ov, &got, TRUE);
                CloseHandle(ov.hEvent);
                return false;
            }
        }
    }
    CloseHandle(ov.hEvent);
    return ok && got > 0;
}

DWORD WINAPI ThreadProc(LPVOID) {
    char buf[512];
    char line[512];
    size_t lineLen = 0;
    bool wasUp = false;

    while (WaitForSingleObject(s_stop, 0) != WAIT_OBJECT_0) {
        HANDLE pipe = CreateFileW(TS_LIVE_PIPE_NAME, GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            if (wasUp) {
                wasUp = false;
                InterlockedExchange(&s_connected, 0);
                PostLive(false);
                TsUpdateLog("livepipe: disconnected (fallback to HTTP polling)");
            }
            if (WaitForSingleObject(s_stop, TS_LIVE_RETRY_MS) == WAIT_OBJECT_0) break;
            continue;
        }

        wasUp = true;
        InterlockedExchange(&s_connected, 1);
        PostLive(true);
        TsUpdateLog("livepipe: connected");
        lineLen = 0;
        bool quiet = false;

        for (;;) {
            DWORD got = 0;
            bool stopped = false;
            bool ok = ReadSome(pipe, s_stop, buf, sizeof(buf), got, stopped);
            if (stopped) { quiet = true; break; }
            if (!ok) break;                       // 服务端关闭/断开
            for (DWORD i = 0; i < got; ++i) {
                char c = buf[i];
                if (c == '\n') {
                    line[lineLen] = 0;
                    if (lineLen > 0 && s_hwnd)
                        PostMessageW(s_hwnd, WM_APP_STATS, 0, 0);
                    lineLen = 0;
                } else if (c != '\r' && lineLen + 1 < sizeof(line)) {
                    line[lineLen++] = c;
                }
            }
        }
        CloseHandle(pipe);
        if (quiet) break;

        if (wasUp) {
            wasUp = false;
            InterlockedExchange(&s_connected, 0);
            PostLive(false);
            TsUpdateLog("livepipe: disconnected (fallback to HTTP polling)");
        }
        if (WaitForSingleObject(s_stop, TS_LIVE_RETRY_MS) == WAIT_OBJECT_0) break;
    }
    InterlockedExchange(&s_connected, 0);
    return 0;
}

} // namespace

void Start(HWND hwnd) {
    if (s_thread) return;
    s_hwnd = hwnd;
    s_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!s_stop) return;
    s_thread = CreateThread(nullptr, 0, ThreadProc, nullptr, 0, nullptr);
    if (!s_thread) { CloseHandle(s_stop); s_stop = nullptr; }
}

void Stop() {
    if (!s_thread) return;
    if (s_stop) SetEvent(s_stop);
    WaitForSingleObject(s_thread, 1500);
    CloseHandle(s_thread);
    s_thread = nullptr;
    if (s_stop) { CloseHandle(s_stop); s_stop = nullptr; }
    s_hwnd = nullptr;
    InterlockedExchange(&s_connected, 0);
}

bool Connected() {
    return InterlockedCompareExchange(&s_connected, 0, 0) != 0;
}

} // namespace TsLive
