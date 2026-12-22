// LivePipe.h —— UI 侧命名管道实时通知客户端（第 3 轮）
//
// 独立后台线程：连接 \\.\pipe\TypeStatUI，overlapped 读取；收到任意一行就
// PostMessage(hwnd, WM_APP_STATS)，连接状态变化 PostMessage(hwnd, WM_APP_LIVE)。
// 不碰 UI 状态、不调用任何绘制/COM；断开自动退避重连（重连期间主线程沿用
// 现有 127.0.0.1 HTTP 轮询）。线程通过 stop event 可立即唤醒退出。
#pragma once
#include <windows.h>

namespace TsLive {

#define WM_APP_LIVE  (WM_APP + 31)   // wParam: 1=已连接 0=断开
#define WM_APP_STATS (WM_APP + 32)   // 有新数据/状态变化（节流由主线程完成）

void Start(HWND hwnd);
void Stop();
bool Connected();

} // namespace TsLive
