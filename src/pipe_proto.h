// pipe_proto.h —— UI 实时刷新命名管道协议（v0.6 第 3 轮）
//
// 服务端：TypeStatServer.exe（唯一写库进程）
// 客户端：TypeStatUI.exe（后台线程，只 PostMessage 唤醒主线程重新聚合）
//
// 安全与隐私：
//   * 管道名固定 \\.\pipe\TypeStatUI，服务端用 PIPE_REJECT_REMOTE_CLIENTS
//     并用 SDDL 只授权当前用户（+ SYSTEM），不对外网开放。
//   * 每条消息是一行 UTF-8 JSON，以 '\n' 结束，示例：
//       {"v":1,"ev":"stats","seq":12,"added":3,"tick":1234567}
//     只包含：协议版本、事件类别（stats=有新记录入库 / state=状态变化）、
//     递增序号、本轮新增记录数、服务端 tick。绝不含字符内容、按键序列、
//     剪贴板、窗口标题、进程名或任何统计数值细节。
//   * 客户端只需“收到一行”即可触发一次 HTTP 聚合刷新（现有 127.0.0.1 API），
//     不引入新端口、不用 SSE/Web EventSource。
#pragma once

#define TS_LIVE_PIPE_NAME   L"\\\\.\\pipe\\TypeStatUI"
#define TS_LIVE_PIPE_VER    1

// 通知合并窗口（毫秒）：入库后 200–500ms 内同批变化合并为一条广播
#define TS_LIVE_COALESCE_MS 250

// 客户端断线重连退避（毫秒）
#define TS_LIVE_RETRY_MS    1200
