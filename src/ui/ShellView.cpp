// ShellView.cpp —— Direct2D + DirectWrite 主窗口（第 3 轮：真实数据 + 实时刷新）
//
// 布局（逻辑 DIP，最小窗口 640×420，默认 980×660）：
//   顶部标题/状态区 h=56（动态状态徽章）
//   左侧导航（概览/应用/隐私/设置）+ 左下隐私卡
//   内容区：
//     * 加载中：三卡占位 + 读取提示
//     * 服务未运行：明确状态卡 + 重试（绝不用旧数字/假数据）
//     * 正常/暂停/空数据：三卡（今日/昨日/累计，上屏·直通拆分）
//       + 按应用今日 Top（真实进程名/字数/占比/拆分）+ 最近 7 天柱状图
//       （真实每日字数、今日高亮、悬停 tooltip、安全间距）
//     * 应用/隐私/设置仍为占位视图
//   底部状态栏 h=30（服务状态/只读回环/实时或轮询/更新时间/版本）
// 文本一律单行不折行 + 字符级省略（D2DBase 层统一设置），无单字孤行。
#include "ShellView.h"
#include "D2DBase.h"
#include "ThemeToken.h"
#include "Widgets.h"
#include "LivePipe.h"
#include <stdio.h>
#include <wchar.h>
#include <math.h>
#include <algorithm>
#include <vector>
#include "../update_common.h"
#include "../update_client.h"

namespace TsShell {

using TsTheme::Current;
using TsTheme::Tok;
using namespace TsD2D;

namespace {

// ---------- 布局常量 ----------
constexpr float kTopH    = 56.f;
constexpr float kSideW   = 220.f;
constexpr float kStatusH = 30.f;
constexpr float kPad     = 24.f;
constexpr float kGap     = 16.f;
constexpr float kNarrow  = 520.f;

// ---------- 状态 ----------
int    s_nav     = 0;     // 0 概览 1 应用 2 隐私 3 设置
float  s_overOff = 0.f, s_overMaxOff = 0.f;
float  s_appOff  = 0.f, s_appMaxOff = 0.f;
float  s_privOff = 0.f, s_privMaxOff = 0.f;
float  s_setOff  = 0.f, s_setMaxOff  = 0.f;
float  s_privViewTop = 0.f, s_privViewBottom = 0.f;
float  s_setViewTop  = 0.f, s_setViewBottom  = 0.f;

Overview s_ov;            // 主线程快照（SetOverview 覆盖）
AppsView s_app;           // 应用明细快照（SetApps 覆盖）
int    s_appRange = 0;    // 应用页范围选中（0=7d 1=30d 2=all）
std::wstring s_clickedApp;
float  s_appViewTop = 0.f, s_appViewBottom = 0.f;
int    s_appHoverRow = -1;

// ---------- 设置/隐私页状态（第 5 轮） ----------
SettingsView s_set;
int    s_setAnchor = 0;         // 0 无 1 白名单 2 保留期 3 清空数据
bool   s_netOpen = false;
int    s_focus = 0;             // 0 无 1 白名单输入 2 保留期输入 3 代理输入
int    s_caret = 0;
std::wstring s_inWl, s_inRet, s_inProxy;
std::wstring s_wlErr, s_retErr;
bool   s_modalClear = false;
int    s_modalBtn = 0;          // 0 取消 1 确认清空
bool   s_onboard = false;       // 第 6 轮：首次启动引导覆盖层
std::wstring s_onboardErr;
bool   s_modalHelp = false;     // 启动方式帮助模态
std::wstring s_actionText;
int    s_actionIdx = 0;
float  s_focusRectX = 0.f, s_focusRectY = 0.f, s_focusRectH = 0.f;

constexpr int kIdNav0    = 100;
constexpr int kIdAppRange = 300;
constexpr int kIdAppRowBase = 400;
constexpr int kIdPause   = 9100;
constexpr int kIdRetry   = 9101;
// 设置/隐私页控件 id（第 5 轮）
constexpr int kIdSetPause    = 1200;
constexpr int kIdSetAuto     = 1201;
constexpr int kIdSetNewBase  = 1210;
constexpr int kIdWlInput     = 1230;
constexpr int kIdWlAdd       = 1231;
constexpr int kIdWlRemoveB   = 1240;
constexpr int kIdRetInput    = 1300;
constexpr int kIdRetApply    = 1301;
constexpr int kIdRetBase     = 1310;
constexpr int kIdClear       = 1320;
constexpr int kIdUpdCheck    = 1330;
constexpr int kIdUpdGo       = 1331;
constexpr int kIdUpdPage     = 1332;
constexpr int kIdUpdNet      = 1333;
constexpr int kIdNetProxy    = 1340;
constexpr int kIdNetSave     = 1341;
constexpr int kIdMirrorB     = 1350;
constexpr int kIdSelfCheck   = 1360;
constexpr int kIdPrivPause   = 1400;
constexpr int kIdPrivWl      = 1401;
constexpr int kIdPrivRet     = 1402;
constexpr int kIdPrivClear   = 1403;
constexpr int kIdPrivAuto    = 1404;
constexpr int kIdModalCancel = 1500;
constexpr int kIdModalConfirm= 1501;
// 第 6 轮：Banner / 首次引导 / 帮助模态
constexpr int kIdBannerPerm   = 1600;
constexpr int kIdBannerSac    = 1601;
constexpr int kIdBannerHelp   = 1602;
constexpr int kIdSacOpen      = 1603;
constexpr int kIdOnboardStart = 1610;
constexpr int kIdHelpClose    = 1611;

const wchar_t* kNav[4] = { L"概览", L"应用", L"隐私", L"设置" };

// ---------- 图表悬停缓存（屏幕 DIP） ----------
struct BarHit {
    float x = 0, y = 0, w = 0, h = 0;
    bool  valid = false;
    float barTopScreen = 0;
    float centerX = 0;
};
BarHit s_bars[7];
int    s_barCount = 0;
int    s_hoverBar = -1;
float  s_viewTop = 0.f, s_viewBottom = 0.f;

std::vector<BarHit> s_appBars;
int    s_appBarCount = 0;
int    s_hoverAppBar = -1;

// ---------- 数字/日期小工具（栈缓冲，无堆分配） ----------
const wchar_t* FmtNum(long long v) {
    static wchar_t ring[16][32];
    static int idx = 0;
    wchar_t* b = ring[idx];
    idx = (idx + 1) & 15;
    wchar_t tmp[24];
    int n = 0;
    unsigned long long u = v < 0 ? (unsigned long long)(-v) : (unsigned long long)v;
    if (u == 0) tmp[n++] = L'0';
    while (u > 0) { tmp[n++] = (wchar_t)(L'0' + (int)(u % 10)); u /= 10; }
    int o = 0;
    if (v < 0) b[o++] = L'-';
    // 千分位按右侧每 3 位分组：剩余未输出位数 i 为 3 的倍数时补逗号
    for (int i = n - 1; i >= 0; --i) {
        b[o++] = tmp[i];
        if (i > 0 && (i % 3) == 0) b[o++] = L',';
    }
    b[o] = 0;
    return b;
}

long long DaysFromCivil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? (unsigned)-3 : 9u)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (long long)era * 146097LL + (long long)doe - 719468LL;
}

bool ParseDay(const std::wstring& s, int& y, int& m, int& d) {
    if (s.size() != 10 || s[4] != L'-' || s[7] != L'-') return false;
    y = _wtoi(s.substr(0, 4).c_str());
    m = _wtoi(s.substr(5, 2).c_str());
    d = _wtoi(s.substr(8, 2).c_str());
    return y > 0 && m >= 1 && m <= 12 && d >= 1 && d <= 31;
}

// "YYYY-MM-DD" -> "M月D日"
void DayCn(const std::wstring& s, wchar_t* out, size_t cch) {
    int y, m, d;
    if (!ParseDay(s, y, m, d)) { swprintf_s(out, cch, L"--"); return; }
    swprintf_s(out, cch, L"%d月%d日", m, d);
}

// 1970-01-01 是周四：0=周日 .. 6=周六
const wchar_t* kWeekCn[7] = { L"周日", L"周一", L"周二", L"周三", L"周四", L"周五", L"周六" };
void WeekdayCn(const std::wstring& s, wchar_t* out, size_t cch) {
    int y, m, d;
    if (!ParseDay(s, y, m, d)) { wcscpy_s(out, cch, L"--"); return; }
    long long z = DaysFromCivil(y, (unsigned)m, (unsigned)d);
    int wd = (int)(((z + 4) % 7 + 7) % 7);
    wcscpy_s(out, cch, kWeekCn[wd]);
}

// "YYYY-MM-DD" -> "M/D"（应用页 30 天/全部趋势图日期标签）
void DayShort(const std::wstring& s, wchar_t* out, size_t cch) {
    int y, m, d;
    if (!ParseDay(s, y, m, d)) { swprintf_s(out, cch, L"--"); return; }
    swprintf_s(out, cch, L"%d/%d", m, d);
}

// 占比四舍五入后总和尽量协调：先向下取整，再用最大余数补齐到 100
void SharesPct(const std::vector<long long>& vals, long long total, std::vector<int>& out) {
    out.assign(vals.size(), 0);
    if (vals.empty()) return;
    if (total <= 0) {
        // 无总量时按等分显示，保证总和 100（仅极端兜底）
        int base = 100 / (int)vals.size(), rem = 100 % (int)vals.size();
        for (size_t i = 0; i < vals.size(); ++i) out[i] = base + ((int)i < rem ? 1 : 0);
        return;
    }
    std::vector<double> frac(vals.size(), 0.0);
    int sum = 0;
    for (size_t i = 0; i < vals.size(); ++i) {
        double raw = (double)vals[i] * 100.0 / (double)total;
        int f = (int)floor(raw + 1e-9);
        if (f < 0) f = 0;
        out[i] = f;
        frac[i] = raw - f;
        sum += f;
    }
    std::vector<bool> used(vals.size(), false);
    while (sum < 100) {
        int best = -1;
        for (size_t i = 0; i < vals.size(); ++i) {
            if (used[i]) continue;
            if (best < 0 || frac[i] > frac[(size_t)best]) best = (int)i;
        }
        if (best < 0) {
            std::fill(used.begin(), used.end(), false);
            best = 0;
            for (size_t i = 1; i < vals.size(); ++i)
                if (out[i] < out[(size_t)best]) best = (int)i;
        }
        used[(size_t)best] = true;
        out[(size_t)best]++;
        sum++;
    }
    // 数值因浮点误差总和超过 100 时，从最大项递减
    while (sum > 100) {
        int best = 0;
        for (size_t i = 1; i < vals.size(); ++i)
            if (out[i] > out[(size_t)best]) best = (int)i;
        if (out[(size_t)best] <= 0) break;
        out[(size_t)best]--;
        sum--;
    }
}

// 分类色：优先取主题 token，补色随浅/深主题调整，保证图例可分辨
uint32_t AppColor(int i, const Tok* t) {
    switch ((i % 6 + 6) % 6) {
    case 0: return t->primary;
    case 1: return t->success;
    case 2: return t->warning;
    case 3: return t->dark ? 0xFFB79CFF : 0xFF6B4FA1;
    case 4: return t->error;
    default: return t->dark ? 0xFF9CB3C0 : 0xFF4F6D7A;
    }
}

// 纵轴刻度：4 等分（0..top，5 个刻度），步长取 1/2/2.5/5/10×10^k 的整数化结果
void NiceScale(long long maxv, long long& step, long long& top) {
    if (maxv <= 0) { step = 1; top = 4; return; }
    double target = (double)maxv / 4.0;
    double p = pow(10.0, floor(log10(target)));
    static const double muls[5] = { 1.0, 2.0, 2.5, 5.0, 10.0 };
    double st = 10.0 * p;
    for (double mul : muls) {
        if (mul * p + 1e-9 >= target) { st = mul * p; break; }
    }
    step = (long long)ceil(st);
    if (step < 1) step = 1;
    top = step * 4;
}

// ---------- 第 6 轮：状态 Banner / 帮助小工具 ----------
static const wchar_t* SacStateLabel() {
    if (s_set.sacState == 1) return L"SAC 强制开启";
    if (s_set.sacState == 2) return L"SAC 评估模式";
    if (s_set.sacState == 0) return L"SAC 已关闭";
    return L"SAC 状态未检测到";
}

static bool SacWarnOn() {
    return s_set.sacState == 1 || s_set.sacState == 2;
}

// 单行警示 Banner：左侧圆点 + 说明，右侧轻按钮（返回按钮 id 由 HitAdd 注入）
static void WarnBanner(float x, float y, float w, const Tok* t,
                       const wchar_t* text, const wchar_t* btnLabel,
                       int btnId, bool errorTone) {
    uint32_t bg = errorTone ? t->errorSoft : t->warningSoft;
    uint32_t bd = errorTone ? t->errorBorder : t->warningBorder;
    uint32_t fg = errorTone ? t->error : t->warning;
    FillRound(x, y, w, 44.f, t->rMd, bg);
    StrokeRound(x, y, w, 44.f, t->rMd, 1.f, bd);
    FillEllipse(x + 18.f, y + 22.f, 3.5f, 3.5f, fg);
    float bw = TsD2D::TextWidth(btnLabel, t->fsSmall, 600) + 24.f;
    if (bw > 110.f) bw = 110.f;
    float bx = x + w - 12.f - bw;
    float tw = bx - 10.f - (x + 30.f);
    if (tw < 60.f) tw = 60.f;
    Text(text, x + 30.f, y, tw, 44.f, t->fsSmall, fg, 0, 600);
    Button(bx, y + 8.f, bw, 28.f, btnLabel, btnId, false);
}

// ---------- 顶部标题/状态区 ----------
void PaintTop(float W, const Tok* t) {
    FillRect(0.f, 0.f, W, kTopH, t->chrome);
    FillRect(0.f, kTopH - 1.f, W, 1.f, t->border);

    Text(L"TypeStat", 20.f, 10.f, 200.f, 24.f, t->fsTitle, t->foreground, 0, 700);
    Text(L"打字统计 · 只计数，不记录内容", 20.f, 33.f, 340.f, 16.f,
         t->fsSmall, t->subtleFg, 0, 400);

    const wchar_t* st = L"读取中";
    uint32_t fg = t->mutedFg, bg = t->surface2;
    const int stt = (s_nav == 1) ? s_app.status : (s_nav >= 2 ? s_set.status : s_ov.status);
    if (stt == ST_OK)          { st = L"统计服务运行中"; fg = t->success; bg = t->successSoft; }
    else if (stt == ST_PAUSED) { st = L"统计已暂停";     fg = t->warning; bg = t->warningSoft; }
    else if (stt == ST_SERVER_DOWN) { st = L"统计服务未运行"; fg = t->error; bg = t->errorSoft; }

    float bx = W - 20.f;
    const wchar_t* ver = L"v0.6.0";
    float vw = TsD2D::TextWidth(ver, t->fsMicro, 600) + 16.f;
    bx -= vw;
    Badge(bx, 19.f, ver, t->mutedFg, t->surface2);
    bx -= 8.f;
    float sw = TsD2D::TextWidth(st, t->fsMicro, 600) + 16.f;
    bx -= sw;
    if (bx > 0.f) Badge(bx, 19.f, st, fg, bg);
}

// ---------- 侧栏导航 + 隐私卡 ----------
void PaintSide(float H, const Tok* t) {
    FillRect(0.f, kTopH, kSideW, H - kTopH - kStatusH, t->chrome);
    FillRect(kSideW - 1.f, kTopH, 1.f, H - kTopH - kStatusH, t->border);

    const float iy = kTopH + 16.f, ih = 36.f, ig = 4.f, ix = 16.f, iw = kSideW - 32.f;
    for (int i = 0; i < 4; ++i) {
        float y = iy + (ih + ig) * (float)i;
        if (i == s_nav) {
            FillRound(ix, y, iw, ih, t->rMd, t->primarySoft);
            FillRound(ix, y + 6.f, 3.f, ih - 12.f, 1.5f, t->primary);
            Text(kNav[i], ix + 14.f, y, iw - 28.f, ih, t->fsBody, t->primary, 0, 600);
        } else {
            Text(kNav[i], ix + 14.f, y, iw - 28.f, ih, t->fsBody, t->mutedFg, 0, 400);
        }
        HitAdd(ix, y, iw, ih, kIdNav0 + i);
    }

    float ch = 118.f;
    float cx = 16.f, cy = H - kStatusH - 16.f - ch, cw = kSideW - 32.f;
    FillRound(cx, cy, cw, ch, t->rMd, t->trustChipBg);
    StrokeRound(cx, cy, cw, ch, t->rMd, 1.f, t->trustBorder);
    float px = cx + 12.f, pw = cw - 24.f;
    FillEllipse(px + 8.f, cy + 20.f, 8.f, 8.f, t->trustIconBg);
    Text(L"隐私承诺", px + 22.f, cy + 10.f, pw - 22.f, 20.f,
         t->fsLabel, t->trustMuted, 0, 700);
    static const wchar_t* kTrust[3] = { L"只统计字符数量", L"不记录输入内容", L"数据仅存本机" };
    for (int i = 0; i < 3; ++i) {
        float y = cy + 40.f + 22.f * (float)i;
        FillEllipse(px + 7.f, y + 8.f, 2.5f, 2.5f, t->success);
        Text(kTrust[i], px + 18.f, y, pw - 18.f, 16.f, t->fsSmall, t->mutedFg);
    }
}

// ---------- 概览页 ----------
void PaintOverview(float W, float H, const Tok* t) {
    const Overview& ov = s_ov;
    float cx = kSideW + kPad;
    float cy = kTopH + kPad;
    float cw = W - kSideW - kPad * 2.f;
    if (cw < 240.f) return;

    // 标题行：左标题，右状态徽章 + 暂停/恢复按钮
    Text(L"打字统计", cx, cy - 2.f, cw * 0.45f, 24.f, t->fsTitle, t->foreground, 0, 700);
    bool canPause = (ov.status == ST_OK || ov.status == ST_PAUSED);
    float rightEdge = cx + cw;
    if (canPause) {
        const float bw = 88.f, bh = 28.f;
        rightEdge -= bw;
        Button(rightEdge, cy - 3.f, bw, bh,
               ov.status == ST_PAUSED ? L"恢复统计" : L"暂停统计", kIdPause, false);
        rightEdge -= 10.f;
    }
    {
        const wchar_t* st = L"读取中";
        uint32_t fg = t->mutedFg, bg = t->surface2;
        if (ov.status == ST_OK)          { st = L"统计中";   fg = t->success; bg = t->successSoft; }
        else if (ov.status == ST_PAUSED) { st = L"已暂停";   fg = t->warning; bg = t->warningSoft; }
        else if (ov.status == ST_SERVER_DOWN) { st = L"服务未运行"; fg = t->error; bg = t->errorSoft; }
        float sw = TsD2D::TextWidth(st, t->fsMicro, 600) + 16.f;
        rightEdge -= sw;
        if (rightEdge > cx) Badge(rightEdge, cy + 2.f, st, fg, bg);
    }

    // 副标题（按状态给真实说明，不出现占位）
    wchar_t sub[192];
    if (ov.status == ST_SERVER_DOWN) {
        swprintf_s(sub, L"无法读取统计数据；界面不会用旧数字冒充实时数据。");
    } else if (ov.status == ST_LOADING) {
        swprintf_s(sub, L"正在读取本机统计服务…");
    } else if (ov.status == ST_PAUSED) {
        swprintf_s(sub, L"暂停期间按下的键不会计入统计，已统计的数据仍可查看。");
    } else {
        int nApp = (int)ov.apps.size();
        if (nApp > 0) swprintf_s(sub, L"今天，你在 %d 个应用里打了字。只统计字符数量，不保存输入内容。", nApp);
        else swprintf_s(sub, L"只统计字符数量，不保存输入内容。");
    }
    Text(sub, cx, cy + 26.f, cw, 18.f, t->fsSmall, t->mutedFg);

    // 内容区整体滚动（Banner / 三卡 / 列表 / 图表）：150% DPI 小屏三卡改单列后
    // 总高度超过视口，列表与图表必须能滚动到达，不能因剩余高度不足被直接裁掉。
    float viewTop = cy + 50.f;
    float viewH = H - kStatusH - viewTop;
    s_viewTop = viewTop;
    s_viewBottom = H - kStatusH;
    if (viewH < 60.f) { s_overMaxOff = 0.f; return; }

    bool unknown = (ov.status == ST_LOADING);
    float cardH = 104.f;
    bool oneCol = (cw < kNarrow);
    float cw3 = oneCol ? cw : (cw - kGap * 2.f) / 3.f;
    bool todayEmpty = ov.apps.empty();
    int shown = (int)ov.apps.size();
    if (shown > 4) shown = 4;
    float listH = todayEmpty ? 116.f : (t->padCard + 38.f + (float)shown * 42.f + 10.f);
    long long sum7 = 0;
    for (const auto& d : ov.days) sum7 += d.chars;
    bool chartEmpty = sum7 <= 0 || ov.days.size() < 2;
    float chartH = chartEmpty ? 116.f : 300.f;
    const bool showPermOv = (ov.status != ST_SERVER_DOWN) && s_set.permLow;
    const bool showSacOv  = (ov.status != ST_SERVER_DOWN) && SacWarnOn();
    float warnBlock = (showPermOv ? 54.f : 0.f) + (showSacOv ? 54.f : 0.f);
    float bannerBlock = ((ov.status == ST_PAUSED) ? 52.f : 0.f) + warnBlock;
    float cardsBlock = oneCol ? (cardH + kGap) * 3.f - kGap : cardH;
    float contentH;
    if (ov.status == ST_SERVER_DOWN)
        contentH = bannerBlock + 180.f;
    else if (unknown)
        contentH = bannerBlock + cardsBlock + kGap + 110.f;
    else
        contentH = bannerBlock + cardsBlock + kGap + listH + kGap + chartH;

    Scroll sc;
    sc.off = s_overOff;
    sc.Begin(cx, viewTop, cw, viewH, contentH);
    s_overOff = sc.off;
    s_overMaxOff = sc.maxOff;

    float y = 0.f;

    // 暂停 Banner（第 1 轮状态板规范：页面内 Banner，非独立页）
    if (ov.status == ST_PAUSED) {
        FillRound(cx, y, cw, 40.f, t->rMd, t->warningSoft);
        StrokeRound(cx, y, cw, 40.f, t->rMd, 1.f, t->warningBorder);
        FillEllipse(cx + 18.f, y + 20.f, 3.5f, 3.5f, t->warning);
        Text(L"统计已暂停 · 恢复统计后继续累计，已统计的数据不会丢失",
             cx + 30.f, y, cw - 44.f, 40.f, t->fsBody, t->warning, 0, 400);
        y += 40.f + 12.f;
    }

    // 上下文 Banner（第 6 轮）：权限不足 / SAC 强制或评估模式（仅在服务可读时展示）
    if (showPermOv) {
        WarnBanner(cx, y, cw, t,
                   L"加载器权限不足 · 以管理员身份运行的应用不会被统计；请以管理员身份运行加载器",
                   L"权限自检", kIdBannerPerm, false);
        y += 54.f;
    }
    if (showSacOv) {
        const wchar_t* sacTxt = (s_set.sacState == 1)
            ? L"智能应用控制已强制开启 · 本程序未签名，可能被系统拦截；可查看 SAC 说明"
            : L"智能应用控制处于评估模式 · 本程序未签名，可能被拦截；可查看 SAC 说明";
        WarnBanner(cx, y, cw, t, sacTxt, L"SAC 说明", kIdBannerSac, s_set.sacState == 1);
        y += 54.f;
    }

    // 服务未运行：整块状态卡，不显示任何假/旧数字
    if (ov.status == ST_SERVER_DOWN) {
        float ch = 180.f;
        Card(cx, y, cw, ch);
        Text(L"统计服务未运行", cx + t->padCard, y + t->padCard,
             cw - t->padCard * 2.f, 22.f, t->fsSection, t->cardFg, 0, 700);
        Text(L"统计服务未运行，读不到今日数据。", cx + t->padCard, y + t->padCard + 30.f,
             cw - t->padCard * 2.f, 18.f, t->fsBody, t->mutedFg);
        Text(L"请确认 TypeStatLoader 正在运行，然后点「重试」。", cx + t->padCard,
             y + t->padCard + 52.f, cw - t->padCard * 2.f, 18.f, t->fsBody, t->mutedFg);
        Text(L"界面只读本机 127.0.0.1；服务恢复后会自动接上，无需重装。",
             cx + t->padCard, y + t->padCard + 76.f, cw - t->padCard * 2.f, 16.f,
             t->fsSmall, t->subtleFg);
        Button(cx + t->padCard, y + t->padCard + 104.f, 88.f, 32.f, L"重试", kIdRetry, true);
        Button(cx + t->padCard + 98.f, y + t->padCard + 104.f, 104.f, 32.f,
               L"查看启动方式", kIdBannerHelp, false);
        sc.End();
        return;
    }

    // 三张统计卡（今日 / 昨日 / 累计，显示上屏·直通拆分）
    static const wchar_t* kLabels[3] = { L"今日打字", L"昨日", L"累计" };
    const long long chs[3] = { ov.todayChars, ov.yestChars, ov.totalChars };
    const long long cmt[3] = { ov.todayCommit, ov.yestCommit, ov.totalCommit };
    const long long pst[3] = { ov.todayPassthru, ov.yestPassthru, ov.totalPassthru };
    for (int i = 0; i < 3; ++i) {
        float x = oneCol ? cx : cx + (cw3 + kGap) * (float)i;
        float yc = oneCol ? y + (cardH + kGap) * (float)i : y;
        wchar_t val[32], sb[96];
        if (unknown) {
            wcscpy_s(val, L"--");
            wcscpy_s(sb, L"正在读取…");
        } else {
            wcscpy_s(val, FmtNum(chs[i]));
            swprintf_s(sb, L"上屏 %s · 直通 %s", FmtNum(cmt[i]), FmtNum(pst[i]));
        }
        StatCard(x, yc, cw3, cardH, kLabels[i], val, sb);
    }
    float below = y + (oneCol ? (cardH + kGap) * 3.f : cardH) + kGap;

    if (unknown) {
        Card(cx, below, cw, 110.f);
        Text(L"正在读取统计数据…", cx + t->padCard, below + t->padCard,
             cw - t->padCard * 2.f, 20.f, t->fsBody, t->mutedFg);
        Text(L"只读本机统计服务；读取完成后这里会显示按应用排行与最近 7 天趋势。",
             cx + t->padCard, below + t->padCard + 28.f, cw - t->padCard * 2.f, 16.f,
             t->fsSmall, t->subtleFg);
        sc.End();
        return;
    }

    // ---- 滚动内容：列表 + 图表（已在外层 Scroll 内，使用内容坐标） ----
    float dy = viewTop - sc.off;

    // ---- 按应用（今日 Top）----
    {
        float lx = cx, ly = below;
        Card(lx, ly, cw, listH);
        Text(L"按应用", lx + t->padCard, ly + t->padCard,
             cw * 0.4f, 20.f, t->fsSection, t->cardFg, 0, 700);
        if (todayEmpty) {
            Text(L"今日 · 0 个应用", lx + t->padCard, ly + t->padCard + 20.f,
                 cw - t->padCard * 2.f, 14.f, t->fsSmall, t->subtleFg);
            Text(L"今天还没有打字记录", lx + t->padCard, ly + t->padCard + 42.f,
                 cw - t->padCard * 2.f, 18.f, t->fsBody, t->cardFg, 0, 600);
            Text(L"在常用应用里打几个字，这里就会出现统计。",
                 lx + t->padCard, ly + t->padCard + 64.f,
                 cw - t->padCard * 2.f, 16.f, t->fsSmall, t->mutedFg);
        } else {
            float avail = cw - t->padCard * 2.f;
            float nameW = avail * 0.34f;
            if (nameW < 90.f) nameW = 90.f;
            if (nameW > 220.f) nameW = 220.f;
            float rightCol = 100.f;
            float barX = lx + t->padCard + nameW + 12.f;
            float barW = avail - nameW - 12.f - rightCol - 6.f;
            if (barW < 30.f) barW = 0.f;

            // 标题行右徽章 / 副标题
            wchar_t hd[96];
            swprintf_s(hd, L"今日 · %d 个应用 · 按字数排序", (int)ov.apps.size());
            float hdw = avail - 70.f;
            if (hdw < 60.f) hdw = 60.f;
            Text(hd, lx + t->padCard, ly + t->padCard + 20.f, hdw, 14.f,
                 t->fsSmall, t->subtleFg);
            if (avail > 260.f)
                Badge(lx + cw - t->padCard - 56.f, ly + t->padCard + 1.f,
                      shown >= 4 ? L"Top 4" : L"Top", t->mutedFg, t->surface2);

            float rowY = ly + t->padCard + 38.f;
            for (int i = 0; i < shown; ++i) {
                const AppItem& a = ov.apps[(size_t)i];
                Text(a.name.c_str(), lx + t->padCard, rowY, nameW, 20.f,
                     t->fsBody, t->cardFg, 0, 600);
                wchar_t sp[96];
                swprintf_s(sp, L"上屏 %s · 直通 %s", FmtNum(a.commit), FmtNum(a.passthru));
                Text(sp, lx + t->padCard, rowY + 20.f, nameW, 14.f,
                     t->fsSmall, t->subtleFg);
                if (barW > 0.f) {
                    float frac = ov.todayChars > 0
                        ? (float)((double)a.chars / (double)ov.todayChars) : 0.f;
                    Progress(barX, rowY + 18.f, barW, frac);
                }
                float rx = lx + cw - t->padCard - rightCol;
                wchar_t vv[48];
                swprintf_s(vv, L"%s 字", FmtNum(a.chars));
                Text(vv, rx, rowY, rightCol, 20.f, t->fsBody, t->cardFg, 2, 600, true);
                int pct = ov.todayChars > 0
                    ? (int)((double)a.chars * 100.0 / (double)ov.todayChars + 0.5) : 0;
                wchar_t ps[16];
                swprintf_s(ps, L"%d%%", pct);
                Text(ps, rx, rowY + 20.f, rightCol, 14.f, t->fsSmall, t->subtleFg, 2, 400, true);
                rowY += 42.f;
            }
        }
    }

    // ---- 最近 7 天柱状图 ----
    {
        float gx = cx, gy = below + listH + kGap;
        Card(gx, gy, cw, chartH);
        Text(L"最近 7 天", gx + t->padCard, gy + t->padCard, 200.f, 20.f,
             t->fsSection, t->cardFg, 0, 700);
        if (chartEmpty) {
            Text(L"暂无最近 7 天记录", gx + t->padCard, gy + t->padCard + 42.f,
                 cw - t->padCard * 2.f, 18.f, t->fsBody, t->mutedFg, 0, 600);
            Text(L"开始打字后，这里会显示每天的字符数。",
                 gx + t->padCard, gy + t->padCard + 64.f,
                 cw - t->padCard * 2.f, 16.f, t->fsSmall, t->subtleFg);
        } else {
            wchar_t tot[64];
            swprintf_s(tot, L"7 天合计 %s 字", FmtNum(sum7));
            if (cw > 420.f)
                Text(tot, gx + cw - t->padCard - 220.f, gy + t->padCard, 220.f, 20.f,
                     t->fsSmall, t->mutedFg, 2, 400);

            wchar_t d0[32], d1[32];
            DayCn(ov.days.front().day, d0, 32);
            DayCn(ov.days.back().day, d1, 32);
            wchar_t subd[96];
            swprintf_s(subd, L"每日打字量 · %s — %s", d0, d1);
            Text(subd, gx + t->padCard, gy + t->padCard + 21.f,
                 cw - t->padCard * 2.f, 14.f, t->fsSmall, t->subtleFg);

            // 安全间距：标题+副标题区占 50，与其下柱顶数值标签(18)再留 10 余量
            float plotL = gx + t->padCard + 52.f;
            float plotR = gx + cw - t->padCard - 2.f;
            float plotT = gy + t->padCard + 62.f;
            float plotB = gy + chartH - t->padCard - 24.f;
            float pw = plotR - plotL;
            float ph = plotB - plotT;
            if (pw > 50.f && ph > 30.f) {
                long long maxv = 0;
                for (const auto& d : ov.days) if (d.chars > maxv) maxv = d.chars;
                long long step = 1, top = 4;
                NiceScale(maxv, step, top);

                for (int i = 0; i <= 4; ++i) {
                    long long val = step * (long long)(4 - i);
                    float yy = plotT + ph * (float)i / 4.f;
                    Text(FmtNum(val), gx + t->padCard, yy - 7.f, 44.f, 14.f,
                         t->fsMicro, t->subtleFg, 2, 400, true);
                    Line(plotL, yy, plotR, yy, 1.f, i == 4 ? t->borderStrong : t->border);
                }

                int nd = (int)ov.days.size();
                if (nd > 7) nd = 7;
                float slot = pw / 7.f;
                float barW = slot * 0.52f;
                if (barW > 34.f) barW = 34.f;
                if (barW < 4.f) barW = 4.f;
                float labelMin = 42.f;
                bool thinDates = (slot < 34.f);

                for (int i = 0; i < nd; ++i) {
                    const DayItem& di = ov.days[(size_t)i];
                    double frac = top > 0 ? (double)di.chars / (double)top : 0.0;
                    if (frac < 0) frac = 0;
                    if (frac > 1) frac = 1;
                    float slotX = plotL + slot * (float)i;
                    float cxb = slotX + slot * 0.5f;
                    float bh = (float)(frac * (double)ph);
                    float barTop = plotB - bh;
                    bool hover = (s_hoverBar == i);
                    bool isToday = (i == nd - 1);
                    uint32_t col = hover ? t->primary : (isToday ? t->chartBarStrong : t->chartBar);
                    if (di.chars > 0)
                        FillRound(cxb - barW * 0.5f, barTop, barW, bh,
                                  barW * 0.5f > 4.f ? 4.f : barW * 0.5f, col);
                    if (slot >= labelMin) {
                        Text(FmtNum(di.chars), slotX, barTop - 18.f, slot, 14.f,
                             t->fsMicro, (isToday || hover) ? t->cardFg : t->subtleFg,
                             1, isToday ? 600 : 400, true);
                    }
                    if (!thinDates || (i % 2) == 1 || isToday) {
                        wchar_t lab[16];
                        if (isToday) wcscpy_s(lab, L"今天");
                        else WeekdayCn(di.day, lab, 16);
                        Text(lab, slotX, plotB + 7.f, slot, 14.f, t->fsMicro,
                             isToday ? t->primary : t->subtleFg, 1, isToday ? 600 : 400);
                    }
                    BarHit& bhrec = s_bars[i];
                    bhrec.x = slotX;
                    bhrec.y = plotT - 20.f + dy;
                    bhrec.w = slot;
                    bhrec.h = ph + 40.f;
                    bhrec.valid = true;
                    bhrec.barTopScreen = barTop + dy;
                    bhrec.centerX = cxb;
                }
                s_barCount = nd;
            }
        }
    }

    sc.End();

    // ---- 悬停 tooltip（屏幕坐标，绘制在最上层） ----
    if (s_hoverBar >= 0 && s_hoverBar < s_barCount && s_hoverBar < (int)ov.days.size()) {
        const BarHit& b = s_bars[s_hoverBar];
        if (b.valid) {
            const DayItem& di = ov.days[(size_t)s_hoverBar];
            wchar_t dcn[32], tip[96];
            DayCn(di.day, dcn, 32);
            bool isToday = (s_hoverBar == (int)ov.days.size() - 1);
            if (isToday) swprintf_s(tip, L"今天（%s）：%s 字", dcn, FmtNum(di.chars));
            else swprintf_s(tip, L"%s：%s 字", dcn, FmtNum(di.chars));
            float tw = TsD2D::TextWidth(tip, t->fsSmall, 600) + 22.f;
            if (tw > cw - 8.f) tw = cw - 8.f;
            float tx = b.centerX - tw * 0.5f;
            if (tx < cx + 4.f) tx = cx + 4.f;
            if (tx + tw > cx + cw - 4.f) tx = cx + cw - 4.f - tw;
            float ty = b.barTopScreen - 34.f;
            if (ty < s_viewTop + 4.f) ty = s_viewTop + 4.f;
            if (ty + 28.f > s_viewBottom - 4.f) ty = s_viewBottom - 4.f - 28.f;
            FillRound(tx, ty, tw, 28.f, t->rSm, t->popover);
            StrokeRound(tx, ty, tw, 28.f, t->rSm, 1.f, t->borderStrong);
            Text(tip, tx + 10.f, ty, tw - 20.f, 28.f, t->fsSmall, t->cardFg, 1, 600);
        }
    }
}

// ---------- 应用明细页（第 4 轮） ----------
void PaintApps(float W, float H, const Tok* t) {
    const AppsView& a = s_app;
    float cx = kSideW + kPad;
    float cy = kTopH + kPad;
    float cw = W - kSideW - kPad * 2.f;
    if (cw < 240.f) return;

    Text(L"应用明细", cx, cy - 2.f, cw * 0.45f, 24.f, t->fsTitle, t->foreground, 0, 700);

    static const wchar_t* kRanges[3] = { L"近 7 天", L"近 30 天", L"全部" };
    float segW = 216.f;
    if (segW > cw - 100.f) segW = cw - 100.f;
    if (segW < 150.f) segW = 150.f;
    float segX = cx + cw - segW;
    if (segX < cx + 80.f) segX = cx + 80.f;
    Segmented(segX, cy - 2.f, segW, 30.f, kRanges, 3, s_appRange, kIdAppRange);

    Text(L"按字数、占比与每日趋势查看应用；只显示进程名与聚合计数。",
         cx, cy + 26.f, cw, 18.f, t->fsSmall, t->mutedFg);

    float viewTop = cy + 50.f;
    float viewH = H - kStatusH - viewTop;
    s_appViewTop = viewTop;
    s_appViewBottom = H - kStatusH;
    if (viewH < 60.f) { s_appMaxOff = 0.f; return; }

    const bool paused = (a.status == ST_PAUSED);
    const bool down = (a.status == ST_SERVER_DOWN);
    const bool loading = (a.status == ST_LOADING);
    const bool showPermAp = !down && !loading && s_set.permLow;
    const bool showSacAp  = !down && !loading && SacWarnOn();
    const float warningH = (showPermAp ? 54.f : 0.f) + (showSacAp ? 54.f : 0.f);
    const float bannerH = (paused ? 52.f : 0.f) + warningH;
    const int nApps = (int)a.apps.size();
    const bool twoCol = cw >= 620.f;
    float leftW = twoCol ? cw * 0.38f : cw;
    if (twoCol) {
        if (leftW < 240.f) leftW = 240.f;
        if (leftW > 300.f) leftW = 300.f;
    }
    float rightW = twoCol ? (cw - leftW - kGap) : cw;

    // ---- 左下列表 / 份额布局估算 ----
    float listH = t->padCard + 50.f + (float)nApps * 50.f;
    struct Slice { int idx; std::wstring name; long long val; uint32_t col; int pct; };
    std::vector<Slice> slices;
    long long shareDenom = a.totalChars;
    {
        int take = nApps > 5 ? 5 : nApps;
        long long otherVal = 0;
        std::vector<long long> vals;
        for (int i = 0; i < take; ++i) vals.push_back(a.apps[(size_t)i].chars);
        for (int i = take; i < nApps; ++i) otherVal += a.apps[(size_t)i].chars;
        if (otherVal > 0) vals.push_back(otherVal);
        long long sum = 0;
        for (auto v : vals) sum += v;
        if (shareDenom <= 0) shareDenom = sum;
        std::vector<int> pcts;
        SharesPct(vals, shareDenom, pcts);
        for (int i = 0; i < take; ++i)
            slices.push_back({ i, a.apps[(size_t)i].name, a.apps[(size_t)i].chars,
                               AppColor(i, t), pcts[(size_t)i] });
        if (otherVal > 0) {
            int pct = pcts.size() > (size_t)take ? pcts.back() : 0;
            slices.push_back({ -1, L"其他", otherVal, t->borderStrong, pct });
        }
    }
    float shareH = (slices.empty() ? 24.f : (float)slices.size() * 20.f)
                   + t->padCard + 26.f + 12.f + 12.f + 10.f;

    const bool hasSel = !a.selected.empty();
    const bool detailOk = hasSel && a.detailOk;
    const float headerH = 92.f, chartH = 250.f, statH = 82.f;
    const float statsBlockH = statH * 2.f + 12.f;
    float rightH = 250.f;
    if (down || loading) rightH = 0.f;
    else if (hasSel) rightH = detailOk ? (headerH + kGap + chartH + kGap + statsBlockH) : 160.f;

    float contentH;
    if (down)          contentH = bannerH + 184.f;
    else if (loading)  contentH = bannerH + 130.f;
    else if (nApps == 0) contentH = bannerH + 160.f;
    else if (twoCol)   contentH = bannerH + std::max(listH + kGap + shareH, rightH);
    else               contentH = bannerH + listH + kGap + shareH + kGap + rightH;

    Scroll sc;
    sc.off = s_appOff;
    sc.Begin(cx, viewTop, cw, viewH, contentH);
    s_appOff = sc.off;
    s_appMaxOff = sc.maxOff;

    float y = 0.f;
    if (paused) {
        FillRound(cx, y, cw, 40.f, t->rMd, t->warningSoft);
        StrokeRound(cx, y, cw, 40.f, t->rMd, 1.f, t->warningBorder);
        FillEllipse(cx + 18.f, y + 20.f, 3.5f, 3.5f, t->warning);
        Text(L"统计已暂停 · 恢复统计后继续累计，已统计的数据不会丢失",
             cx + 30.f, y, cw - 44.f, 40.f, t->fsBody, t->warning, 0, 400);
        y += 40.f + 12.f;
    }
    if (showPermAp) {
        WarnBanner(cx, y, cw, t,
                   L"加载器权限不足 · 以管理员身份运行的应用不会被统计；请以管理员身份运行加载器",
                   L"权限自检", kIdBannerPerm, false);
        y += 54.f;
    }
    if (showSacAp) {
        const wchar_t* sacTxt = (s_set.sacState == 1)
            ? L"智能应用控制已强制开启 · 本程序未签名，可能被系统拦截；可查看 SAC 说明"
            : L"智能应用控制处于评估模式 · 本程序未签名，可能被拦截；可查看 SAC 说明";
        WarnBanner(cx, y, cw, t, sacTxt, L"SAC 说明", kIdBannerSac, s_set.sacState == 1);
        y += 54.f;
    }

    if (down) {
        Card(cx, y, cw, 180.f);
        Text(L"统计服务未运行", cx + t->padCard, y + t->padCard,
             cw - t->padCard * 2.f, 22.f, t->fsSection, t->cardFg, 0, 700);
        Text(L"统计服务未运行，读不到应用数据。", cx + t->padCard, y + t->padCard + 30.f,
             cw - t->padCard * 2.f, 18.f, t->fsBody, t->mutedFg);
        Text(L"请确认 TypeStatLoader 正在运行，然后点「重试」。", cx + t->padCard,
             y + t->padCard + 52.f, cw - t->padCard * 2.f, 18.f, t->fsBody, t->mutedFg);
        Text(L"界面只读本机 127.0.0.1；服务恢复后会自动接上，无需重装。",
             cx + t->padCard, y + t->padCard + 76.f, cw - t->padCard * 2.f, 16.f,
             t->fsSmall, t->subtleFg);
        Button(cx + t->padCard, y + t->padCard + 104.f, 88.f, 32.f, L"重试", kIdRetry, true);
        Button(cx + t->padCard + 98.f, y + t->padCard + 104.f, 104.f, 32.f,
               L"查看启动方式", kIdBannerHelp, false);
        sc.End();
        return;
    }
    if (loading) {
        Card(cx, y, cw, 120.f);
        Text(L"正在读取应用统计…", cx + t->padCard, y + t->padCard,
             cw - t->padCard * 2.f, 20.f, t->fsBody, t->mutedFg);
        Text(L"读取完成后这里会显示应用列表、份额与每日趋势。",
             cx + t->padCard, y + t->padCard + 28.f, cw - t->padCard * 2.f, 16.f,
             t->fsSmall, t->subtleFg);
        sc.End();
        return;
    }
    if (nApps == 0) {
        Card(cx, y, cw, 156.f);
        Text(L"这个范围还没有打字记录", cx + t->padCard, y + t->padCard,
             cw - t->padCard * 2.f, 22.f, t->fsSection, t->cardFg, 0, 700);
        Text(L"开始打字后，这里会按应用显示字数、占比与每日趋势。",
             cx + t->padCard, y + t->padCard + 40.f, cw - t->padCard * 2.f, 18.f,
             t->fsBody, t->mutedFg);
        Text(L"只显示进程名与聚合计数，不保存输入内容。",
             cx + t->padCard, y + t->padCard + 66.f, cw - t->padCard * 2.f, 16.f,
             t->fsSmall, t->subtleFg);
        sc.End();
        return;
    }

    float dy = viewTop - sc.off;

    // ---- 左侧应用列表 ----
    auto DrawList = [&](float lx, float ly, float lw) {
        Card(lx, ly, lw, listH);
        Text(L"应用", lx + t->padCard, ly + t->padCard, lw * 0.5f, 20.f,
             t->fsSection, t->cardFg, 0, 700);
        wchar_t hd[64];
        swprintf_s(hd, L"按字数降序 · 共 %d 个", nApps);
        Text(hd, lx + t->padCard, ly + t->padCard + 21.f, lw - t->padCard * 2.f, 14.f,
             t->fsSmall, t->subtleFg);

        float rowY = ly + t->padCard + 42.f;
        for (int i = 0; i < nApps; ++i) {
            const AppStat& ap = a.apps[(size_t)i];
            float ry = rowY + (float)i * 50.f;
            bool sel = (a.selected == ap.name);
            bool hov = (s_appHoverRow == i);
            if (sel) {
                FillRound(lx + 6.f, ry + 2.f, lw - 12.f, 46.f, t->rMd, t->primarySoft);
                FillRound(lx + 6.f, ry + 12.f, 3.f, 26.f, 1.5f, t->primary);
            } else if (hov) {
                FillRound(lx + 6.f, ry + 2.f, lw - 12.f, 46.f, t->rMd, t->surface2);
            }
            float tx = lx + t->padCard + (sel ? 5.f : 0.f);
            float avail = lw - t->padCard * 2.f - (sel ? 5.f : 0.f);
            float rCol = 92.f;
            Text(ap.name.c_str(), tx, ry + 5.f, avail - rCol, 18.f, t->fsBody,
                 sel ? t->primary : t->cardFg, 0, 600);
            wchar_t cs[48];
            swprintf_s(cs, L"%s 字", FmtNum(ap.chars));
            Text(cs, lx + lw - t->padCard - rCol, ry + 5.f, rCol, 18.f, t->fsLabel,
                 sel ? t->primary : t->cardFg, 2, 600, true);
            int pct = shareDenom > 0
                ? (int)((double)ap.chars * 100.0 / (double)shareDenom + 0.5) : 0;
            long long avg = a.rangeDays > 0 ? ap.chars / a.rangeDays : 0;
            wchar_t l2[32], r2[64];
            swprintf_s(l2, L"占比 %d%%", pct);
            swprintf_s(r2, L"日均 %s 字", FmtNum(avg));
            Text(l2, tx, ry + 26.f, avail * 0.45f, 15.f, t->fsSmall, t->subtleFg);
            Text(r2, lx + lw - t->padCard - 120.f, ry + 26.f, 120.f, 15.f,
                 t->fsSmall, t->subtleFg, 2, 400);
            HitAdd(lx + 6.f, ry + 2.f, lw - 12.f, 46.f, kIdAppRowBase + i);
        }
    };

    // ---- 左下应用份额堆叠条 + 图例 ----
    auto DrawShare = [&](float lx, float ly, float lw) {
        Card(lx, ly, lw, shareH);
        Text(L"应用份额", lx + t->padCard, ly + t->padCard, lw - t->padCard * 2.f, 20.f,
             t->fsSection, t->cardFg, 0, 700);
        float bx = lx + t->padCard;
        float by = ly + t->padCard + 26.f;
        float bw = lw - t->padCard * 2.f;
        FillRound(bx, by, bw, 12.f, 4.f, t->muted);
        if (!slices.empty() && shareDenom > 0) {
            float x = bx;
            for (const auto& sl : slices) {
                float sw = (float)((double)sl.val * (double)bw / (double)shareDenom);
                if (sw >= 1.f)
                    FillRound(x, by, std::max(1.f, sw - 0.6f), 12.f, 3.f, sl.col);
                x += sw;
            }
        }
        float rowY = ly + t->padCard + 26.f + 12.f + 12.f;
        if (slices.empty()) {
            Text(L"暂无份额数据", lx + t->padCard, rowY, bw, 18.f, t->fsSmall, t->subtleFg);
            return;
        }
        for (size_t i = 0; i < slices.size(); ++i) {
            const Slice& sl = slices[i];
            float ry = rowY + (float)i * 20.f;
            FillEllipse(lx + t->padCard + 4.f, ry + 10.f, 3.5f, 3.5f, sl.col);
            Text(sl.name.c_str(), lx + t->padCard + 14.f, ry, bw - 14.f - 46.f, 18.f,
                 t->fsSmall, t->mutedFg);
            wchar_t ps[16];
            swprintf_s(ps, L"%d%%", sl.pct);
            Text(ps, lx + lw - t->padCard - 44.f, ry, 44.f, 18.f,
                 t->fsSmall, t->cardFg, 2, 600, true);
        }
    };

    // ---- 右侧选中应用详情 ----
    auto DrawRight = [&](float gx, float gy, float rw) {
        if (!hasSel) {
            Card(gx, gy, rw, 250.f);
            Text(L"选择一个应用查看明细", gx + t->padCard, gy + t->padCard + 4.f,
                 rw - t->padCard * 2.f, 24.f, t->fsSection, t->cardFg, 0, 700);
            Text(L"点击左侧应用查看每日趋势与统计明细。",
                 gx + t->padCard, gy + t->padCard + 40.f, rw - t->padCard * 2.f, 18.f,
                 t->fsBody, t->mutedFg);
            Text(L"右侧展示每日字数、上屏、键盘直通、密码框跳过与粘贴参考。",
                 gx + t->padCard, gy + t->padCard + 66.f, rw - t->padCard * 2.f, 16.f,
                 t->fsSmall, t->subtleFg);
            Text(L"只显示进程名与聚合计数，不读取输入内容或窗口标题。",
                 gx + t->padCard, gy + t->padCard + 90.f, rw - t->padCard * 2.f, 16.f,
                 t->fsSmall, t->subtleFg);
            return;
        }
        if (!detailOk) {
            Card(gx, gy, rw, 160.f);
            Text(L"正在读取应用详情…", gx + t->padCard, gy + t->padCard + 6.f,
                 rw - t->padCard * 2.f, 20.f, t->fsBody, t->mutedFg);
            Text(L"读取完成后会显示每日趋势与上屏、直通、粘贴参考等统计。",
                 gx + t->padCard, gy + t->padCard + 32.f, rw - t->padCard * 2.f, 16.f,
                 t->fsSmall, t->subtleFg);
            return;
        }
        const AppDetailInfo& d = a.detail;

        // 头部：字母图标 + 进程名 + 范围总字数 / 日均 / 粘贴参考
        Card(gx, gy, rw, headerH);
        float ix = gx + t->padCard, iy = gy + t->padCard + 4.f;
        FillRound(ix, iy, 44.f, 44.f, 10.f, t->primarySoft);
        wchar_t letter[2] = { L'?', 0 };
        if (!d.name.empty()) {
            wchar_t c = d.name[0];
            if (c >= L'a' && c <= L'z') c = (wchar_t)(c - 32);
            letter[0] = c;
        }
        Text(letter, ix, iy, 44.f, 44.f, t->fsSection, t->primary, 1, 700);

        float rightBlockW = 165.f;
        float rx = gx + rw - t->padCard - rightBlockW;
        float nx = ix + 44.f + 12.f;
        float nw = rx - 8.f - nx;
        if (nw < 40.f) nw = 40.f;
        Text(d.name.c_str(), nx, gy + t->padCard + 2.f, nw, 24.f,
             t->fsSection, t->cardFg, 0, 700);
        wchar_t rs[64];
        swprintf_s(rs, L"%s · %d 个自然日", kRanges[s_appRange], a.rangeDays);
        Text(rs, nx, gy + t->padCard + 29.f, nw, 16.f, t->fsSmall, t->subtleFg);

        wchar_t tot[48];
        swprintf_s(tot, L"%s 字", FmtNum(d.chars));
        Text(tot, rx, gy + t->padCard + 2.f, rightBlockW, 24.f, t->fsSection,
             t->cardFg, 2, 700, true);
        long long avg = a.rangeDays > 0 ? d.chars / a.rangeDays : 0;
        wchar_t sub2[96];
        swprintf_s(sub2, L"日均 %s 字 · 粘贴参考 %s", FmtNum(avg), FmtNum(d.bulk));
        Text(sub2, rx, gy + t->padCard + 29.f, rightBlockW, 16.f, t->fsSmall,
             t->mutedFg, 2, 400);

        // 每日趋势图
        float chx = gx, chy = gy + headerH + kGap;
        Card(chx, chy, rw, chartH);
        Text(L"每日趋势", chx + t->padCard, chy + t->padCard, rw * 0.45f, 20.f,
             t->fsSection, t->cardFg, 0, 700);
        wchar_t subd[128];
        if (!d.days.empty()) {
            wchar_t d0[32], d1[32];
            DayCn(d.days.front().day, d0, 32);
            DayCn(d.days.back().day, d1, 32);
            swprintf_s(subd, L"%s · %s — %s", kRanges[s_appRange], d0, d1);
        } else {
            wcscpy_s(subd, L"暂无每日记录");
        }
        Text(subd, chx + t->padCard, chy + t->padCard + 21.f,
             rw - t->padCard * 2.f, 14.f, t->fsSmall, t->subtleFg);
        wchar_t totc[64];
        swprintf_s(totc, L"合计 %s 字", FmtNum(d.chars));
        if (rw > 360.f)
            Text(totc, chx + rw - t->padCard - 150.f, chy + t->padCard, 150.f, 20.f,
                 t->fsSmall, t->mutedFg, 2, 400);

        float plotL = chx + t->padCard + 52.f;
        float plotR = chx + rw - t->padCard - 2.f;
        float plotT = chy + t->padCard + 62.f;
        float plotB = chy + chartH - t->padCard - 24.f;
        float pw = plotR - plotL, ph = plotB - plotT;
        int nd = (int)d.days.size();
        long long maxv = 0;
        for (const auto& di : d.days) if (di.chars > maxv) maxv = di.chars;
        if (pw > 50.f && ph > 30.f && nd > 0) {
            long long step = 1, top = 4;
            NiceScale(maxv, step, top);
            for (int i = 0; i <= 4; ++i) {
                long long val = step * (long long)(4 - i);
                float yy = plotT + ph * (float)i / 4.f;
                Text(FmtNum(val), chx + t->padCard, yy - 7.f, 44.f, 14.f,
                     t->fsMicro, t->subtleFg, 2, 400, true);
                Line(plotL, yy, plotR, yy, 1.f, i == 4 ? t->borderStrong : t->border);
            }
            float slot = pw / (float)nd;
            float barW = slot * 0.55f;
            if (barW > 28.f) barW = 28.f;
            if (barW < 1.f) barW = 1.f;
            bool showVal = (slot >= 28.f);
            int stride = 1;
            if (slot < 34.f) {
                stride = (int)ceil(34.f / slot);
                if (stride < 1) stride = 1;
            }
            s_appBars.assign((size_t)nd, BarHit());
            s_appBarCount = nd;
            for (int i = 0; i < nd; ++i) {
                const DayItem& di = d.days[(size_t)i];
                double frac = top > 0 ? (double)di.chars / (double)top : 0.0;
                if (frac < 0) frac = 0;
                if (frac > 1) frac = 1;
                float slotX = plotL + slot * (float)i;
                float cxb = slotX + slot * 0.5f;
                float bh = (float)(frac * (double)ph);
                float barTop = plotB - bh;
                bool hover = (s_hoverAppBar == i);
                bool isToday = (i == nd - 1);
                uint32_t col = hover ? t->primary : (isToday ? t->chartBarStrong : t->chartBar);
                if (di.chars > 0)
                    FillRound(cxb - barW * 0.5f, barTop, barW, bh,
                              barW * 0.5f > 4.f ? 4.f : barW * 0.5f, col);
                if (showVal) {
                    Text(FmtNum(di.chars), slotX, barTop - 18.f, slot, 14.f,
                         t->fsMicro, (isToday || hover) ? t->cardFg : t->subtleFg,
                         1, isToday ? 600 : 400, true);
                }
                if (nd <= 7) {
                    wchar_t lab[16];
                    if (isToday) wcscpy_s(lab, L"今天");
                    else WeekdayCn(di.day, lab, 16);
                    Text(lab, slotX, plotB + 7.f, slot, 14.f, t->fsMicro,
                         isToday ? t->primary : t->subtleFg, 1, isToday ? 600 : 400);
                } else if (((nd - 1 - i) % stride) == 0) {
                    wchar_t lab[16];
                    if (isToday) wcscpy_s(lab, L"今天");
                    else DayShort(di.day, lab, 16);
                    float lwLabel = std::max(slot, 30.f);
                    Text(lab, cxb - lwLabel * 0.5f, plotB + 7.f, lwLabel, 14.f,
                         t->fsMicro, isToday ? t->primary : t->subtleFg, 1,
                         isToday ? 600 : 400);
                }
                BarHit& rec = s_appBars[(size_t)i];
                rec.x = slotX;
                rec.y = plotT - 20.f + dy;
                rec.w = slot;
                rec.h = ph + 40.f;
                rec.valid = true;
                rec.barTopScreen = barTop + dy;
                rec.centerX = cxb;
            }
        } else {
            s_appBarCount = 0;
            s_appBars.clear();
            Text(L"暂无每日记录", chx + t->padCard, chy + t->padCard + 60.f,
                 rw - t->padCard * 2.f, 20.f, t->fsBody, t->mutedFg);
        }

        // 底部 4 张统计卡（2×2）：上屏 / 键盘直通 / 密码框跳过 / 粘贴参考
        const wchar_t* kLabels[4] = { L"上屏", L"键盘直通", L"密码框跳过", L"粘贴参考" };
        const wchar_t* kUnits[4]  = { L"字", L"字", L"次", L"字" };
        const wchar_t* kSubs[4]   = { L"输入法上屏并确认", L"键盘直接输入",
                                      L"检测到密码框跳过", L"不计入打字量" };
        const long long vals[4] = { d.commit, d.passthru, d.pwdSkip, d.bulk };
        float sy = chy + chartH + kGap;
        float cardW = (rw - 12.f) / 2.f;
        for (int i = 0; i < 4; ++i) {
            float x = gx + (float)(i % 2) * (cardW + 12.f);
            float yy = sy + (float)(i / 2) * (statH + 12.f);
            Card(x, yy, cardW, statH);
            float p = 12.f;
            Text(kLabels[i], x + p, yy + 12.f, cardW - p * 2.f, 16.f,
                 t->fsLabel, t->mutedFg, 0, 600);
            wchar_t vv[48];
            swprintf_s(vv, L"%s %s", FmtNum(vals[i]), kUnits[i]);
            Text(vv, x + p, yy + 28.f, cardW - p * 2.f, 26.f, 20.f,
                 t->cardFg, 0, 700, true);
            Text(kSubs[i], x + p, yy + 55.f, cardW - p * 2.f, 16.f,
                 t->fsSmall, t->subtleFg);
        }
    };

    if (twoCol) {
        DrawList(cx, y, leftW);
        DrawShare(cx, y + listH + kGap, leftW);
        DrawRight(cx + leftW + kGap, y, rightW);
    } else {
        float yy = y;
        DrawList(cx, yy, cw);
        yy += listH + kGap;
        DrawShare(cx, yy, cw);
        yy += shareH + kGap;
        DrawRight(cx, yy, cw);
    }

    sc.End();

    // 悬停 tooltip（屏幕坐标，绘制在最上层）
    if (hasSel && detailOk && s_hoverAppBar >= 0 &&
        s_hoverAppBar < s_appBarCount &&
        s_hoverAppBar < (int)a.detail.days.size() &&
        s_hoverAppBar < (int)s_appBars.size()) {
        const BarHit& b = s_appBars[(size_t)s_hoverAppBar];
        if (b.valid) {
            const DayItem& di = a.detail.days[(size_t)s_hoverAppBar];
            wchar_t dcn[32], tip[96];
            DayCn(di.day, dcn, 32);
            bool isToday = (s_hoverAppBar == (int)a.detail.days.size() - 1);
            if (isToday) swprintf_s(tip, L"今天（%s）：%s 字", dcn, FmtNum(di.chars));
            else swprintf_s(tip, L"%s：%s 字", dcn, FmtNum(di.chars));
            float tw = TsD2D::TextWidth(tip, t->fsSmall, 600) + 22.f;
            if (tw > cw - 8.f) tw = cw - 8.f;
            float tx = b.centerX - tw * 0.5f;
            if (tx < cx + 4.f) tx = cx + 4.f;
            if (tx + tw > cx + cw - 4.f) tx = cx + cw - 4.f - tw;
            float ty = b.barTopScreen - 34.f;
            if (ty < s_appViewTop + 4.f) ty = s_appViewTop + 4.f;
            if (ty + 28.f > s_appViewBottom - 4.f) ty = s_appViewBottom - 4.f - 28.f;
            FillRound(tx, ty, tw, 28.f, t->rSm, t->popover);
            StrokeRound(tx, ty, tw, 28.f, t->rSm, 1.f, t->borderStrong);
            Text(tip, tx + 10.f, ty, tw - 20.f, 28.f, t->fsSmall, t->cardFg, 1, 600);
        }
    }
}

// ---------- 设置/隐私页绘制（第 5 轮） ----------
static std::wstring& FieldBuf(int f) {
    if (f == 1) return s_inWl;
    if (f == 2) return s_inRet;
    return s_inProxy;
}

static void ClearFieldErr(int f) {
    if (f == 1) s_wlErr.clear();
    else if (f == 2) s_retErr.clear();
}

static bool ValidateWlName(const std::wstring& raw, std::wstring& err, std::wstring& norm) {
    norm.clear();
    if (raw.empty()) { err = L"请输入进程名，如 chrome.exe"; return false; }
    for (wchar_t c0 : raw) {
        wchar_t c = c0;
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
        bool ok = (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') ||
                  c == L'.' || c == L'_' || c == L'-';
        if (!ok) { err = L"只能使用小写字母、数字、点、下划线、连字符"; return false; }
        norm.push_back(c);
    }
    if (norm.find(L'.') == std::wstring::npos) {
        err = L"需包含扩展名，例如 chrome.exe"; return false;
    }
    if (norm.size() > 31) {
        err = L"最多 31 个字符（服务端白名单上限）"; return false;
    }
    err.clear();
    return true;
}

static void DrawInputBox(float x, float y, float w, float h,
                         const std::wstring& buf, bool focus,
                         const wchar_t* placeholder, int id, int caret, float scrDy) {
    const Tok* t = Current();
    if (w < 12.f) return;
    FillRound(x, y, w, h, t->rSm, t->input);
    StrokeRound(x, y, w, h, t->rSm, focus ? 1.6f : 1.f,
                focus ? t->primary : t->border);
    const float px = t->fsBody;
    const float maxW = w - 18.f;
    if (buf.empty()) {
        Text(placeholder, x + 9.f, y, maxW, h, t->fsSmall, t->subtleFg);
    } else if (!focus) {
        Text(buf.c_str(), x + 9.f, y, maxW, h, px, t->foreground, 0, 400);
    } else {
        int cpos = caret;
        if (cpos < 0) cpos = 0;
        if (cpos > (int)buf.size()) cpos = (int)buf.size();
        float fullW = TsD2D::TextWidth(buf.c_str(), px, 400);
        size_t start = 0;
        if (fullW > maxW) {
            float sum = 0.f;
            size_t i = 0;
            while (i < buf.size()) {
                std::wstring one(1, buf[i]);
                float cw1 = TsD2D::TextWidth(one.c_str(), px, 400);
                if (sum + cw1 > maxW - 2.f) break;
                sum += cw1;
                ++i;
            }
            start = i;      // 只显示能放下的尾部，光标在末尾时可见
            if ((size_t)cpos < start) {
                start = (size_t)cpos;
                float s2 = 0.f;
                size_t j = start;
                while (j < buf.size()) {
                    std::wstring one(1, buf[j]);
                    float cw1 = TsD2D::TextWidth(one.c_str(), px, 400);
                    if (s2 + cw1 > maxW - 2.f) break;
                    s2 += cw1;
                    ++j;
                }
            }
        }
        std::wstring shown = buf.substr(start);
        if (start > 0) shown = L"…" + shown;
        Text(shown.c_str(), x + 9.f, y, maxW + 2.f, h, px, t->foreground, 0, 400);
        size_t preLen = (cpos > (int)start) ? (size_t)(cpos - (int)start) : 0;
        if (preLen > buf.size() - start) preLen = buf.size() - start;
        std::wstring pre = (start > 0 ? L"…" : L"") + buf.substr(start, preLen);
        float cw = TsD2D::TextWidth(pre.c_str(), px, 400);
        float cx = x + 9.f + cw;
        if (cx < x + 5.f) cx = x + 5.f;
        if (cx > x + w - 5.f) cx = x + w - 5.f;
        FillRect(cx, y + 7.f, 1.4f, h - 14.f, t->primary);
    }
    HitAdd(x, y, w, h, id);
    if (focus) {
        s_focusRectX = x;
        s_focusRectY = y + scrDy;
        s_focusRectH = h;
    }
}

static void DangerButton(float x, float y, float w, float h, const wchar_t* label, int id) {
    const Tok* t = Current();
    FillRound(x, y, w, h, t->rMd, t->errorSoft);
    StrokeRound(x, y, w, h, t->rMd, 1.f, t->errorBorder);
    Text(label, x, y, w, h, t->fsLabel, t->error, 1, 600);
    HitAdd(x, y, w, h, id);
}

static const wchar_t* kNewAppDesc[3] = {
    L"自动：所有应用自动纳入统计，不弹提醒",
    L"提醒：名单外应用会提醒，可点击加入白名单",
    L"仅名单：只统计白名单内应用，不弹提醒"
};
static const wchar_t* kNewAppShort[3] = { L"自动统计所有应用", L"新应用提醒", L"仅统计名单内应用" };

static float ChipsHeight(float w, float padL, const Tok* t) {
    float x = 0.f, total = 0.f, rowH = 24.f, gap = 6.f;
    for (int i = 0; i < TsMirrorCount(); ++i) {
        float cw = TsD2D::TextWidth(TsMirrorAt(i).name, t->fsSmall, 600) + 18.f;
        if (x > 0.f && x + cw > w) { x = 0.f; total += rowH + gap; }
        x += cw + gap;
    }
    return total + rowH;
}

void PaintSettings(float W, float H, const Tok* t) {
    const SettingsView& st = s_set;
    float cx = kSideW + kPad;
    float cy = kTopH + kPad;
    float cw = W - kSideW - kPad * 2.f;
    if (cw < 240.f) return;

    Text(L"设置", cx, cy - 2.f, cw * 0.45f, 24.f, t->fsTitle, t->foreground, 0, 700);
    Text(L"统计开关、白名单、更新、数据与权限；所有更改写入本机服务。",
         cx, cy + 26.f, cw, 18.f, t->fsSmall, t->mutedFg);

    float viewTop = cy + 48.f;
    float viewH = H - kStatusH - viewTop;
    s_setViewTop = viewTop;
    s_setViewBottom = H - kStatusH;
    if (viewH < 60.f) { s_setMaxOff = 0.f; return; }

    if (st.status == ST_LOADING || st.status == ST_SERVER_DOWN) {
        Scroll sc;
        sc.Begin(cx, viewTop, cw, viewH, 190.f);
        s_setOff = sc.off;
        s_setMaxOff = sc.maxOff;
        Card(cx, 0.f, cw, 176.f);
        if (st.status == ST_LOADING) {
            Text(L"正在读取设置…", cx + t->padCard, t->padCard, cw - t->padCard * 2.f, 22.f,
                 t->fsSection, t->cardFg, 0, 700);
            Text(L"正在读取本机统计服务的设置与白名单。",
                 cx + t->padCard, t->padCard + 36.f, cw - t->padCard * 2.f, 18.f,
                 t->fsBody, t->mutedFg);
        } else {
            Text(L"统计服务未运行", cx + t->padCard, t->padCard, cw - t->padCard * 2.f, 22.f,
                 t->fsSection, t->cardFg, 0, 700);
            Text(L"读不到设置与白名单；界面不会用旧值冒充当前状态。",
                 cx + t->padCard, t->padCard + 36.f, cw - t->padCard * 2.f, 18.f,
                 t->fsBody, t->mutedFg);
            Text(L"请确认 TypeStatLoader 正在运行，然后点「重试」。",
                 cx + t->padCard, t->padCard + 62.f, cw - t->padCard * 2.f, 18.f,
                 t->fsBody, t->mutedFg);
            Text(L"界面只读本机 127.0.0.1；服务恢复后会自动接上，无需重装。",
                 cx + t->padCard, t->padCard + 88.f, cw - t->padCard * 2.f, 16.f,
                 t->fsSmall, t->subtleFg);
            Button(cx + t->padCard, t->padCard + 118.f, 88.f, 32.f, L"重试", kIdRetry, true);
            Button(cx + t->padCard + 98.f, t->padCard + 118.f, 104.f, 32.f,
                   L"查看启动方式", kIdBannerHelp, false);
        }
        sc.End();
        return;
    }

    // 错误提示条占用视口上方独立一条（不覆盖滚动内容）；滚动区域从它下方开始。
    const float errH = st.error.empty() ? 0.f : 46.f;
    const float bodyTop = viewTop + errH;
    viewH = H - kStatusH - bodyTop;
    if (viewH < 60.f) { s_setMaxOff = 0.f; return; }

    const bool twoCol = cw >= 640.f;
    const float gapX = 14.f, gap = 14.f;
    const float colW = twoCol ? floorf((cw - gapX) * 0.5f + 0.5f) : cw;
    const float rightX = twoCol ? (cx + colW + gapX) : cx;
    const float p = t->padCard;

    const int nWl = (int)st.whitelist.size();
    const float hStat = 254.f;
    const float hWl = 120.f + (float)nWl * 42.f + (nWl == 0 ? 64.f : 0.f);
    const float hTray = 144.f;

    const bool downloading = (st.upd.phase == 4);
    const float actYOff = downloading ? 110.f : 102.f;
    const float netYOff = actYOff + 40.f;
    const float chipsH = ChipsHeight(colW - p * 2.f, p, t);
    float hUpd;
    if (s_netOpen) {
        float proxyY = netYOff + 22.f + chipsH + 8.f;
        hUpd = proxyY + 32.f + 18.f + 14.f;
    } else {
        hUpd = netYOff + 18.f + 14.f;
    }
    const float hData = 368.f;

    float checksH = st.selfcheckRan ? ((float)st.checks.size() * 36.f) : 24.f;
    float sacTitleY = 142.f + checksH + 10.f;
    float sacLinesY = sacTitleY + 30.f;
    float limTitleY = sacLinesY + 90.f + 10.f;
    float limLinesY = limTitleY + 22.f;
    const float hPerm = limLinesY + 72.f + 14.f;

    const float leftH = hStat + gap + hWl + gap + hTray;
    const float rightH = hUpd + gap + hData + gap + hPerm;
    const float singleH = hStat + gap + hWl + gap + hTray + gap +
                          hUpd + gap + hData + gap + hPerm;
    const float contentH = (twoCol ? std::max(leftH, rightH) : singleH) + 8.f;
    const float maxOff = contentH > viewH ? (contentH - viewH) : 0.f;

    float statY, wlY, trayY, updY, dataY, permY;
    if (twoCol) {
        float yl = 0.f;
        statY = yl; yl += hStat + gap;
        wlY = yl;   yl += hWl + gap;
        trayY = yl;
        float yr = 0.f;
        updY = yr;  yr += hUpd + gap;
        dataY = yr; yr += hData + gap;
        permY = yr;
    } else {
        float y = 0.f;
        statY = y; y += hStat + gap;
        wlY = y;   y += hWl + gap;
        trayY = y; y += hTray + gap;
        updY = y;  y += hUpd + gap;
        dataY = y; y += hData + gap;
        permY = y;
    }

    if (s_setAnchor) {
        float ay = statY;
        if (s_setAnchor == 1) ay = wlY;
        else if (s_setAnchor == 2) ay = dataY;
        else if (s_setAnchor == 3) ay = dataY + 240.f;
        else if (s_setAnchor == 4) ay = permY - 4.f;
        else if (s_setAnchor == 5) ay = permY + sacTitleY - 8.f;
        s_setOff = ay - 4.f;
        if (s_setOff < 0.f) s_setOff = 0.f;
        if (s_setOff > maxOff) s_setOff = maxOff;
        s_setAnchor = 0;
    }
    if (s_setOff < 0.f) s_setOff = 0.f;
    if (s_setOff > maxOff) s_setOff = maxOff;

    Scroll sc;
    sc.off = s_setOff;
    sc.Begin(cx, bodyTop, cw, viewH, contentH);
    s_setOff = sc.off;
    s_setMaxOff = sc.maxOff;
    const float scrDy = bodyTop - sc.off;

    // ---------- 统计与启动 ----------
    {
        float x = cx, y = statY, w = colW;
        Card(x, y, w, hStat);
        Text(L"统计与启动", x + p, y + 14.f, w - p * 2.f, 20.f, t->fsSection, t->cardFg, 0, 700);
        Text(L"开关立即生效并同步顶部徽章与状态栏", x + p, y + 34.f, w - p * 2.f, 16.f,
             t->fsSmall, t->subtleFg);

        float row1 = y + 58.f;
        Text(L"暂停统计", x + p, row1, w - p * 2.f - 48.f, 20.f, t->fsBody, t->cardFg, 0, 600);
        Text(L"暂停期间按键不计入；已有数据仍可查看", x + p, row1 + 19.f, w - p * 2.f - 48.f, 16.f,
             t->fsSmall, t->subtleFg);
        Switch(x + w - p - 36.f, row1 + 1.f, st.paused, kIdSetPause);

        float row2 = y + 110.f;
        Text(L"开机自启", x + p, row2, w - p * 2.f - 48.f, 20.f, t->fsBody, t->cardFg, 0, 600);
        const wchar_t* amode = L"未启用";
        if (st.autostart) {
            if (st.autostartMode == L"task") amode = L"已启用 · 计划任务（最高权限）";
            else amode = L"已启用 · 登录自启（当前用户）";
        }
        Text(amode, x + p, row2 + 19.f, w - p * 2.f - 48.f, 16.f, t->fsSmall, t->subtleFg);
        Switch(x + w - p - 36.f, row2 + 1.f, st.autostart, kIdSetAuto);

        float nrow = y + 162.f;
        Text(L"新应用处理", x + p, nrow, w - p * 2.f, 20.f, t->fsBody, t->cardFg, 0, 600);
        static const wchar_t* kSeg[3] = { L"自动", L"提醒", L"仅名单" };
        Segmented(x + p, y + 184.f, w - p * 2.f, 30.f, kSeg, 3, st.newapp, kIdSetNewBase);
        Text(kNewAppDesc[st.newapp < 0 ? 0 : (st.newapp > 2 ? 2 : st.newapp)],
             x + p, y + 220.f, w - p * 2.f, 16.f, t->fsSmall, t->subtleFg);
    }

    // ---------- 统计的应用（白名单） ----------
    {
        float x = cx, y = wlY, w = colW;
        Card(x, y, w, hWl);
        Text(L"统计的应用", x + p, y + 14.f, w - p * 2.f, 20.f, t->fsSection, t->cardFg, 0, 700);
        wchar_t sub[96];
        swprintf_s(sub, L"白名单 · %d 个；只统计名单内/外由上方模式决定", nWl);
        Text(sub, x + p, y + 34.f, w - p * 2.f, 16.f, t->fsSmall, t->subtleFg);

        float cur = y + 56.f;
        if (nWl == 0) {
            FillRound(x + p, cur, w - p * 2.f, 56.f, t->rSm, t->warningSoft);
            StrokeRound(x + p, cur, w - p * 2.f, 56.f, t->rSm, 1.f, t->warningBorder);
            Text(L"白名单为空", x + p + 10.f, cur + 6.f, w - p * 2.f - 20.f, 18.f,
                 t->fsSmall, t->warning, 0, 700);
            const wchar_t* wtxt = L"仅名单模式：不会统计任何应用。";
            if (st.newapp == 0) wtxt = L"自动模式：仍会统计所有应用，名单可为空。";
            else if (st.newapp == 1) wtxt = L"提醒模式：名单外应用只提醒、不计数。";
            Text(wtxt, x + p + 10.f, cur + 27.f, w - p * 2.f - 20.f, 18.f,
                 t->fsMicro, t->warning);
            cur += 64.f;
        }

        for (int i = 0; i < nWl; ++i) {
            float ry = cur + (float)i * 42.f;
            const std::wstring& full = st.whitelist[(size_t)i];
            std::wstring disp = full;
            if (disp.size() > 4 && disp.compare(disp.size() - 4, 4, L".exe") == 0)
                disp.resize(disp.size() - 4);
            FillRound(x + p, ry, 28.f, 28.f, t->rSm, t->primarySoft);
            wchar_t letter[2] = { L'?', 0 };
            if (!full.empty()) {
                wchar_t c = full[0];
                if (c >= L'a' && c <= L'z') c = (wchar_t)(c - 32);
                letter[0] = c;
            }
            Text(letter, x + p, ry, 28.f, 28.f, t->fsLabel, t->primary, 1, 700);
            float tx = x + p + 36.f;
            float removeW = 48.f;
            float avail = (x + w - p - removeW - 8.f) - tx;
            Text(disp.c_str(), tx, ry - 1.f, avail, 18.f, t->fsBody, t->cardFg, 0, 600);
            std::wstring sub2 = L"进程名 · " + full;
            Text(sub2.c_str(), tx, ry + 15.f, avail, 14.f, t->fsMicro, t->subtleFg);
            float rbx = x + w - p - removeW, rby = ry + 1.f;
            FillRound(rbx, rby, removeW, 26.f, t->rSm, t->surface2);
            StrokeRound(rbx, rby, removeW, 26.f, t->rSm, 1.f, t->border);
            Text(L"移除", rbx, rby, removeW, 26.f, t->fsSmall, t->error, 1, 400);
            HitAdd(rbx, rby, removeW, 26.f, kIdWlRemoveB + i);
        }

        float inputY = cur + (float)nWl * 42.f + 6.f;
        float addW = 76.f;
        float inW = w - p * 2.f - addW - 8.f;
        DrawInputBox(x + p, inputY, inW, 32.f, s_inWl, s_focus == 1,
                     L"进程名，如 chrome.exe", kIdWlInput, s_caret, scrDy);
        Button(x + w - p - addW, inputY, addW, 32.f, L"添加", kIdWlAdd, true);
        if (!s_wlErr.empty())
            Text(s_wlErr.c_str(), x + p, inputY + 34.f, w - p * 2.f, 16.f,
                 t->fsSmall, t->error);
        else
            Text(L"自动转小写；允许小写字母、数字、点、下划线、连字符",
                 x + p, inputY + 34.f, w - p * 2.f, 16.f, t->fsSmall, t->subtleFg);
    }

    // ---------- 托盘与通知（摘要） ----------
    {
        float x = cx, y = trayY, w = colW;
        Card(x, y, w, hTray);
        Text(L"托盘与通知", x + p, y + 14.f, w - p * 2.f, 20.f, t->fsSection, t->cardFg, 0, 700);
        Text(L"原生托盘图标与气泡；托盘菜单只保留轻入口", x + p, y + 34.f, w - p * 2.f, 16.f,
             t->fsSmall, t->subtleFg);
        wchar_t l1[160], l2[160];
        swprintf_s(l1, L"当前模式：%s · 白名单 %d 个 · %s",
                   kNewAppShort[st.newapp < 0 ? 0 : (st.newapp > 2 ? 2 : st.newapp)], nWl,
                   st.status == ST_PAUSED ? L"已暂停" : L"统计中");
        const wchar_t* notify = L"未启用提醒：名单外应用首次打字时提醒，每个应用每次运行一次";
        if (st.newapp == 0) notify = L"未启用提醒：自动模式不提醒，所有应用都统计";
        else if (st.newapp == 2) notify = L"未启用提醒：仅名单模式不提醒，名单外不统计";
        wcscpy_s(l2, notify);
        Text(l1, x + p, y + 56.f, w - p * 2.f, 18.f, t->fsSmall, t->mutedFg);
        Text(L"左键：打开统计窗口；右键：添加当前应用 / 查看统计 / 退出",
             x + p, y + 78.f, w - p * 2.f, 18.f, t->fsSmall, t->subtleFg);
        Text(l2, x + p, y + 100.f, w - p * 2.f, 18.f, t->fsMicro, t->subtleFg);
        const wchar_t* l4 = st.newapp == 1
            ? L"点击气泡直接加入白名单并反馈；不读取窗口标题或输入内容"
            : L"气泡提醒未开启；可在托盘右键菜单手动添加当前未启用应用";
        Text(l4, x + p, y + 119.f, w - p * 2.f, 16.f, t->fsMicro, t->subtleFg);
    }

    // ---------- 软件更新 ----------
    {
        float x = rightX, y = updY, w = colW;
        Card(x, y, w, hUpd);
        Text(L"软件更新", x + p, y + 14.f, w - p * 2.f - 92.f, 20.f, t->fsSection, t->cardFg, 0, 700);

        // 当前版本 + 内测未签名徽章
        std::wstring verline = L"当前版本 v0.6.0";
        Text(verline.c_str(), x + p, y + 34.f, 120.f, 16.f, t->fsSmall, t->subtleFg);
        float vw = TsD2D::TextWidth(verline.c_str(), t->fsSmall, 400) + 8.f;
        float bw = TsD2D::TextWidth(L"内测 · 未签名", t->fsMicro, 600) + 16.f;
        if (p + vw + bw < w - p) Badge(x + p + vw, y + 33.f, L"内测 · 未签名", t->warning, t->warningSoft);

        // 检查更新按钮（进行中禁用）
        if (st.upd.busy) {
            FillRound(x + w - p - 78.f, y + 12.f, 78.f, 26.f, t->rMd, t->surface2);
            StrokeRound(x + w - p - 78.f, y + 12.f, 78.f, 26.f, t->rMd, 1.f, t->border);
            Text(L"处理中…", x + w - p - 78.f, y + 12.f, 78.f, 26.f, t->fsSmall, t->subtleFg, 1);
        } else {
            Button(x + w - p - 78.f, y + 12.f, 78.f, 26.f, L"检查更新", kIdUpdCheck, false);
        }

        std::wstring mainText, detail;
        uint32_t mainColor = t->cardFg;
        switch (st.upd.phase) {
        case 1:
            mainText = L"正在检查更新…";
            detail = st.upd.stage.empty() ? L"正在获取更新清单" : st.upd.stage;
            break;
        case 2:
            mainText = L"已是最新版本";
            mainColor = t->success;
            detail = L"当前 v0.6.0，无需更新";
            break;
        case 3:
            mainText = L"发现新版本 v" + st.upd.ver;
            mainColor = t->primary;
            detail = st.upd.changelog.empty() ? L"包含最新改进，建议更新" : st.upd.changelog;
            break;
        case 4: {
            mainText = L"正在下载 v" + st.upd.ver;
            if (st.upd.pct > 0) {
                wchar_t b[128];
                auto sz = [](unsigned long long by, wchar_t* o, size_t n) {
                    if (by >= 1024ull * 1024ull) swprintf_s(o, n, L"%.1f MB", (double)by / 1048576.0);
                    else if (by >= 1024ull) swprintf_s(o, n, L"%.0f KB", (double)by / 1024.0);
                    else swprintf_s(o, n, L"%llu B", by);
                };
                wchar_t s1[32], s2[32];
                sz(st.upd.got, s1, 32); sz(st.upd.size, s2, 32);
                swprintf_s(b, L"%d%% · %s / %s", st.upd.pct / 10, s1, s2);
                detail = b;
                if (st.upd.attemptMirror > 0) detail += L" · 使用镜像重试";
            } else {
                detail = st.upd.stage;
            }
            break;
        }
        case 5:
            mainText = L"下载完成，正在重启安装…";
            mainColor = t->success;
            detail = L"窗口会自动关闭，安装完成后重新打开";
            break;
        case 6:
            mainText = st.upd.err.empty() ? L"更新失败" : st.upd.err;
            mainColor = t->error;
            detail = L"可重试/调网络/发布页；已安装版本不受影响";
            break;
        default:
            mainText = L"尚未检查更新";
            detail = L"每天首次启动自动检查；也可手动检查，需联网读取清单";
            break;
        }
        // 单行化 detail（去换行）
        while (!detail.empty() && (detail.back() == L'\n' || detail.back() == L'\r')) detail.pop_back();
        Text(mainText.c_str(), x + p, y + 56.f, w - p * 2.f, 20.f, t->fsBody, mainColor, 0, 600);
        Text(detail.c_str(), x + p, y + 78.f, w - p * 2.f, 16.f, t->fsSmall, t->subtleFg);
        if (downloading) {
            Progress(x + p, y + 98.f, w - p * 2.f, (float)st.upd.pct / 1000.f);
        }

        float ay = y + actYOff;
        if (st.upd.phase == 3 && !st.upd.busy) {
            Button(x + w - p - 76.f, ay, 76.f, 28.f, L"立即更新", kIdUpdGo, true);
        } else if (st.upd.phase == 6 && !st.upd.busy) {
            Button(x + w - p - 76.f, ay, 76.f, 28.f, L"重试更新", kIdUpdGo, true);
        }
        Button(x + p, ay, 76.f, 28.f, s_netOpen ? L"收起网络" : L"网络设置", kIdUpdNet, false);
        if (w > 330.f)
            Button(x + p + 82.f, ay, 68.f, 28.f, L"发布页", kIdUpdPage, false);

        // 网络配置（真实配置）
        float netY = y + netYOff;
        std::wstring mirrorName = L"gh-proxy";
        for (int i = 0; i < TsMirrorCount(); ++i)
            if (st.mirror == TsMirrorAt(i).id) mirrorName = TsMirrorAt(i).name;
        std::wstring proxyTxt = st.proxy.empty() ? L"系统代理" : st.proxy;
        std::wstring netline = L"更新镜像：" + mirrorName + L" · 代理：" + proxyTxt;
        Text(netline.c_str(), x + p, netY, w - p * 2.f, 16.f, t->fsSmall, t->mutedFg);

        if (s_netOpen) {
            float chipsY = netY + 22.f;
            float cxp = x + p;
            float maxX = x + w - p;
            for (int i = 0; i < TsMirrorCount(); ++i) {
                const wchar_t* nm = TsMirrorAt(i).name;
                float cw2 = TsD2D::TextWidth(nm, t->fsSmall, 600) + 18.f;
                if (cxp > x + p && cxp + cw2 > maxX) { cxp = x + p; chipsY += 30.f; }
                bool sel = (st.mirror == TsMirrorAt(i).id);
                FillRound(cxp, chipsY, cw2, 24.f, t->rSm,
                          sel ? t->primarySoft : t->input);
                StrokeRound(cxp, chipsY, cw2, 24.f, t->rSm, 1.f,
                            sel ? t->primary : t->border);
                Text(nm, cxp, chipsY, cw2, 24.f, t->fsSmall,
                     sel ? t->primary : t->cardFg, 1, sel ? 600 : 400);
                HitAdd(cxp, chipsY, cw2, 24.f, kIdMirrorB + i);
                cxp += cw2 + 6.f;
            }
            float proxyY = netY + 22.f + chipsH + 8.f;
            float saveW = 52.f;
            float pinW = w - p * 2.f - saveW - 8.f;
            DrawInputBox(x + p, proxyY, pinW, 30.f, s_inProxy, s_focus == 3,
                         L"HTTP 代理 host:port（留空用系统）", kIdNetProxy, s_caret, scrDy);
            Button(x + w - p - saveW, proxyY, saveW, 30.f, L"保存", kIdNetSave, true);
            Text(L"仅用于更新请求；代理仅支持 host:port", x + p, proxyY + 32.f,
                 w - p * 2.f, 16.f, t->fsMicro, t->subtleFg);
        }
    }

    // ---------- 数据与隐私 ----------
    {
        float x = rightX, y = dataY, w = colW;
        Card(x, y, w, hData);
        Text(L"数据与隐私", x + p, y + 14.f, w - p * 2.f, 20.f, t->fsSection, t->cardFg, 0, 700);
        Text(L"只保存聚合计数与进程名，不保存输入内容", x + p, y + 34.f, w - p * 2.f, 16.f,
             t->fsSmall, t->subtleFg);

        Text(L"数据位置（只读）", x + p, y + 56.f, w - p * 2.f, 16.f, t->fsSmall, t->mutedFg);
        FillRound(x + p, y + 74.f, w - p * 2.f, 30.f, t->rSm, t->input);
        StrokeRound(x + p, y + 74.f, w - p * 2.f, 30.f, t->rSm, 1.f, t->border);
        Text(st.dataDir.empty() ? L"--" : st.dataDir.c_str(), x + p + 9.f, y + 74.f,
             w - p * 2.f - 18.f, 30.f, t->fsSmall, t->cardFg);
        Text(L"events.dat 事件 · stats.db 聚合 · server.json 端口令牌",
             x + p, y + 108.f, w - p * 2.f, 14.f, t->fsMicro, t->subtleFg);

        Text(L"数据保留期", x + p, y + 132.f, w - p * 2.f - 90.f, 18.f, t->fsBody,
             t->cardFg, 0, 600);
        Text(L"30–3650 天", x + w - p - 90.f, y + 132.f, 90.f, 18.f, t->fsSmall,
             t->subtleFg, 2);

        static const int kDays[4] = { 90, 180, 365, 730 };
        static const wchar_t* kDayLbl[4] = { L"90 天", L"180 天", L"365 天", L"730 天" };
        int selPreset = -1;
        for (int i = 0; i < 4; ++i) if (st.retentionDays == kDays[i]) selPreset = i;
        Segmented(x + p, y + 156.f, w - p * 2.f, 30.f, kDayLbl, 4, selPreset, kIdRetBase);

        float applyW = 56.f;
        float retInW = (w - p * 2.f) < 260.f ? 84.f : 100.f;
        DrawInputBox(x + p, y + 192.f, retInW, 30.f, s_inRet, s_focus == 2,
                     L"自定义天数", kIdRetInput, s_caret, scrDy);
        Button(x + p + retInW + 8.f, y + 192.f, applyW, 30.f, L"应用", kIdRetApply, true);
        if (!s_retErr.empty())
            Text(s_retErr.c_str(), x + p + retInW + applyW + 16.f, y + 192.f,
                 w - p * 2.f - retInW - applyW - 16.f, 30.f, t->fsSmall, t->error);
        else
            Text(L"自定义 30–3650 天", x + p + retInW + applyW + 16.f, y + 192.f,
                 w - p * 2.f - retInW - applyW - 16.f, 30.f, t->fsSmall, t->subtleFg);
        Line(x + p, y + 250.f, x + w - p, y + 250.f, 1.f, t->border);

        DangerButton(x + p, y + 264.f, 142.f, 30.f, L"清空统计数据…", kIdClear);
        Text(L"删除 events.dat 与 stats.db 中的全部统计记录",
             x + p, y + 306.f, w - p * 2.f, 16.f, t->fsSmall, t->mutedFg);
        Text(L"保留白名单、保留期与其他设置；不可恢复",
             x + p, y + 324.f, w - p * 2.f, 16.f, t->fsSmall, t->mutedFg);
        Text(L"卸载默认保留数据，仅卸载脚本加 -PurgeData 才一并删除",
             x + p, y + 342.f, w - p * 2.f, 20.f, t->fsMicro, t->subtleFg);
    }

    // ---------- 权限与兼容 ----------
    {
        float x = rightX, y = permY, w = colW;
        Card(x, y, w, hPerm);
        Text(L"权限与兼容", x + p, y + 14.f, w - p * 2.f, 20.f, t->fsSection, t->cardFg, 0, 700);
        Text(L"加载器权限状态、权限自检、SAC 与已知限制", x + p, y + 34.f,
             w - p * 2.f, 16.f, t->fsSmall, t->subtleFg);

        const wchar_t* loadSt = L"加载器未运行";
        uint32_t lfg = t->error, lbg = t->errorSoft;
        if (st.loaderRunning) {
            if (st.loaderElevated) { loadSt = L"运行中 · 已提权"; lfg = t->success; lbg = t->successSoft; }
            else { loadSt = L"运行中 · 普通权限"; lfg = t->warning; lbg = t->warningSoft; }
        }
        Text(L"加载器权限", x + p, y + 56.f, w - p * 2.f - 140.f, 20.f, t->fsBody,
             t->cardFg, 0, 600);
        float bw = TsD2D::TextWidth(loadSt, t->fsMicro, 600) + 16.f;
        if (w > bw + p * 2.f + 70.f)
            Badge(x + w - p - bw, y + 58.f, loadSt, lfg, lbg);
        wchar_t uiTxt[192];
        if (st.permLow)
            swprintf_s(uiTxt, L"当前界面：管理员 · 加载器权限不足：管理员应用不会被统计");
        else
            swprintf_s(uiTxt, L"当前界面：%s · %s", st.uiElevated ? L"管理员" : L"普通权限",
                       st.loaderDetail.empty() ? L"自检读取本机进程与令牌" : st.loaderDetail.c_str());
        Text(uiTxt, x + p, y + 78.f, w - p * 2.f, 16.f, t->fsSmall, t->subtleFg);

        Button(x + p, y + 102.f, 92.f, 28.f, L"权限自检", kIdSelfCheck, false);
        Text(L"真实检测服务、加载器、权限、数据目录与配置",
             x + p + 100.f, y + 102.f, w - p * 2.f - 100.f, 28.f, t->fsSmall, t->subtleFg);

        float cy2 = y + 142.f;
        if (!st.selfcheckRan) {
            Text(L"尚未自检", x + p, cy2, w - p * 2.f, 20.f, t->fsSmall, t->subtleFg);
        } else {
            for (size_t i = 0; i < st.checks.size(); ++i) {
                const CheckItem& ci = st.checks[i];
                float ry = cy2 + (float)i * 36.f;
                FillEllipse(x + p + 4.f, ry + 9.f, 3.5f, 3.5f, ci.ok ? t->success : t->error);
                Text(ci.label.c_str(), x + p + 14.f, ry, 74.f, 18.f, t->fsSmall,
                     t->cardFg, 0, 600);
                Text(ci.detail.c_str(), x + p + 92.f, ry, w - p * 2.f - 92.f, 18.f,
                     t->fsSmall, ci.ok ? t->mutedFg : t->error);
            }
        }

        // SAC 真实系统状态 + 安全中心入口（第 6 轮）
        const float sacBtnW = 92.f;
        Button(x + w - p - sacBtnW, y + sacTitleY - 2.f, sacBtnW, 24.f,
               L"打开安全中心", kIdSacOpen, false);
        Text(L"SAC（智能应用控制）", x + p, y + sacTitleY, w - p * 2.f - sacBtnW - 8.f, 20.f,
             t->fsBody, t->cardFg, 0, 600);
        const wchar_t* sacNow = L"当前：未检测到";
        uint32_t sacFg = t->subtleFg;
        if (st.sacState == 1) { sacNow = L"当前：强制开启"; sacFg = t->error; }
        else if (st.sacState == 2) { sacNow = L"当前：评估模式"; sacFg = t->warning; }
        else if (st.sacState == 0) { sacNow = L"当前：已关闭"; sacFg = t->success; }
        Text(sacNow, x + p + 148.f, y + sacTitleY + 1.f, w - p * 2.f - 148.f - sacBtnW - 8.f, 18.f,
             t->fsMicro, sacFg, 0, 600);
        static const wchar_t* kSac[5] = {
            L"本工具未签名；SAC 强制模式会拦截未签名程序。",
            L"关闭路径：安全中心 → 应用和浏览器控制 → 智能应用控制",
            L"注意：评估模式不可手动进入；关闭后旧版系统无法恢复，",
            L"需重置/重装（24H2 新版本可重新开启）；无单应用例外。",
            L"关闭后计数、入库与界面均不依赖签名，可正常使用。"
        };
        for (int i = 0; i < 5; ++i)
            Text(kSac[i], x + p, y + sacLinesY + (float)i * 18.f, w - p * 2.f, 18.f,
                 t->fsSmall, t->mutedFg);

        Text(L"已知限制", x + p, y + limTitleY, w - p * 2.f, 20.f, t->fsBody, t->cardFg, 0, 600);
        static const wchar_t* kLim[4] = {
            L"· 仅支持 64 位宿主进程，32 位应用不计数",
            L"· 依赖微软拼音行为，其他输入法需另行核对",
            L"· 加载器权限必须 ≥ 宿主，管理员应用需提权加载器",
            L"· 内测未签名；SmartScreen / SAC 可能拦截"
        };
        for (int i = 0; i < 4; ++i)
            Text(kLim[i], x + p, y + limLinesY + (float)i * 18.f, w - p * 2.f, 18.f,
                 t->fsSmall, t->mutedFg);
    }

    sc.End();
    // 错误提示条固定在内容视口上方独立区域（不覆盖卡片/滚动内容）
    if (!st.error.empty()) {
        FillRound(cx, viewTop, cw, 38.f, t->rMd, t->errorSoft);
        StrokeRound(cx, viewTop, cw, 38.f, t->rMd, 1.f, t->errorBorder);
        Text(st.error.c_str(), cx + 12.f, viewTop, cw - 24.f, 38.f, t->fsSmall, t->error, 0, 600);
    }
}

// ---------- 隐私说明页（第 5 轮） ----------
static void ArrowV(float cxp, float y1, float y2, const Tok* t) {
    Line(cxp, y1, cxp, y2, 1.2f, t->borderStrong);
    D2D1_POINT_2F pts[3] = {
        { cxp - 4.f, y2 - 5.f }, { cxp, y2 }, { cxp + 4.f, y2 - 5.f }
    };
    Polyline(pts, 3, 1.2f, t->borderStrong);
}

static void ArrowH(float x1, float x2, float cyp, const Tok* t) {
    Line(x1, cyp, x2, cyp, 1.2f, t->borderStrong);
    D2D1_POINT_2F pts[3] = {
        { x2 - 5.f, cyp - 4.f }, { x2, cyp }, { x2 - 5.f, cyp + 4.f }
    };
    Polyline(pts, 3, 1.2f, t->borderStrong);
}

void PaintPrivacy(float W, float H, const Tok* t) {
    const SettingsView& st = s_set;
    float cx = kSideW + kPad;
    float cy = kTopH + kPad;
    float cw = W - kSideW - kPad * 2.f;
    if (cw < 240.f) return;

    Text(L"隐私说明", cx, cy - 2.f, cw * 0.45f, 24.f, t->fsTitle, t->foreground, 0, 700);
    Text(L"只统计字符数量，不记录输入内容；数据只保存在本机。",
         cx, cy + 26.f, cw, 18.f, t->fsSmall, t->mutedFg);

    float viewTop = cy + 48.f;
    float viewH = H - kStatusH - viewTop;
    s_privViewTop = viewTop;
    s_privViewBottom = H - kStatusH;
    if (viewH < 60.f) { s_privMaxOff = 0.f; return; }

    const float p = t->padCard;
    const float gap = 14.f, gapX = 14.f;
    const bool twoCol = cw >= 640.f;
    const float colW = twoCol ? floorf((cw - gapX) * 0.5f + 0.5f) : cw;
    const float rightX = twoCol ? (cx + colW + gapX) : cx;

    // ---- 顶部隐私横幅（含 4 个徽章，自适应换行） ----
    static const wchar_t* kBadges[4] = {
        L"无账号", L"无云端", L"无统计上传", L"仅本机 127.0.0.1"
    };
    float innerW = cw - p * 2.f;
    float bx = 0.f;
    int brows = 1;
    for (int i = 0; i < 4; ++i) {
        float bw = TsD2D::TextWidth(kBadges[i], t->fsMicro, 600) + 16.f;
        if (bx > 0.f && bx + bw > innerW) { brows++; bx = 0.f; }
        bx += bw + 6.f;
    }
    const float bannerH = 62.f + (float)brows * 18.f + (float)(brows - 1) * 6.f + 12.f;

    // ---- 各卡片高度 ----
    const float hFields = 244.f;
    const float hForbid = 148.f;
    const float hPwd = 132.f;

    const bool horiz = (colW - p * 2.f) >= 460.f;
    const float diagH = horiz ? 66.f : (5.f * 46.f + 4.f * 16.f);
    const float hFlow = 54.f + diagH + 8.f + 32.f + 14.f;
    const float hCtrl = 54.f + 3.f * 34.f + 2.f * 8.f + 14.f;

    const float leftH = hFields + gap + hForbid + gap + hPwd;
    const float rightH = hFlow + gap + hCtrl;
    const float bodyH = twoCol ? std::max(leftH, rightH) : (leftH + gap + rightH);
    const float downH = (st.status == ST_SERVER_DOWN) ? 54.f : 0.f;
    const float contentH = downH + bannerH + gap + bodyH + 8.f;
    const float maxOff = contentH > viewH ? (contentH - viewH) : 0.f;
    if (s_privOff < 0.f) s_privOff = 0.f;
    if (s_privOff > maxOff) s_privOff = maxOff;

    Scroll sc;
    sc.off = s_privOff;
    sc.Begin(cx, viewTop, cw, viewH, contentH);
    s_privOff = sc.off;
    s_privMaxOff = sc.maxOff;

    // 服务离线紧凑 Banner（第 6 轮）：隐私页不依赖数据，但提供重试与启动方式
    if (downH > 0.f) {
        FillRound(cx, 0.f, cw, 44.f, t->rMd, t->errorSoft);
        StrokeRound(cx, 0.f, cw, 44.f, t->rMd, 1.f, t->errorBorder);
        FillEllipse(cx + 18.f, 22.f, 3.5f, 3.5f, t->error);
        const float bw1 = 64.f, bw2 = 96.f;
        float bx2 = cx + cw - 12.f - bw2;
        float bx1 = bx2 - 6.f - bw1;
        Button(bx2, 8.f, bw2, 28.f, L"查看启动方式", kIdBannerHelp, false);
        Button(bx1, 8.f, bw1, 28.f, L"重试", kIdRetry, false);
        Text(L"统计服务未运行 · 统计与设置暂不可读；可重试或查看启动方式",
             cx + 30.f, 0.f, bx1 - 10.f - (cx + 30.f), 44.f, t->fsSmall, t->error, 0, 600);
    }

    // 横幅
    {
        float x = cx, y = downH, w = cw;
        FillRound(x, y, w, bannerH, t->rMd, t->trustChipBg);
        StrokeRound(x, y, w, bannerH, t->rMd, 1.f, t->trustBorder);
        FillEllipse(x + p + 10.f, y + 23.f, 9.f, 9.f, t->trustIconBg);
        Text(L"只统计字符数量，不记录输入内容", x + p + 28.f, y + 12.f, w - p * 2.f - 28.f,
             22.f, t->fsSection, t->trustMuted, 0, 700);
        Text(L"没有账号、不上传云端；所有统计数字只保存在这台电脑。",
             x + p, y + 36.f, w - p * 2.f, 16.f, t->fsSmall, t->trustMuted);
        float bxp = x + p, byp = y + 58.f;
        for (int i = 0; i < 4; ++i) {
            float bw = TsD2D::TextWidth(kBadges[i], t->fsMicro, 600) + 16.f;
            if (bxp > x + p && bxp + bw > x + w - p) {
                bxp = x + p; byp += 24.f;
            }
            Badge(bxp, byp, kBadges[i], t->trustMuted, t->card);
            bxp += bw + 6.f;
        }
    }

    float bodyTop = downH + bannerH + gap;
    float yL = bodyTop, yR = bodyTop;

    // ---- 写入本机的 4 个字段 + 示例 ----
    {
        float x = cx, y = yL, w = colW;
        Card(x, y, w, hFields);
        Text(L"写入本机的 4 个字段", x + p, y + 14.f, w - p * 2.f, 20.f,
             t->fsSection, t->cardFg, 0, 700);
        Text(L"只有这四类信息，且不含任何输入内容", x + p, y + 34.f,
             w - p * 2.f, 16.f, t->fsSmall, t->subtleFg);
        struct Fld { const wchar_t* name; const wchar_t* desc; };
        static const Fld kF[4] = {
            { L"时间桶",   L"按小时记录" },
            { L"进程名",   L"如 chrome.exe" },
            { L"事件类型", L"上屏 / 直通 / 粘贴等" },
            { L"字符数",   L"只有数量，没有内容" }
        };
        float cw2 = (w - p * 2.f - 8.f) * 0.5f;
        for (int i = 0; i < 4; ++i) {
            float fx = x + p + (float)(i % 2) * (cw2 + 8.f);
            float fy = y + 58.f + (float)(i / 2) * 48.f;
            FillRound(fx, fy, cw2, 44.f, t->rSm, t->input);
            StrokeRound(fx, fy, cw2, 44.f, t->rSm, 1.f, t->border);
            Text(kF[i].name, fx + 10.f, fy + 3.f, cw2 - 20.f, 18.f, t->fsSmall,
                 t->cardFg, 0, 600);
            Text(kF[i].desc, fx + 10.f, fy + 21.f, cw2 - 20.f, 16.f, t->fsMicro,
                 t->subtleFg);
        }
        Text(L"一行事件记录示例（聚合示例，不含输入内容）",
             x + p, y + 162.f, w - p * 2.f, 16.f, t->fsSmall, t->mutedFg);
        FillRound(x + p, y + 184.f, w - p * 2.f, 34.f, t->rSm, t->input);
        StrokeRound(x + p, y + 184.f, w - p * 2.f, 34.f, t->rSm, 1.f, t->border);
        Text(L"2026-12-22 09:00 | chrome.exe | 上屏 | 12 字",
             x + p + 10.f, y + 184.f, w - p * 2.f - 20.f, 34.f, t->fsSmall, t->cardFg);
        Text(L"* 时间为示例；实际只保存小时桶与计数", x + p, y + 222.f,
             w - p * 2.f, 14.f, t->fsMicro, t->subtleFg);
    }
    yL += hFields + gap;

    // ---- 永远不会写入的 6 项 ----
    {
        float x = cx, y = yL, w = colW;
        Card(x, y, w, hForbid);
        Text(L"永远不会写入", x + p, y + 14.f, w - p * 2.f, 20.f,
             t->fsSection, t->cardFg, 0, 700);
        Text(L"以下内容既不采集、也不落地、也不上传", x + p, y + 34.f,
             w - p * 2.f, 16.f, t->fsSmall, t->subtleFg);
        static const wchar_t* kNo[6] = {
            L"输入内容 / 字符", L"按键序列", L"剪贴板内容",
            L"窗口标题", L"输入法词库", L"屏幕截图"
        };
        float cw2 = (w - p * 2.f - 10.f) * 0.5f;
        for (int i = 0; i < 6; ++i) {
            float fx = x + p + (float)(i % 2) * (cw2 + 10.f);
            float fy = y + 58.f + (float)(i / 2) * 24.f;
            FillEllipse(fx + 3.f, fy + 10.f, 2.2f, 2.2f, t->error);
            Text(kNo[i], fx + 12.f, fy, cw2 - 12.f, 20.f, t->fsSmall, t->mutedFg);
        }
    }
    yL += hForbid + gap;

    // ---- 密码框跳过 ----
    {
        float x = cx, y = yL, w = colW;
        Card(x, y, w, hPwd);
        Text(L"密码框跳过", x + p, y + 14.f, w - p * 2.f, 20.f,
             t->fsSection, t->cardFg, 0, 700);
        Text(L"检测到密码/键盘禁用上下文时直接跳过，不计数。",
             x + p, y + 36.f, w - p * 2.f, 16.f, t->fsSmall, t->mutedFg);
        Text(L"Chrome / Edge 通过键盘禁用状态识别；Word 密码框更彻底，",
             x + p, y + 58.f, w - p * 2.f, 16.f, t->fsMicro, t->subtleFg);
        Text(L"系统在密码上下文里关闭了输入通道，按键进不了统计链路。",
             x + p, y + 76.f, w - p * 2.f, 16.f, t->fsMicro, t->subtleFg);
        Text(L"密码框跳过只记次数，不记录任何按键或字符。",
             x + p, y + 100.f, w - p * 2.f, 16.f, t->fsMicro, t->subtleFg);
    }

    // ---- 数据流向图（响应式：宽卡片横向、窄卡片纵向） ----
    if (!twoCol) yR = yL + gap;   // 单列：右栏卡片接在左栏之后，不重叠、不留空白
    {
        float x = rightX, y = yR, w = colW;
        Card(x, y, w, hFlow);
        Text(L"数据流向图", x + p, y + 14.f, w - p * 2.f, 20.f,
             t->fsSection, t->cardFg, 0, 700);
        Text(L"采集 → 计数 → 事件 → 聚合 → 只读展示", x + p, y + 34.f,
             w - p * 2.f, 16.f, t->fsSmall, t->subtleFg);
        struct Node { const wchar_t* title; const wchar_t* vdet; const wchar_t* hdet; };
        static const Node kN[5] = {
            { L"输入法/键盘", L"只取上屏与键盘直通计数", L"只计上屏/直通" },
            { L"Core.dll",    L"进程内只计数，不读取内容", L"不读内容" },
            { L"events.dat",  L"40 字节事件：时间/应用/类型/字数", L"40B 事件" },
            { L"Server",      L"本机聚合入库，只监听 127.0.0.1", L"本机聚合" },
            { L"stats.db / UI", L"界面只读 HTTP，展示聚合数字", L"只读展示" }
        };
        float dx = x + p, dw = w - p * 2.f;
        if (horiz) {
            float aw = 18.f;
            float bw = (dw - 4.f * aw) / 5.f;
            float dy = y + 54.f, bh = 64.f;
            for (int i = 0; i < 5; ++i) {
                float bx2 = dx + (float)i * (bw + aw);
                FillRound(bx2, dy, bw, bh, t->rSm, t->input);
                StrokeRound(bx2, dy, bw, bh, t->rSm, 1.f, t->border);
                Text(kN[i].title, bx2 + 4.f, dy + 8.f, bw - 8.f, 18.f,
                     t->fsMicro, t->cardFg, 1, 700);
                Text(kN[i].hdet, bx2 + 4.f, dy + 28.f, bw - 8.f, 24.f,
                     t->fsMicro, t->subtleFg, 1);
                if (i < 4) ArrowH(bx2 + bw + 2.f, bx2 + bw + aw - 2.f, dy + bh * 0.5f, t);
            }
        } else {
            float bh = 46.f, ag = 16.f;
            float dy = y + 54.f;
            for (int i = 0; i < 5; ++i) {
                float by2 = dy + (float)i * (bh + ag);
                FillRound(dx, by2, dw, bh, t->rSm, t->input);
                StrokeRound(dx, by2, dw, bh, t->rSm, 1.f, t->border);
                FillRound(dx, by2 + 10.f, 3.f, bh - 20.f, 1.5f, t->primary);
                Text(kN[i].title, dx + 12.f, by2 + 4.f, dw - 22.f, 18.f,
                     t->fsLabel, t->cardFg, 0, 700);
                Text(kN[i].vdet, dx + 12.f, by2 + 22.f, dw - 22.f, 18.f,
                     t->fsMicro, t->subtleFg);
                if (i < 4) ArrowV(dx + dw * 0.5f, by2 + bh + 1.f, by2 + bh + ag - 1.f, t);
            }
        }
        float noteY = y + 54.f + diagH + 8.f;
        Text(L"数据全程留在本机；统计服务只监听 127.0.0.1。",
             x + p, noteY, w - p * 2.f, 16.f, t->fsMicro, t->mutedFg);
        Text(L"唯一外网请求是检查更新（可关闭），请求不带任何统计数据。",
             x + p, noteY + 16.f, w - p * 2.f, 16.f, t->fsMicro, t->mutedFg);
    }
    yR += hFlow + gap;

    // ---- 你能控制 ----
    {
        float x = rightX, y = yR, w = colW;
        Card(x, y, w, hCtrl);
        Text(L"你能控制", x + p, y + 14.f, w - p * 2.f, 20.f,
             t->fsSection, t->cardFg, 0, 700);
        Text(L"下面的按钮跳转到设置对应项或触发真实动作", x + p, y + 34.f,
             w - p * 2.f, 16.f, t->fsSmall, t->subtleFg);
        float bw = (w - p * 2.f - 8.f) * 0.5f;
        float by = y + 54.f;
        const wchar_t* pauseLbl = st.paused ? L"恢复统计" : L"暂停统计";
        Button(x + p, by, bw, 34.f, pauseLbl, kIdPrivPause, false);
        Button(x + p + bw + 8.f, by, bw, 34.f, L"管理白名单", kIdPrivWl, false);
        by += 42.f;
        Button(x + p, by, bw, 34.f, L"设置保留期", kIdPrivRet, false);
        DangerButton(x + p + bw + 8.f, by, bw, 34.f, L"清空数据", kIdPrivClear);
        by += 42.f;
        const wchar_t* autoLbl = st.upd.autoCheck ? L"关闭自动检查更新" : L"开启自动检查更新";
        Button(x + p, by, w - p * 2.f, 34.f, autoLbl, kIdPrivAuto, false);
    }

    sc.End();
}

// ---------- 清空数据二次确认模态层 ----------
void PaintClearModal(float W, float H, const Tok* t) {
    if (!s_modalClear) return;
    FillRect(0.f, 0.f, W, H, t->scrim);
    float mw = 440.f;
    if (mw > W - 32.f) mw = W - 32.f;
    float mh = 244.f;
    if (mh > H - 32.f) mh = H - 32.f;
    float x = (W - mw) * 0.5f, y = (H - mh) * 0.5f;
    FillRound(x, y, mw, mh, t->rMd, t->card);
    StrokeRound(x, y, mw, mh, t->rMd, 1.f, t->errorBorder);

    FillEllipse(x + 26.f, y + 30.f, 8.f, 8.f, t->errorSoft);
    FillEllipse(x + 26.f, y + 30.f, 3.f, 3.f, t->error);
    Text(L"清空统计数据？", x + 42.f, y + 16.f, mw - 60.f, 28.f,
         t->fsSection, t->error, 0, 700);
    Text(L"将删除 events.dat 与 stats.db 中的全部统计记录。",
         x + 20.f, y + 58.f, mw - 40.f, 18.f, t->fsSmall, t->cardFg);
    Text(L"白名单、保留期、自启、网络等设置会保留。",
         x + 20.f, y + 80.f, mw - 40.f, 18.f, t->fsSmall, t->mutedFg);
    Text(L"此操作不可恢复，请确认后再继续。",
         x + 20.f, y + 102.f, mw - 40.f, 18.f, t->fsSmall, t->error, 0, 600);
    Text(L"卸载默认保留数据；仅卸载脚本加 -PurgeData 才一并删除。",
         x + 20.f, y + 132.f, mw - 40.f, 16.f, t->fsMicro, t->subtleFg);

    float bh = 32.f, bw = 96.f;
    float by = y + mh - bh - 18.f;
    float cfx = x + mw - 20.f - bw;
    float cax = cfx - 10.f - bw;
    Button(cax, by, bw, bh, L"取消", kIdModalCancel, false);
    DangerButton(cfx, by, bw, bh, L"确认清空", kIdModalConfirm);
    // 键盘焦点环（默认在「取消」，方向键/Tab 切换）
    float fx2 = (s_modalBtn == 1) ? cfx : cax;
    StrokeRound(fx2 - 2.f, by - 2.f, bw + 4.f, bh + 4.f, t->rMd + 2.f, 2.f, t->ring);
}
// ---------- 启动方式帮助模态层（第 6 轮） ----------
void PaintHelpModal(float W, float H, const Tok* t) {
    if (!s_modalHelp) return;
    FillRect(0.f, 0.f, W, H, t->scrim);
    float mw = 520.f;
    if (mw > W - 32.f) mw = W - 32.f;
    float mh = 286.f;
    if (mh > H - 32.f) mh = H - 32.f;
    float x = (W - mw) * 0.5f, y = (H - mh) * 0.5f;
    FillRound(x, y, mw, mh, t->rMd, t->card);
    StrokeRound(x, y, mw, mh, t->rMd, 1.f, t->borderStrong);
    FillEllipse(x + 26.f, y + 28.f, 8.f, 8.f, t->primarySoft);
    FillEllipse(x + 26.f, y + 28.f, 3.f, 3.f, t->primary);
    Text(L"启动统计服务", x + 42.f, y + 14.f, mw - 60.f, 28.f,
         t->fsSection, t->cardFg, 0, 700);
    static const wchar_t* kLines[6] = {
        L"统计服务由托盘程序 TypeStatLoader 自动启动，界面只读本机 127.0.0.1。",
        L"1. 在开始菜单搜索 TypeStat，或运行安装目录下的 TypeStatLoader.exe。",
        L"2. 需要开机自启或统计管理员应用：以管理员身份运行安装脚本",
        L"    install.ps1 -AutoStartElevated，注册最高权限计划任务。",
        L"3. 服务恢复后界面会自动接上（命名管道或 2 秒轮询），无需重装。",
        L"4. 仍失败时查看安装目录下 loader.log / server.log，或重新运行 install.ps1。",
    };
    for (int i = 0; i < 6; ++i) {
        Text(kLines[i], x + 24.f, y + 58.f + (float)i * 23.f, mw - 48.f, 18.f,
             t->fsSmall, i == 0 || i == 4 ? t->mutedFg : t->subtleFg, 0, i == 0 ? 600 : 400);
    }
    float bw = 88.f, bh = 32.f;
    float bx = x + mw - 24.f - bw, by = y + mh - bh - 18.f;
    Button(bx, by, bw, bh, L"知道了", kIdHelpClose, true);
}

// ---------- 首次启动引导覆盖层（第 6 轮，真实入口） ----------
void PaintOnboarding(float W, float H, const Tok* t) {
    if (!s_onboard) return;
    FillRect(0.f, 0.f, W, H, t->scrim);
    float cw = 620.f;
    if (cw > W - 32.f) cw = W - 32.f;
    float ch = 374.f;
    if (ch > H - 24.f) ch = H - 24.f;
    float x = (W - cw) * 0.5f, y = (H - ch) * 0.5f;
    const float p = 24.f;
    FillRound(x, y, cw, ch, t->rMd, t->card);
    StrokeRound(x, y, cw, ch, t->rMd, 1.f, t->trustBorder);

    // 标题
    FillEllipse(x + p + 18.f, y + 36.f, 18.f, 18.f, t->primarySoft);
    Text(L"T", x + p, y + 18.f, 36.f, 36.f, t->fsSection, t->primary, 1, 700);
    Text(L"欢迎使用 TypeStat", x + p + 48.f, y + 15.f, cw - p * 2.f - 48.f, 28.f,
         t->fsTitle, t->cardFg, 0, 700);
    Text(L"打字统计 · 只计数，不记录内容", x + p + 48.f, y + 43.f,
         cw - p * 2.f - 48.f, 18.f, t->fsSmall, t->mutedFg);

    // 隐私承诺 2×2
    static const wchar_t* kTrust[4] = {
        L"只统计字符数量，不保存输入内容",
        L"无账号、无云端、无统计上传",
        L"数据只存本机，服务仅监听 127.0.0.1",
        L"唯一外网请求是检查更新（可关闭）"
    };
    float innerW = cw - p * 2.f;
    float halfW = (innerW - 16.f) * 0.5f;
    for (int i = 0; i < 4; ++i) {
        float fx = x + p + (float)(i % 2) * (halfW + 16.f);
        float fy = y + 76.f + (float)(i / 2) * 24.f;
        FillEllipse(fx + 4.f, fy + 10.f, 3.f, 3.f, t->success);
        Text(kTrust[i], fx + 14.f, fy, halfW - 14.f, 20.f, t->fsSmall, t->mutedFg);
    }
    Line(x + p, y + 136.f, x + cw - p, y + 136.f, 1.f, t->border);

    // 默认白名单 4 应用（说明性，不写配置）
    Text(L"默认白名单（4 个应用）", x + p, y + 145.f, innerW * 0.55f, 20.f,
         t->fsBody, t->cardFg, 0, 600);
    Text(L"已自动生效，不覆盖现有名单", x + cw - p - innerW * 0.42f, y + 146.f,
         innerW * 0.42f, 18.f, t->fsMicro, t->subtleFg, 2);
    static const wchar_t* kApps[4] = { L"chrome.exe", L"msedge.exe", L"notepad.exe", L"winword.exe" };
    float chipGap = 8.f;
    float chipW = (innerW - chipGap * 3.f) / 4.f;
    for (int i = 0; i < 4; ++i) {
        float bx = x + p + (float)i * (chipW + chipGap);
        float by = y + 169.f;
        FillRound(bx, by, chipW, 32.f, t->rSm, t->input);
        StrokeRound(bx, by, chipW, 32.f, t->rSm, 1.f, t->border);
        FillEllipse(bx + 12.f, by + 16.f, 3.f, 3.f, t->success);
        Text(kApps[i], bx + 20.f, by, chipW - 24.f, 32.f, t->fsSmall, t->cardFg, 0, 600);
    }
    Text(L"可在「设置 → 统计的应用」随时增删；检测到已有配置或数据时会跳过引导并保留原设置。",
         x + p, y + 207.f, innerW, 18.f, t->fsSmall, t->subtleFg);

    // 未签名 / SAC 提示（真实系统状态）
    FillRound(x + p, y + 232.f, innerW, 46.f, t->rSm, t->warningSoft);
    StrokeRound(x + p, y + 232.f, innerW, 46.f, t->rSm, 1.f, t->warningBorder);
    Text(L"内测版本未签名 · 若系统开启智能应用控制（SAC），可能拦截启动或安装",
         x + p + 10.f, y + 236.f, innerW - 20.f, 18.f, t->fsSmall, t->warning, 0, 600);
    wchar_t sacLine[160];
    swprintf_s(sacLine, L"当前系统：%s。可在「设置 → 权限与兼容」查看说明或打开安全中心。",
               SacStateLabel());
    Text(sacLine, x + p + 10.f, y + 255.f, innerW - 20.f, 18.f, t->fsMicro, t->warning);

    // 底部说明 + 主按钮
    float bw = 128.f, bh = 34.f;
    float bx = x + cw - p - bw;
    float by = y + ch - bh - 22.f;
    if (!s_onboardErr.empty())
        Text(s_onboardErr.c_str(), x + p, by, bx - 12.f - (x + p), bh,
             t->fsSmall, t->error, 0, 600);
    else
        Text(L"点击后仅在本机保存引导完成标记，不修改白名单与设置。",
             x + p, by, bx - 12.f - (x + p), bh, t->fsMicro, t->subtleFg);
    Button(bx, by, bw, bh, L"开始统计", kIdOnboardStart, true);
}

// ---------- 底部状态栏 ----------
void PaintStatus(float W, float H, const Tok* t) {
    float sy = H - kStatusH;
    FillRect(0.f, sy, W, 1.f, t->border);
    FillRect(0.f, sy + 1.f, W, kStatusH - 1.f, t->chrome);

    const wchar_t* st = L"读取中";
    uint32_t dot = t->subtleFg;
    const int stt = (s_nav == 1) ? s_app.status : (s_nav >= 2 ? s_set.status : s_ov.status);
    if (stt == ST_OK) { st = L"统计服务运行中"; dot = t->success; }
    else if (stt == ST_PAUSED) { st = L"统计已暂停"; dot = t->warning; }
    else if (stt == ST_SERVER_DOWN) { st = L"统计服务未运行"; dot = t->error; }

    FillEllipse(20.f, sy + kStatusH * 0.5f, 3.5f, 3.5f, dot);
    Text(st, 32.f, sy, 170.f, kStatusH, t->fsSmall, t->mutedFg);

    if (W > 520.f)
        Text(L"127.0.0.1 · 仅本机", 205.f, sy, 160.f, kStatusH, t->fsSmall, t->subtleFg);

    bool live = TsLive::Connected();
    if (W > 780.f) {
        const wchar_t* lv = live ? L"实时刷新 · 管道" : L"轮询刷新 · 回退";
        Text(lv, W - 500.f, sy, 160.f, kStatusH, t->fsSmall,
             live ? t->mutedFg : t->warning, 2, 400);
    }
    const std::wstring& upd = (s_nav == 1) ? s_app.updated
                           : (s_nav >= 2 ? s_set.updated : s_ov.updated);
    if (W > 640.f && !upd.empty()) {
        wchar_t up[48];
        swprintf_s(up, L"更新于 %s", upd.c_str());
        Text(up, W - 330.f, sy, 160.f, kStatusH, t->fsSmall, t->subtleFg, 2, 400, true);
    }

    PushClip(W - 170.f, sy, 162.f, kStatusH);
    Text(L"v0.6.0 · D2D", W - 170.f, sy, 154.f, kStatusH,
         t->fsSmall, t->subtleFg, 2);
    PopClip();
}

} // namespace

// ---------- 对外接口 ----------
void SetOverview(const Overview& o) {
    s_ov = o;
}

void SetApps(const AppsView& a) {
    bool changed = (a.range != s_app.range) || (a.selected != s_app.selected) ||
                   (a.detail.days.size() != s_app.detail.days.size());
    s_app = a;
    s_appRange = a.range;
    if (changed) {
        s_hoverAppBar = -1;
        s_appHoverRow = -1;
    }
    if (s_appHoverRow >= (int)s_app.apps.size()) s_appHoverRow = -1;
}

void SetSettings(const SettingsView& s) {
    // 只更新服务端快照；输入缓冲 / 光标 / 焦点 / 模态状态一律不动
    s_set = s;
}

void SetOnboarding(bool on) {
    s_onboard = on;
    if (on) {
        s_focus = 0;
        s_modalClear = false;
        s_modalHelp = false;
        s_onboardErr.clear();
    }
}
bool Onboarding() { return s_onboard; }
void CompleteOnboarding() {
    s_onboard = false;
    s_onboardErr.clear();
    s_nav = 0;
    s_overOff = 0.f;
    s_focus = 0;
    s_modalClear = false;
    s_modalHelp = false;
    s_hoverBar = -1;
}
void OnboardFailed(const std::wstring& err) {
    s_onboardErr = err.empty() ? L"无法保存首次引导标记，请检查注册表权限" : err;
}

void Frame(HWND h, HDC hdc, int clientW, int clientH) {
    (void)h;
    if (!TsD2D::BeginFrame(h, hdc)) {
        static bool bfFail = false;
        if (!bfFail) { bfFail = true; TsUpdateLog("shell frame: BeginFrame=false"); }
        return;
    }
    HitsClear();
    s_barCount = 0;
    for (int i = 0; i < 7; ++i) s_bars[i].valid = false;
    s_appBarCount = 0;
    s_appBars.clear();
    if (s_nav != 0) s_hoverBar = -1;
    if (s_nav != 1) { s_hoverAppBar = -1; s_appHoverRow = -1; }

    const Tok* t = Current();
    float W = (float)clientW / TsD2D::Scale();
    float H = (float)clientH / TsD2D::Scale();
    TsD2D::Clear(t->background);

    PaintSide(H, t);
    if (s_nav == 0)      PaintOverview(W, H, t);
    else if (s_nav == 1) PaintApps(W, H, t);
    else if (s_nav == 2) PaintPrivacy(W, H, t);
    else                 PaintSettings(W, H, t);
    PaintTop(W, t);
    PaintStatus(W, H, t);
    if (s_onboard) {
        HitsClear();                 // 首次引导覆盖层：背景不可点击
        PaintOnboarding(W, H, t);
    } else if (s_modalClear) {
        HitsClear();                 // 模态层打开时背景不可点击
        PaintClearModal(W, H, t);
    } else if (s_modalHelp) {
        HitsClear();
        PaintHelpModal(W, H, t);
    }
    TsD2D::EndFrame();
}

bool Init(HWND h, UINT dpi, bool forceDcrt) {
    if (!TsD2D::Init(h, dpi, forceDcrt)) return false;
    TsTheme::RefreshFromSystem();
    return true;
}
void Shutdown() { TsD2D::Shutdown(); }
bool Active()    { return TsD2D::Ready(); }
void Resize(UINT w, UINT h) { TsD2D::Resize(w, h); }
void DpiChanged(HWND h)     { TsD2D::DpiChanged(h); }

void ThemeChanged() {
    TsTheme::RefreshFromSystem();
    TsD2D::ThemeChanged();
}

int Click(float lx, float ly) {
    if (s_onboard) {
        int oid = HitTest(lx, ly);
        if (oid == kIdOnboardStart) {
            s_onboardErr.clear();
            return 30;
        }
        return 0;
    }
    if (s_modalHelp) {
        int hid = HitTest(lx, ly);
        if (hid == kIdHelpClose) { s_modalHelp = false; return 6; }
        return 0;
    }
    if (s_modalClear) {
        int mid = HitTest(lx, ly);
        if (mid == kIdModalCancel) { s_modalClear = false; return 6; }
        if (mid == kIdModalConfirm) { s_modalClear = false; return 20; }
        return 0;
    }
    int id = HitTest(lx, ly);
    if (!id) {
        if (s_focus) { s_focus = 0; return 6; }
        return 0;
    }
    if (id == kIdBannerPerm) {
        s_nav = 3; s_setOff = 0.f; s_setAnchor = 4; s_focus = 0;
        s_onboard = false; s_modalHelp = false; s_modalClear = false;
        return 31;
    }
    if (id == kIdBannerSac) {
        s_nav = 3; s_setOff = 0.f; s_setAnchor = 5; s_focus = 0;
        s_onboard = false; s_modalHelp = false; s_modalClear = false;
        return 32;
    }
    if (id == kIdBannerHelp) {
        s_focus = 0; s_modalHelp = true; return 6;
    }
    if (id == kIdSacOpen) { s_focus = 0; return 25; }
    if (id >= kIdNav0 && id < kIdNav0 + 4) {
        int want = id - kIdNav0;
        if (want != s_nav) {
            s_nav = want;
            s_overOff = 0.f;
            s_privOff = 0.f;
            s_setOff = 0.f;
            s_setAnchor = 0;
            s_focus = 0;
            s_modalClear = false;
            s_hoverBar = -1;
            s_hoverAppBar = -1;
            s_appHoverRow = -1;
        }
        return 1;
    }
    if (s_nav == 1) {
        if (id >= kIdAppRange && id < kIdAppRange + 3) {
            int want = id - kIdAppRange;
            if (want != s_appRange) {
                s_appRange = want;
                s_appOff = 0.f;
                s_hoverAppBar = -1;
                s_appHoverRow = -1;
                return 4;
            }
            return 0;
        }
        if (id >= kIdAppRowBase && id < kIdAppRowBase + (int)s_app.apps.size()) {
            int idx = id - kIdAppRowBase;
            const std::wstring& name = s_app.apps[(size_t)idx].name;
            if (name != s_app.selected) {
                s_clickedApp = name;
                s_hoverAppBar = -1;
                return 5;
            }
            return 0;
        }
        if (s_focus) { s_focus = 0; return 6; }
        if (id == kIdPause) return 2;
        if (id == kIdRetry) return 3;
        return 0;
    }
    if (s_nav == 0) {
        if (id == kIdPause) return 2;
        if (id == kIdRetry) return 3;
        return 0;
    }
    if (s_nav == 2) {
        if (id == kIdPrivPause) return 2;
        if (id == kIdPrivWl) { s_nav = 3; s_setOff = 0.f; s_setAnchor = 1; s_focus = 0; return 1; }
        if (id == kIdPrivRet) { s_nav = 3; s_setOff = 0.f; s_setAnchor = 2; s_focus = 0; return 1; }
        if (id == kIdPrivClear) {
            s_nav = 3; s_setOff = 0.f; s_setAnchor = 3; s_focus = 0;
            s_modalClear = true; s_modalBtn = 0;
            return 1;
        }
        if (id == kIdPrivAuto) return 22;
        return 0;
    }
    // 设置页
    if (id == kIdSetPause) { s_focus = 0; return 10; }
    if (id == kIdSetAuto) { s_focus = 0; return 11; }
    if (id >= kIdSetNewBase && id < kIdSetNewBase + 3) {
        s_focus = 0;
        s_actionIdx = id - kIdSetNewBase;
        return 12;
    }
    if (id == kIdWlInput) { s_focus = 1; s_caret = (int)s_inWl.size(); return 6; }
    if (id == kIdRetInput) { s_focus = 2; s_caret = (int)s_inRet.size(); return 6; }
    if (id == kIdNetProxy) { s_focus = 3; s_caret = (int)s_inProxy.size(); return 6; }
    if (id == kIdWlAdd) {
        std::wstring norm, err;
        if (!ValidateWlName(s_inWl, err, norm)) { s_wlErr = err; return 6; }
        s_wlErr.clear();
        s_actionText = norm;
        s_actionIdx = 0;
        return 13;
    }
    if (id >= kIdWlRemoveB && id < kIdWlRemoveB + (int)s_set.whitelist.size()) {
        s_focus = 0;
        s_actionIdx = id - kIdWlRemoveB;
        return 14;
    }
    if (id >= kIdRetBase && id < kIdRetBase + 4) {
        static const int kD[4] = { 90, 180, 365, 730 };
        s_focus = 0;
        s_actionIdx = kD[id - kIdRetBase];
        return 15;
    }
    if (id == kIdRetApply) {
        int days = _wtoi(s_inRet.c_str());
        if (s_inRet.empty() || days < 30 || days > 3650) {
            s_retErr = L"保留天数需在 30 到 3650 之间";
            return 6;
        }
        s_retErr.clear();
        s_focus = 0;
        s_actionText = s_inRet;
        return 16;
    }
    if (id == kIdClear) {
        s_modalClear = true;
        s_modalBtn = 0;
        s_focus = 0;
        return 6;
    }
    if (id == kIdUpdCheck) { s_focus = 0; return 17; }
    if (id == kIdUpdGo)    { s_focus = 0; return 18; }
    if (id == kIdUpdPage)  { s_focus = 0; return 23; }
    if (id == kIdUpdNet)   { s_focus = 0; s_netOpen = !s_netOpen; return 6; }
    if (id >= kIdMirrorB && id < kIdMirrorB + TsMirrorCount()) {
        s_focus = 0;
        s_actionIdx = id - kIdMirrorB;
        return 24;
    }
    if (id == kIdNetSave) {
        s_focus = 0;
        s_actionText = s_inProxy;
        return 19;
    }
    if (id == kIdSelfCheck) { s_focus = 0; return 21; }
    if (s_focus) { s_focus = 0; return 6; }
    return 0;
}

int KeyEx(WPARAM wp, bool ctrl) {
    if (s_onboard) {
        if (wp == VK_RETURN) { s_onboardErr.clear(); return 30; }
        return -1;
    }
    if (s_modalHelp) {
        if (wp == VK_ESCAPE || wp == VK_RETURN || wp == VK_SPACE) {
            s_modalHelp = false;
            return 6;
        }
        return -1;
    }
    if (s_modalClear) {
        if (wp == VK_ESCAPE) { s_modalClear = false; return 6; }
        if (wp == VK_RETURN) {
            int b = s_modalBtn;
            s_modalClear = false;
            return b == 1 ? 20 : 6;
        }
        if (wp == VK_LEFT || wp == VK_RIGHT || wp == VK_TAB ||
            wp == VK_UP || wp == VK_DOWN) {
            s_modalBtn = 1 - s_modalBtn;
            return 6;
        }
        return -1;
    }
    if (ctrl && (wp == 'T' || wp == 't')) {
        TsTheme::SetDark(!TsTheme::IsDark());
        TsD2D::ThemeChanged();
        return 6;
    }
    if (s_focus) {
        std::wstring& buf = FieldBuf(s_focus);
        if (wp == VK_ESCAPE) {
            s_focus = 0;
            s_wlErr.clear();
            s_retErr.clear();
            return 6;
        }
        if (wp == VK_BACK) {
            if (s_caret > 0 && s_caret <= (int)buf.size()) {
                buf.erase((size_t)(s_caret - 1), 1);
                --s_caret;
            }
            ClearFieldErr(s_focus);
            return 6;
        }
        if (wp == VK_DELETE) {
            if (s_caret >= 0 && s_caret < (int)buf.size())
                buf.erase((size_t)s_caret, 1);
            ClearFieldErr(s_focus);
            return 6;
        }
        if (wp == VK_LEFT)   { if (s_caret > 0) --s_caret; return 6; }
        if (wp == VK_RIGHT)  { if (s_caret < (int)buf.size()) ++s_caret; return 6; }
        if (wp == VK_HOME)   { s_caret = 0; return 6; }
        if (wp == VK_END)    { s_caret = (int)buf.size(); return 6; }
        if (wp == VK_RETURN) {
            if (s_focus == 1) {
                std::wstring norm, err;
                if (!ValidateWlName(s_inWl, err, norm)) { s_wlErr = err; return 6; }
                s_wlErr.clear();
                s_actionText = norm;
                s_actionIdx = 0;
                return 13;
            }
            if (s_focus == 2) {
                int days = _wtoi(s_inRet.c_str());
                if (s_inRet.empty() || days < 30 || days > 3650) {
                    s_retErr = L"保留天数需在 30 到 3650 之间";
                    return 6;
                }
                s_retErr.clear();
                s_actionText = s_inRet;
                return 16;
            }
            s_actionText = s_inProxy;
            return 19;
        }
        return -1;
    }
    return 0;
}

bool Key(WPARAM wp, bool ctrl) {
    if (ctrl && (wp == 'T' || wp == 't')) {
        TsTheme::SetDark(!TsTheme::IsDark());
        TsD2D::ThemeChanged();
        return true;
    }
    return false;
}

bool Wheel(int delta) {
    if (s_modalClear || s_modalHelp || s_onboard) return false;
    if (s_nav == 0 || s_nav == 1 || s_nav == 2 || s_nav == 3) {
        float step = -(float)delta / 120.f * 90.f;
        float& off = (s_nav == 0) ? s_overOff
                   : (s_nav == 1) ? s_appOff
                   : (s_nav == 2) ? s_privOff : s_setOff;
        float maxOff = (s_nav == 0) ? s_overMaxOff
                     : (s_nav == 1) ? s_appMaxOff
                     : (s_nav == 2) ? s_privMaxOff : s_setMaxOff;
        float want = off + step;
        if (want < 0.f) want = 0.f;
        if (want > maxOff) want = maxOff;
        if (want == off) return false;
        off = want;
        return true;
    }
    return false;
}

bool InputFocused() { return s_focus != 0 && !s_modalClear && !s_modalHelp && !s_onboard; }
int InputField() { return s_focus; }
const std::wstring& InputText() {
    if (s_focus >= 1 && s_focus <= 3) return FieldBuf(s_focus);
    return s_actionText;
}
bool InputChar(wchar_t ch) {
    if (s_modalClear || s_modalHelp || s_onboard || !s_focus) return false;
    if (ch < 32) return false;
    std::wstring& buf = FieldBuf(s_focus);
    int pos = s_caret;
    if (pos < 0) pos = 0;
    if (pos > (int)buf.size()) pos = (int)buf.size();
    if (s_focus == 1) {
        wchar_t c = ch;
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
        bool ok = (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') ||
                  c == L'.' || c == L'_' || c == L'-';
        if (!ok) {
            s_wlErr = L"只能使用小写字母、数字、点、下划线、连字符";
            return true;
        }
        // 字符过滤/粘贴类提示保留到提交或 Esc，避免下一字符把提示瞬间冲掉
        if (s_wlErr != L"只能使用小写字母、数字、点、下划线、连字符" &&
            s_wlErr != L"粘贴内容包含非法字符，已忽略")
            s_wlErr.clear();
        if (buf.size() >= 40) return true;
        buf.insert((size_t)pos, 1, c);
        s_caret = pos + 1;
        return true;
    }
    if (s_focus == 2) {
        if (ch < L'0' || ch > L'9') {
            s_retErr = L"只能输入数字";
            return true;
        }
        if (s_retErr != L"只能输入数字") s_retErr.clear();
        if (buf.size() >= 4) return true;
        buf.insert((size_t)pos, 1, ch);
        s_caret = pos + 1;
        return true;
    }
    if (ch < 33 || ch > 126) return true;
    if (buf.size() >= 64) return true;
    buf.insert((size_t)pos, 1, ch);
    s_caret = pos + 1;
    return true;
}
bool InputPaste(const std::wstring& text) {
    if (s_modalClear || s_modalHelp || s_onboard || !s_focus) return false;
    std::wstring& buf = FieldBuf(s_focus);
    int pos = s_caret;
    if (pos < 0) pos = 0;
    if (pos > (int)buf.size()) pos = (int)buf.size();
    std::wstring ins;
    if (s_focus == 1) {
        bool bad = false;
        for (wchar_t c0 : text) {
            if (c0 == L'\r' || c0 == L'\n' || c0 == L'\t' || c0 == L' ') continue;
            wchar_t c = c0;
            if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
            bool ok = (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') ||
                      c == L'.' || c == L'_' || c == L'-';
            if (!ok) { bad = true; continue; }
            ins.push_back(c);
        }
        if (bad) s_wlErr = L"粘贴内容包含非法字符，已忽略";
        else s_wlErr.clear();
        size_t room = buf.size() < 40 ? (size_t)40 - buf.size() : 0;
        if (ins.size() > room) ins.resize(room);
    } else if (s_focus == 2) {
        for (wchar_t c : text) if (c >= L'0' && c <= L'9') ins.push_back(c);
        s_retErr.clear();
        size_t room = buf.size() < 4 ? (size_t)4 - buf.size() : 0;
        if (ins.size() > room) ins.resize(room);
    } else {
        for (wchar_t c : text) {
            if (c == L'\r' || c == L'\n') continue;
            if (c >= 33 && c <= 126) ins.push_back(c);
        }
        size_t room = buf.size() < 64 ? (size_t)64 - buf.size() : 0;
        if (ins.size() > room) ins.resize(room);
    }
    if (ins.empty()) return true;
    buf.insert((size_t)pos, ins);
    s_caret = pos + (int)ins.size();
    return true;
}
void InputResult(int field, bool ok) {
    if (!ok || field < 1 || field > 3) return;
    if (field == 1) {
        s_inWl.clear();
        if (s_focus == 1) s_caret = 0;
        s_wlErr.clear();
    } else if (field == 2) {
        s_inRet.clear();
        if (s_focus == 2) { s_caret = 0; s_focus = 0; }
        s_retErr.clear();
    } else {
        s_inProxy.clear();
        if (s_focus == 3) { s_caret = 0; s_focus = 0; }
    }
}
bool InputFocusRect(float& x, float& y, float& h) {
    if (!s_focus || s_modalClear || s_modalHelp || s_onboard) return false;
    x = s_focusRectX;
    y = s_focusRectY;
    h = s_focusRectH;
    return true;
}

bool MouseMove(float x, float y) {
    if (s_modalClear || s_modalHelp || s_onboard) return false;
    int want = -1;
    if (s_nav == 0 && y >= s_viewTop && y <= s_viewBottom) {
        for (int i = 0; i < s_barCount; ++i) {
            const BarHit& b = s_bars[i];
            if (!b.valid) continue;
            if (x >= b.x && x <= b.x + b.w && y >= b.y && y <= b.y + b.h) {
                want = i;
                break;
            }
        }
    }
    bool changed = false;
    if (want != s_hoverBar) {
        s_hoverBar = want;
        if (s_nav == 0) changed = true;
    }
    want = -1;
    int wantRow = -1;
    if (s_nav == 1 && y >= s_appViewTop && y <= s_appViewBottom) {
        for (int i = 0; i < s_appBarCount; ++i) {
            if (i >= (int)s_appBars.size()) break;
            const BarHit& b = s_appBars[(size_t)i];
            if (!b.valid) continue;
            if (x >= b.x && x <= b.x + b.w && y >= b.y && y <= b.y + b.h) {
                want = i;
                break;
            }
        }
        int id = HitTest(x, y);
        if (id >= kIdAppRowBase && id < kIdAppRowBase + (int)s_app.apps.size())
            wantRow = id - kIdAppRowBase;
    }
    if (want != s_hoverAppBar) {
        s_hoverAppBar = want;
        if (s_nav == 1) changed = true;
    }
    if (wantRow != s_appHoverRow) {
        s_appHoverRow = wantRow;
        if (s_nav == 1) changed = true;
    }
    return changed;
}

void MouseLeave() {
    if (s_modalClear || s_modalHelp || s_onboard) return;
    s_hoverBar = -1;
    s_hoverAppBar = -1;
    s_appHoverRow = -1;
}

int Nav() { return s_nav; }
int AppRange() { return s_appRange; }
const std::wstring& ClickedApp() { return s_clickedApp; }
int ActionIndex() { return s_actionIdx; }
const std::wstring& ActionText() { return s_actionText; }

} // namespace TsShell
