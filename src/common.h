// common.h —— 加载器与核心 DLL 的共享定义
//
// 设计约束（来自决策单 E1/E2/E5）：
//   * 只统计"字符数"，任何情况下都不落盘字符内容；事件记录里只有数字和进程名。
//   * 记录按固定 40 字节二进制追加，加载器聚合，可用 --stats 导出。
#pragma once

#include <stdint.h>

// 'TSE1'
#define TS_MAGIC        0x54534531u
#define TS_EVENT_VER    1

// 单条事件固定 40 字节；加载器按 40 字节步长解析，末尾不完整记录直接丢弃。
#pragma pack(push, 1)
struct TsEvent {
    uint32_t magic;      // TS_MAGIC
    uint32_t pid;
    uint32_t tid;
    uint16_t kind;       // TsKind
    uint16_t flags;      // TsFlag
    uint32_t chars;      // 本次事件涉及的字符数（不含内容）
    uint64_t ts;         // GetSystemTimeAsFileTime
    char     app[12];    // 宿主 exe 名（小写，截断 11 字符），非用户数据
};
#pragma pack(pop)
static_assert(sizeof(TsEvent) == 40, "TsEvent 必须是 40 字节，加载器按此步长解析");

enum TsKind : uint16_t {
    TK_INIT       = 0,   // TSF 初始化成功
    TK_COMMIT     = 1,   // IME 上屏（组合期结束且有字符）
    TK_PASSTHRU   = 2,   // 英文/数字直通，单字符
    TK_BULK       = 3,   // 非组合期多字符（粘贴 / 拖放 / 输入法以外途径）
    TK_CANCEL     = 4,   // 组合被取消（ESC / 焦点丢失未上屏）
    TK_NOOP       = 5,   // 空事件（ranges=0 或 chars=0），不改变状态
    TK_PWD_SKIP   = 6,   // 密码框：识别到并跳过计数
    TK_STOP       = 7,   // 收到停止信号，已注销 sink
    TK_COMP_TEXT  = 8,   // 组合中同时带字符（罕见），仅记录，不计数
    TK_INIT_FAIL  = 9,   // TSF 初始化失败（MTA 线程等）
};

enum TsFlag : uint16_t {
    TF_KBD_DIS    = 0x0001,  // 密码框/键盘禁用
    TF_EMPTY      = 0x0002,  // ranges == 0
    TF_STOPPED    = 0x0004,
    TF_MTA        = 0x0008,
    TF_MSG_CH     = 0x0020,  // 经窗口消息（WM_CHAR/WM_IME_CHAR）统计，非 TSF
};

#define TS_DIR_NAME     L"TypeStat"
#define TS_EVENT_NAME   L"events.dat"
#define TS_CONFIG_NAME  L"config.ini"
#define TS_DB_NAME      L"stats.db"
#define TS_SERVER_JSON  L"server.json"
#define TS_STOP_EVENT   L"Local\\TypeStat.Stop"
#define TS_SERVER_STOP  L"Local\\TypeStat.ServerStop"
#define TS_RELOAD_EVENT L"Local\\TypeStat.Reload"
#define TS_SHARED_NAME  L"Local\\TypeStat.Shared"
#define TS_CONFIG_MUTEX L"Local\\TypeStat.Config"
#define TS_LOG_MUTEX    L"Local\\TypeStat.Log"
#define TS_INSTANCE     L"Local\\TypeStat.Loader"
#define TS_SERVER_INST  L"Local\\TypeStat.Server"

// 加载器与已注入 DLL 之间的运行时状态（只读共享，不改事件格式）
//   paused : 1 = 暂停统计，DLL 直接丢弃事件
//   wlCount: 0 = 不限名单（兼容未启用共享的老版本）；>0 时 DLL 只统计名单内进程
#define TS_SHARED_MAGIC 0x54535331u   // 'TSS1'
#define TS_WL_MAX       32
#define TS_WL_LEN       32

struct TsShared {
    uint32_t magic;
    uint32_t ver;
    volatile LONG paused;
    volatile LONG gen;        // 白名单代数，每次重载 +1（供调试）
    volatile LONG wlCount;
    char wl[TS_WL_MAX][TS_WL_LEN];
};

// 取 %ProgramData%\TypeStat，失败退 %LOCALAPPDATA%\TypeStat
inline bool TsDataDir(wchar_t* out, size_t cch) {
    wchar_t base[MAX_PATH] = {0};
    DWORD n = GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    if (swprintf_s(out, cch, L"%s\\%s", base, TS_DIR_NAME) < 0) return false;
    CreateDirectoryW(out, nullptr);
    return true;
}
