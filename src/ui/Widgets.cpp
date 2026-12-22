// Widgets.cpp —— D2D 骨架基础控件实现
#include "Widgets.h"
#include "D2DBase.h"
#include "ThemeToken.h"
#include <vector>

namespace TsShell {

namespace {
struct Hit2 { float x, y, w, h; int id; };
std::vector<Hit2>& Table() {
    static std::vector<Hit2> t;
    return t;
}
}

using TsTheme::Current;
using TsTheme::Tok;
using namespace TsD2D;

// ---------- 命中表 ----------
// 表放在本文件静态存储：ShellView::Frame 每帧 HitsClear 后随绘制登记，
// WndProc 的鼠标事件用 HitTest 查询（屏幕坐标，逻辑 DIP）。
// 滚动容器内的控件坐标是内容坐标，登记时由 s_bias 补偿成屏幕坐标。
static float s_bias = 0.f;

void HitsClear() { Table().clear(); }
void HitsBias(float dy) { s_bias = dy; }
void HitAdd(float x, float y, float w, float h, int id) {
    Table().push_back({ x, y + s_bias, w, h, id });
}
int HitTest(float x, float y) {
    // 从后往前：后画的控件在上层，优先命中
    auto& t = Table();
    for (size_t i = t.size(); i-- > 0; ) {
        const Hit2& h = t[i];
        if (x >= h.x && x <= h.x + h.w && y >= h.y && y <= h.y + h.h)
            return h.id;
    }
    return 0;
}

// ---------- 控件 ----------
void Card(float x, float y, float w, float h) {
    const Tok* t = Current();
    FillRound(x, y, w, h, t->rMd, t->card);
    StrokeRound(x, y, w, h, t->rMd, 1.f, t->border);
}

void Button(float x, float y, float w, float h, const wchar_t* label,
            int id, bool primary) {
    const Tok* t = Current();
    if (primary) {
        FillRound(x, y, w, h, t->rMd, t->primary);
        Text(label, x, y, w, h, t->fsLabel, t->primaryFg, 1, 600);
    } else {
        FillRound(x, y, w, h, t->rMd, t->surface2);
        StrokeRound(x, y, w, h, t->rMd, 1.f, t->border);
        Text(label, x, y, w, h, t->fsLabel, t->foreground, 1, 400);
    }
    HitAdd(x, y, w, h, id);
}

float Badge(float x, float y, const wchar_t* label, uint32_t fg, uint32_t bg) {
    const Tok* t = Current();
    float tw = TextWidth(label, t->fsMicro, 600);
    float w  = tw + 16.f;                    // 左右各 8 内边距
    float h  = 18.f;
    FillRound(x, y, w, h, t->rSm, bg);
    Text(label, x, y, w, h, t->fsMicro, fg, 1, 600);
    return w;
}

void Switch(float x, float y, bool on, int id) {
    const Tok* t = Current();
    const float w = 36.f, h = 20.f;
    FillRound(x, y, w, h, h * 0.5f, on ? t->primary : t->borderStrong);
    // 滑块 3px 内缩；on 在右、off 在左
    const float k = 3.f, d = h - k * 2.f;
    float kx = on ? (x + w - k - d) : (x + k);
    FillEllipse(kx + d * 0.5f, y + h * 0.5f, d * 0.5f, d * 0.5f, t->switchKnob);
    HitAdd(x - 4.f, y - 4.f, w + 8.f, h + 8.f, id);   // 热区略大于视觉
}

void Segmented(float x, float y, float w, float h,
               const wchar_t* const* items, int n, int sel, int idBase) {
    const Tok* t = Current();
    if (n <= 0) return;
    // 轨道：muted 底；选中段：card 底 + 描边（浮起）
    FillRound(x, y, w, h, t->rMd, t->muted);
    float sw = w / (float)n;
    if (sel >= 0 && sel < n) {
        float sx = x + sw * (float)sel;
        FillRound(sx + 2.f, y + 2.f, sw - 4.f, h - 4.f, t->rSm, t->card);
        StrokeRound(sx + 2.f, y + 2.f, sw - 4.f, h - 4.f, t->rSm, 1.f, t->borderStrong);
    }
    for (int i = 0; i < n; ++i) {
        Text(items[i], x + sw * (float)i, y, sw, h, t->fsLabel,
             i == sel ? t->foreground : t->subtleFg, 1,
             i == sel ? 600 : 400);
        HitAdd(x + sw * (float)i, y, sw, h, idBase + i);
    }
}

void Progress(float x, float y, float w, float frac) {
    const Tok* t = Current();
    const float h = 6.f;
    if (frac < 0.f) frac = 0.f;
    if (frac > 1.f) frac = 1.f;
    FillRound(x, y, w, h, t->rSm, t->muted);
    if (frac > 0.005f)
        FillRound(x, y, w * frac, h, t->rSm, t->primary);
}

void StatCard(float x, float y, float w, float h,
              const wchar_t* label, const wchar_t* value, const wchar_t* sub) {
    const Tok* t = Current();
    Card(x, y, w, h);
    const float p = t->padCard;
    Text(label, x + p, y + p, w - p * 2.f, 18.f, t->fsLabel, t->mutedFg, 0, 600);
    // 大数字单行不折行（D2DBase 已设 NO_WRAP+省略），单位“字”紧随其后且不越出卡片
    Text(value, x + p, y + p + 20.f, w - p * 2.f, 42.f,
         t->fsNum, t->cardFg, 0, 700, true);
    float vw = TsD2D::TextWidth(value, t->fsNum, 700, true);
    if (p + vw + 20.f < w - p)
        Text(L"字", x + p + vw + 5.f, y + p + 32.f, 20.f, 18.f, t->fsSmall, t->subtleFg);
    Text(sub, x + p, y + h - p - 14.f, w - p * 2.f, 16.f,
         t->fsSmall, t->subtleFg, 0, 400);
}

// ---------- 滚动容器 ----------
void Scroll::Begin(float x, float y, float w, float h, float contentH) {
    vx = x; vy = y; vw = w; vh = h;
    maxOff = contentH > vh ? (contentH - vh) : 0.f;
    if (off > maxOff) off = maxOff;
    if (off < 0.f) off = 0.f;
    PushClip(vx, vy, vw, vh);
    // 绘制代码使用「内容坐标」（内容 y=0 = 内容顶部）；把原点平移到视口顶，
    // 再叠加滚动偏移：屏幕y = 内容y + vy - off
    PushTranslate(0.f, vy - off);
    HitsBias(vy - off);                     // 之后登记的 hit 自动转屏幕坐标
}

void Scroll::End() {
    PopTranslate();
    PopClip();
    HitsBias(0.f);
    if (maxOff <= 0.f) return;              // 内容不超视口：不画滚动条
    const Tok* t = Current();
    // 滚动条：右侧 4px 圆角条，thumb 高度按内容比例，最小 24 DIP
    float track = vh - 8.f;
    float thumb = track * (vh / (vh + maxOff));
    if (thumb < 24.f) thumb = 24.f;
    float ty = vy + 4.f + (track - thumb) * (off / maxOff);
    FillRound(vx + vw - 7.f, ty, 4.f, thumb, t->rSm, t->borderStrong);
}

bool Scroll::Wheel(int delta) {
    float step = -(float)delta / 120.f * 90.f;      // 与旧 UI 一致：90 DIP/档
    float want = off + step;
    if (want < 0.f) want = 0.f;
    if (want > maxOff) want = maxOff;
    if (want == off) return false;
    off = want;
    return true;
}

} // namespace TsShell
