// ThemeToken.h —— 设计稿 token 表（Typestat ReDesign 第 1 轮分析的落点）
//
// 颜色一律 0xAARRGGBB（ARGB），与设计稿 CSS 变量 #RRGGBB 直接对齐。
// 所有取值来自 /tmp/redesign/pages/设计说明.html 的 :root / .dark 两段，
// 本文件不发明新颜色；骨架绘制只允许读这里的字段，不出现字面量颜色。
#pragma once
#include <stdint.h>

namespace TsTheme {

struct Tok {
    // 画布与面板
    uint32_t background;      // --ts-background 窗口底
    uint32_t foreground;      // --ts-foreground 主文字
    uint32_t card;            // --ts-card 卡片底
    uint32_t cardFg;          // --ts-card-foreground 卡片主文字
    uint32_t popover;         // --ts-popover 弹层底（本轮仅预留）
    uint32_t muted;           // --ts-muted 次级面板底
    uint32_t mutedFg;         // --ts-muted-foreground 次级文字
    uint32_t subtleFg;        // --ts-subtle-foreground 弱化文字
    uint32_t border;          // --ts-border 描边/分隔线
    uint32_t borderStrong;    // --ts-border-strong
    uint32_t input;           // --ts-input 输入底
    uint32_t chrome;          // --ts-chrome 顶栏/侧栏底
    uint32_t surface2;        // --ts-surface-2 次级表面（导航 hover/分段轨）

    // 主色
    uint32_t primary;         // --ts-primary
    uint32_t primaryHover;    // --ts-primary-hover
    uint32_t primarySoft;     // --ts-primary-soft 选中态浅底
    uint32_t primaryFg;       // --ts-primary-foreground 主色上的文字
    uint32_t ring;            // --ts-ring

    // 图表
    uint32_t chartBar;        // --ts-chart-bar
    uint32_t chartBarStrong;  // --ts-chart-bar-strong

    // 状态色（soft = 浅底，border = 浅底描边）
    uint32_t success;         uint32_t successSoft;
    uint32_t trustBorder;     uint32_t trustMuted;
    uint32_t trustIconBg;     uint32_t trustChipBg;
    uint32_t warning;         uint32_t warningSoft;   uint32_t warningBorder;
    uint32_t error;           uint32_t errorSoft;     uint32_t errorBorder;
    uint32_t errorFg;
    uint32_t switchKnob;      // 开关滑块
    uint32_t closeHover;      // 预留
    uint32_t scrim;           // 模态遮罩（半透明）

    // 圆角（逻辑 DIP）：--ts-radius-sm/md/lg
    float rSm, rMd, rLg;
    // 间距（逻辑 DIP）
    float padPage;            // 内容区左右/上下页边距
    float padCard;            // 卡片内边距
    float gapSm, gapMd;       // 控件间小/中间距
    // 字号（逻辑 DIP px，取设计稿出现频次的标准档）
    float fsTitle;            // 17  页面标题
    float fsSection;          // 13.5 卡片标题
    float fsBody;             // 13  正文
    float fsLabel;            // 12  控件标签
    float fsSmall;            // 11  副文字
    float fsMicro;            // 9.5 轴刻度/徽章
    float fsNum;              // 36  统计大数字
    // 字族：中文主族 + 数字/西文族（与旧 GDI+ 的 family/familyNum 双族策略一致）
    const wchar_t* fam;
    const wchar_t* famNum;
    bool dark;
};

// 当前 token（默认跟随系统 AppsUseLightTheme；Ctrl+T 手动翻转用于自测，
// 手动翻转后不再跟随系统，避免系统主题事件把手测状态改回去）
const Tok* Current();
void  SetDark(bool dark);        // 手动切换主题（翻转 manual 标记）
bool  IsDark();
// 重新读系统主题；返回 token 是否发生变化（manual 生效期间恒返回 false）
bool  RefreshFromSystem();

} // namespace TsTheme
