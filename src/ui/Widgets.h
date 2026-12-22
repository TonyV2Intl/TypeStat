// Widgets.h —— D2D 骨架基础控件（第 2 轮）
//
// 全部是无状态绘制函数（纯状态：开关/分段选中态由调用方持有），
// 坐标一律逻辑 DIP，颜色一律取自 TsTheme::Current()，不出字面量颜色。
// 命中表与绘制同帧收集：先画后测，鼠标坐标（DIP）直接查表。
#pragma once
#include <stdint.h>

namespace TsShell {

// ---------- 命中表 ----------
void  HitsClear();
void  HitsBias(float dy);                   // 登记偏移：滚动容器 Begin(=off)/End(=0) 切换
void  HitAdd(float x, float y, float w, float h, int id);
int   HitTest(float x, float y);            // 屏幕坐标（DIP）；命中返回 id，未中 0

// ---------- 控件 ----------
// 圆角卡片（card 底 + border 描边，圆角 rMd）
void  Card(float x, float y, float w, float h);

// 按钮：primary=主色实底，否则 surface2 底 + 描边；label 垂直居中
void  Button(float x, float y, float w, float h, const wchar_t* label,
             int id, bool primary = false);

// 徽章：按文本自适应宽度（含左右内边距），返回实际占用宽度
float Badge(float x, float y, const wchar_t* label,
            uint32_t fg, uint32_t bg);

// 开关：36×20 轨道 + 滑块，on 时轨道用 primary；点击热区 44×28
void  Switch(float x, float y, bool on, int id);

// 分段控件：n 个等宽段，sel 为选中下标；每段命中 id = idBase + 下标
void  Segmented(float x, float y, float w, float h,
                const wchar_t* const* items, int n, int sel, int idBase);

// 进度条：h 固定 6，圆角 rSm；frac ∈ [0,1]
void  Progress(float x, float y, float w, float frac);

// 统计卡：label（小字）+ value（36px 大数字）+ sub（弱化小字）
void  StatCard(float x, float y, float w, float h,
               const wchar_t* label, const wchar_t* value, const wchar_t* sub);

// ---------- 垂直滚动容器 ----------
// 用法：Begin(视口) → 用「内容坐标」绘制（y = 视口y + 内容内偏移 - 无需换算，
//       Begin 已加平移）→ End()。
// 内容坐标 = 视口坐标 + (0, -off) 在变换内完成；命中测试时用 ToContent()。
struct Scroll {
    float off    = 0;    // 当前滚动偏移（内容向下滚，off 增大）
    float maxOff = 0;    // = max(0, contentH - vh)
    float vx = 0, vy = 0, vw = 0, vh = 0;

    void  Begin(float x, float y, float w, float h, float contentH);
    void  End();                        // 恢复裁剪/变换，并在视口内画滚动条
    bool  Wheel(int delta);             // true = 偏移发生变化（需要重绘）
    float ToContent(float screenY) const { return screenY + off; }
};

} // namespace TsShell
