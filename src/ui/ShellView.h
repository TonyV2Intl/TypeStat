// ShellView.h —— D2D 主窗口（第 6 轮：首次引导 + 状态 Banner + 托盘配套）
//
// 第 3–6 轮范围：
//  * 概览 / 应用明细 / 隐私说明 / 设置四页；全部由宿主传入快照，本模块不发 HTTP。
//  * 设置页含自绘输入框（焦点/光标/IME 提交/粘贴）、二次确认模态层。
//  * 首次启动引导覆盖层、启动方式帮助模态、权限/SAC/服务离线上下文 Banner。
//  * 管道连接状态只读 TsLive::Connected()，用于状态栏展示实时/轮询回退。
#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace TsShell {

enum Status {
    ST_LOADING     = 0,   // 首次数据尚未返回
    ST_OK          = 1,   // 服务正常（可能今日为空）
    ST_PAUSED      = 2,   // 服务正常但暂停统计
    ST_SERVER_DOWN = 3,   // 服务未运行/读取失败
};

struct AppItem {
    std::wstring name;          // 真实进程名（小写，来自统计库）
    long long chars = 0, commit = 0, passthru = 0;
};

struct DayItem {
    std::wstring day;           // YYYY-MM-DD
    long long chars = 0;
};

struct Overview {
    int status = ST_LOADING;
    long long todayChars = 0, todayCommit = 0, todayPassthru = 0;
    long long yestChars  = 0, yestCommit  = 0, yestPassthru  = 0;
    long long totalChars = 0, totalCommit = 0, totalPassthru = 0;
    std::vector<AppItem> apps;  // 今日（仅 chars>0，已按字数降序）
    std::vector<DayItem> days;  // 连续 7 天（空天补 0）
    std::wstring updated;       // HH:MM:SS
};

// ---------- 应用明细页（第 4 轮） ----------
struct AppStat {
    std::wstring name;          // 真实进程名（数据库小写 exe 名）
    long long chars = 0, commit = 0, passthru = 0, bulk = 0;
};

struct AppDetailInfo {
    std::wstring name;
    long long chars = 0, commit = 0, passthru = 0, bulk = 0, pwdSkip = 0;
    std::vector<DayItem> days;  // 当前范围连续每日（空天补 0）
};

struct AppsView {
    int status = ST_LOADING;
    int range = 0;              // 0=近 7 天 1=近 30 天 2=全部
    int rangeDays = 7;          // 日均分母（自然日数；全部=首条记录至今）
    long long totalChars = 0;   // 当前范围总字数
    std::vector<AppStat> apps;  // 仅 chars>0，已按字数降序
    std::wstring selected;      // 当前选中进程名（空=未选中）
    bool detailOk = false;
    AppDetailInfo detail;
    std::wstring updated;       // HH:MM:SS
};

// ---------- 设置页 / 隐私页（第 5 轮） ----------
struct CheckItem {
    std::wstring label;
    std::wstring detail;
    bool ok = false;
};

// 更新状态快照（阶段值与 TypeStatUI 的 UpdPhase 对齐）
struct UpdateView {
    int phase = 0;                 // 0 idle 1 checking 2 uptodate 3 avail 4 downloading 5 ready 6 error
    int pct = 0;                   // 0..1000
    int attemptMirror = 0;
    bool busy = false;
    bool autoCheck = true;
    unsigned long long got = 0, size = 0;
    std::wstring ver, err, stage, changelog;
};

struct SettingsView {
    int status = ST_LOADING;
    bool paused = false;
    bool autostart = false;
    std::wstring autostartMode;    // run / task / none
    int newapp = 1;                // 0=auto 1=notify 2=off
    int retentionDays = 365;
    std::wstring proxy, mirror;
    std::vector<std::wstring> whitelist;
    std::wstring dataDir, configPath;
    bool loaderRunning = false, loaderElevated = false, uiElevated = false;
    std::wstring loaderDetail;
    bool selfcheckRan = false;
    std::vector<CheckItem> checks;
    int sacState = -1;             // -1 无法读取 0 关闭 1 强制 2 评估
    bool permLow = false;          // 加载器权限低于当前界面
    UpdateView upd;
    std::wstring error;            // 宿主最近一次操作错误（内联展示）
    std::wstring updated;          // HH:MM:SS
};

// 初始化 D2D 后端 + 主题。forceDcrt = 强制 DC 呈现路径（远程接管环境）。
bool  Init(HWND h, UINT dpi = 0, bool forceDcrt = false);
void  Shutdown();
bool  Active();

void  SetOverview(const Overview& o);       // 主线程调用；拷贝快照
void  SetApps(const AppsView& a);           // 应用明细快照（第 4 轮）
void  SetSettings(const SettingsView& s);   // 设置/隐私快照（第 5 轮）；不覆盖未提交输入与焦点

// 首次启动引导（第 6 轮）：单 HWND 覆盖层；宿主决定是否显示并负责写持久化标记
void  SetOnboarding(bool on);
bool  Onboarding();
void  CompleteOnboarding();
void  OnboardFailed(const std::wstring& err);

void  Frame(HWND h, HDC hdc, int clientW, int clientH);
void  Resize(UINT w, UINT h);
void  DpiChanged(HWND h);
void  ThemeChanged();

// 点击/键盘返回动作：
// 0=无；1=导航切换；2=暂停/恢复；3=重试；4=应用页范围；5=应用页选中；
// 6=仅重绘（输入框/模态/本地校验）；
// 10=设置暂停 11=设置自启 12=新应用模式(ActionIndex 0..2)
// 13=白名单添加(ActionText) 14=白名单移除(ActionIndex)
// 15=保留期预设(ActionIndex=天数) 16=保留期自定义(ActionText)
// 17=检查更新 18=下载/安装 19=保存代理(ActionText)
// 20=确认清空数据 21=权限自检 22=切换自动检查 23=打开发布页
// 24=切换更新镜像(ActionIndex 0..6)
// 25=打开 Windows 安全中心 30=完成首次引导(ActionText 错误可为空) 31=权限自检跳转
// 32=SAC 说明跳转 33=打开启动方式帮助(模块内处理)
int   Click(float lx, float ly);
int   KeyEx(WPARAM wp, bool ctrl);          // -1=已消费无需重绘，0=未消费，其余同上动作码
bool  Wheel(int delta);
bool  Key(WPARAM wp, bool ctrl);            // 兼容旧调用（Ctrl+T）
bool  MouseMove(float x, float y);          // 悬停变化返回 true（需局部重绘）
void  MouseLeave();

// 自绘输入框：宿主转发 WM_CHAR / WM_PASTE / Ctrl+V
bool  InputFocused();
int   InputField();                         // 1=白名单 2=保留期 3=代理 0=无
const std::wstring& InputText();            // 当前输入框文本（或最近提交文本）
bool  InputChar(wchar_t ch);                // true=需要重绘
bool  InputPaste(const std::wstring& text); // true=需要重绘
void  InputResult(int field, bool ok);      // 宿主提交结果：成功清空并清除内联错误
bool  InputFocusRect(float& x, float& y, float& h); // 输入框屏幕 DIP 矩形（IME 定位）

// 宿主读取当前页面/应用页/设置页请求状态（Click/KeyEx 之后调用）
int   Nav();
int   AppRange();
const std::wstring& ClickedApp();
int   ActionIndex();
const std::wstring& ActionText();

} // namespace TsShell
