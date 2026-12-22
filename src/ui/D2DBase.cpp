// D2DBase.cpp —— Direct2D + DirectWrite 渲染底座实现
//
// 依赖决策（第 1 轮探针已验证）：
//  * zig mingw 头文件 d2d1.h / dwrite.h 声明完整；
//  * 链接 -ld2d1 -ldwrite（zig 自动从 mingw 的 def 生成导入库）。
//  * 全部 COM 调用走官方接口指针（C++ 层），无手工 vtable。
#include "D2DBase.h"
#include "ThemeToken.h"
#include "../update_common.h"   // TsUpdateLog：帧级失败诊断
#include <dwrite.h>
#include <map>
#include <vector>
#include <string>
#include <utility>

namespace TsD2D {

namespace {

HWND                s_hwnd = nullptr;
ID2D1Factory*       s_fac  = nullptr;
IDWriteFactory*     s_dw   = nullptr;
// 呈现路径二选一（挂机宝 RDP 实测：HwndRenderTarget 在远程会话中 EndDraw 返回
// S_OK 但内容不出屏，GDI 呈现正常 —— 故远程会话用 DCRenderTarget：
// D2D 光栅化 + EndDraw 自动 blit 到 GDI DC，且 DCRT 支持 ClearType）。
ID2D1RenderTarget*     s_rt   = nullptr;   // 泛型句柄（两种 RT 都是它）
ID2D1HwndRenderTarget* s_hrt  = nullptr;   // 本地：HwndRenderTarget 直绘
ID2D1DCRenderTarget*   s_dcrt = nullptr;   // 远程：DC 呈现
bool                s_remote = false;
UINT                s_dpi  = 96;
char                s_diag[160] = {0};      // Init 各步 HRESULT（诊断用）
unsigned long       s_lastRtHr = 0;         // 最近一次 RT 创建结果

// 变换栈（PopTranslate 用）；前置声明供 Shutdown 清理
std::vector<D2D1_MATRIX_3X2_F> s_xf;

// ---------- 画刷缓存 ----------
std::map<uint32_t, ID2D1SolidColorBrush*> s_brushes;

// 0xAARRGGBB -> D2D1_COLOR_F
inline D2D1_COLOR_F Col(uint32_t argb) {
    return D2D1::ColorF(
        ((argb >> 16) & 0xFF) / 255.f,   // R
        ((argb >>  8) & 0xFF) / 255.f,   // G
        ( argb        & 0xFF) / 255.f,   // B
        ((argb >> 24) & 0xFF) / 255.f);  // A
}

// ---------- 文本格式缓存 ----------
// key：字号(×2 定点) + 字重 + 字族选择。对齐是运行时 SetTextAlignment
// （串行使用，同帧改同一 format 无副作用），不进 key，避免格式对象翻倍。
struct TfKey {
    uint32_t px2;
    uint16_t weight;
    uint8_t  num;
    bool operator<(const TfKey& o) const {
        if (px2 != o.px2) return px2 < o.px2;
        if (weight != o.weight) return weight < o.weight;
        return num < o.num;
    }
};
std::map<TfKey, IDWriteTextFormat*> s_fmts;
std::map<IDWriteTextFormat*, IDWriteInlineObject*> s_trims;

IDWriteTextFormat* GetFmt(float px, int weight, bool numFont) {
    TfKey k{ (uint32_t)(px * 2.f + 0.5f), (uint16_t)weight, (uint8_t)(numFont ? 1 : 0) };
    auto it = s_fmts.find(k);
    if (it != s_fmts.end()) return it->second;

    const TsTheme::Tok* t = TsTheme::Current();
    IDWriteTextFormat* f = nullptr;
    HRESULT hr = s_dw->CreateTextFormat(
        numFont ? t->famNum : t->fam, nullptr,
        (DWRITE_FONT_WEIGHT)weight, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, px, L"zh-cn", &f);
    if (FAILED(hr) || !f) return nullptr;      // 失败不缓存，下帧重试
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    // 第 3 轮：所有 UI 文本一律单行不折行 + 字符级省略裁剪，
    // 从根上杜绝设计稿禁止的“单字孤行折行”，窄窗口也只显示省略号。
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    IDWriteInlineObject* sign = nullptr;
    if (SUCCEEDED(s_dw->CreateEllipsisTrimmingSign(f, &sign)) && sign) {
        DWRITE_TRIMMING tr{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        f->SetTrimming(&tr, sign);
        s_trims.emplace(f, sign);
    }
    s_fmts.emplace(k, f);
    return f;
}

// ---------- 测量缓存 ----------
// key = {字号/字重打包, 字符串}。骨架文本以常量为主，命中率极高；
// 上限 512 条，溢出整表清空（骨架文本量远达不到）。
typedef std::pair<uint32_t, std::wstring> MKey;
std::map<MKey, float> s_meas;

inline uint32_t PackM(float px, int weight, bool numFont) {
    // 低 14 位字号(×2)、中 5 位字重百位（400/600/700 必须区分！）、高位数字族标记
    uint32_t k = (uint32_t)(px * 2.f + 0.5f) & 0x3FFFu;
    k |= ((uint32_t)(weight / 100) & 0x1Fu) << 14;
    k |= (numFont ? 0x80000000u : 0u);
    return k;
}

// ---------- RenderTarget ----------
void ReleaseRt() {
    if (s_hrt)  { s_hrt->Release();  s_hrt = nullptr; }
    if (s_dcrt) { s_dcrt->Release(); s_dcrt = nullptr; }
    s_rt = nullptr;
}

bool CreateHrt() {
    RECT rc;
    if (!GetClientRect(s_hwnd, &rc)) return false;
    D2D1_SIZE_U px = D2D1::SizeU(
        (UINT)(rc.right > 0 ? rc.right : 1), (UINT)(rc.bottom > 0 ? rc.bottom : 1));
    D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_IGNORE),
        0.f, 0.f);                              // dpi 0 = 默认，随后显式 SetDpi
    HRESULT hr = s_fac->CreateHwndRenderTarget(
        rp, D2D1::HwndRenderTargetProperties(s_hwnd, px, D2D1_PRESENT_OPTIONS_NONE),
        &s_hrt);
    s_lastRtHr = (unsigned long)hr;
    if (FAILED(hr) || !s_hrt) { s_hrt = nullptr; return false; }
    s_rt = s_hrt;
    s_rt->SetDpi((float)s_dpi, (float)s_dpi);
    s_rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    s_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    return true;
}

bool CreateDcrt() {
    // DCRT 固定 BGRA 预乘格式 + 软件（GDI 互操作目标）；ClearType 可用
    D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        0.f, 0.f);
    HRESULT hr = s_fac->CreateDCRenderTarget(&rp, &s_dcrt);
    s_lastRtHr = (unsigned long)hr;
    if (FAILED(hr) || !s_dcrt) { s_dcrt = nullptr; return false; }
    s_rt = s_dcrt;
    s_rt->SetDpi((float)s_dpi, (float)s_dpi);
    s_rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    s_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    return true;
}

bool CreateRt() {
    if (s_remote) return CreateDcrt();          // 远程会话/强制：直接 DCRT
    if (CreateHrt()) return true;               // 本地：HwndRenderTarget 直绘
    ReleaseRt();
    if (CreateDcrt()) return true;              // 硬件失败退 DCRT（GDI 呈现兜底）
    ReleaseRt();
    return false;
}

} // namespace

// ---------- 生命周期 ----------
bool Init(HWND h, UINT dpi, bool forceDcrt) {
    if (s_hwnd) return Ready();                 // 幂等
    s_remote = forceDcrt || GetSystemMetrics(SM_REMOTESESSION) != 0;
    HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                   __uuidof(ID2D1Factory), nullptr, (void**)&s_fac);
    sprintf_s(s_diag, sizeof(s_diag), "fac=%08lx", (unsigned long)hr);
    if (FAILED(hr) || !s_fac) { s_fac = nullptr; return false; }
    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
                             __uuidof(IDWriteFactory), (IUnknown**)&s_dw);
    {
        char tail[64];
        sprintf_s(tail, sizeof(tail), " dw=%08lx", (unsigned long)hr);
        strcat_s(s_diag, tail);
    }
    if (FAILED(hr) || !s_dw) { s_dw = nullptr; return false; }

    s_hwnd = h;
    // DPI 与旧 UI 同源：优先宿主传入（尊重 --dpi 测试钩子），否则窗口实际 DPI
    if (dpi >= 96) {
        s_dpi = dpi;
    } else {
        typedef UINT (WINAPI *Fn)(HWND);
        Fn fn = (Fn)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                          "GetDpiForWindow");
        UINT d = fn ? fn(h) : 96;
        s_dpi = d ? d : 96;
    }
    if (!CreateRt()) {                          // 硬件+DCRT 都失败 = 回退 GDI+
        ReleaseRt();
        s_dw->Release();  s_dw = nullptr;
        s_fac->Release(); s_fac = nullptr;
        s_hwnd = nullptr;
        char tail[64];
        sprintf_s(tail, sizeof(tail), " rt=fail hr=%08lx", s_lastRtHr);
        strcat_s(s_diag, tail);
        return false;
    }
    char tail[64];
    sprintf_s(tail, sizeof(tail), " rt=%s dpi=%u", s_remote ? "dcrt" : "hwnd", s_dpi);
    strcat_s(s_diag, tail);
    return true;
}

void Shutdown() {
    ReleaseRt();
    s_xf.clear();
    for (auto& kv : s_brushes) if (kv.second) kv.second->Release();
    s_brushes.clear();
    for (auto& kv : s_trims) if (kv.second) kv.second->Release();
    s_trims.clear();
    for (auto& kv : s_fmts) if (kv.second) kv.second->Release();
    s_fmts.clear();
    s_meas.clear();
    if (s_dw)  { s_dw->Release();  s_dw = nullptr; }
    if (s_fac) { s_fac->Release(); s_fac = nullptr; }
    s_hwnd = nullptr;
}

bool  Ready() { return s_hwnd && s_fac && s_dw && s_rt; }
HWND  Hwnd()  { return s_hwnd; }
float Scale() { return (float)s_dpi / 96.f; }
bool  RemoteSession() { return s_remote; }
const char* Diag() { return s_diag; }

// ---------- 尺寸/DPI/主题 ----------
void Resize(UINT w, UINT h) {
    if (!s_hrt || !w || !h) return;             // DCRT 尺寸随 BindDC 自动；最小化忽略
    s_hrt->Resize(D2D1::SizeU(w, h));
}

void DpiChanged(HWND h) {
    typedef UINT (WINAPI *Fn)(HWND);
    Fn fn = (Fn)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                      "GetDpiForWindow");
    UINT d = fn ? fn(h) : 96;
    s_dpi = d ? d : 96;
    if (s_rt) s_rt->SetDpi((float)s_dpi, (float)s_dpi);
    // 文本格式/测量的字号全部是 DIP，与物理 DPI 无关，缓存不必清
}

void ThemeChanged() {
    // 字族不随主题变（两套 token 字族一致），只清画刷
    for (auto& kv : s_brushes) if (kv.second) kv.second->Release();
    s_brushes.clear();
}

// ---------- 帧 ----------
bool BeginFrame(HWND h, HDC hdc) {
    if (!s_fac || !s_dw || !s_hwnd) return false;
    if (!s_rt && !CreateRt()) return false;     // 设备重建中
    if (s_dcrt) {
        // DCRT 每帧绑定目标 DC（EndDraw 自动把绘制内容 blit 到该 DC）
        RECT rc;
        if (!GetClientRect(h, &rc) || !hdc) return false;
        s_dcrt->BindDC(hdc, &rc);
    }
    s_rt->BeginDraw();
    return true;
}

void EndFrame() {
    if (!s_rt) return;
    HRESULT hr = s_rt->EndDraw();
    static bool firstLogged = false;
    if (!firstLogged) {
        firstLogged = true;
        char tail[96];
        sprintf_s(tail, sizeof(tail), " frame1 hr=%08lx", (unsigned long)hr);
        strcat_s(s_diag, tail);
    }
    static bool errLogged = false;
    if (FAILED(hr) && !errLogged) {
        errLogged = true;
        TsUpdateLog("d2d enddraw failed hr=%08lx (rt released, will recreate)",
                    (unsigned long)hr);
    }
    if (FAILED(hr)) {
        ReleaseRt();                            // 设备丢失：整体释放，下帧重建
        for (auto& kv : s_brushes) if (kv.second) kv.second->Release();
        s_brushes.clear();
    }
}

// ---------- 画刷 ----------
ID2D1SolidColorBrush* Brush(uint32_t argb) {
    if (!s_rt) return nullptr;
    auto it = s_brushes.find(argb);
    if (it != s_brushes.end()) return it->second;
    ID2D1SolidColorBrush* b = nullptr;
    if (FAILED(s_rt->CreateSolidColorBrush(Col(argb), &b)) || !b) return nullptr;
    s_brushes.emplace(argb, b);
    return b;
}

// ---------- 图元 ----------
void Clear(uint32_t argb) {
    if (s_rt) s_rt->Clear(Col(argb));
}

void FillRect(float x, float y, float w, float h, uint32_t argb) {
    if (!s_rt || w <= 0 || h <= 0) return;
    s_rt->FillRectangle(D2D1::RectF(x, y, x + w, y + h), Brush(argb));
}

void FillRound(float x, float y, float w, float h, float rad, uint32_t argb) {
    if (!s_rt || w <= 0 || h <= 0) return;
    if (rad <= 0.01f) { FillRect(x, y, w, h, argb); return; }
    if (rad * 2.f > w) rad = w * 0.5f;          // 防止圆角大于短边
    if (rad * 2.f > h) rad = h * 0.5f;
    D2D1_ROUNDED_RECT rr = { D2D1::RectF(x, y, x + w, y + h), rad, rad };
    s_rt->FillRoundedRectangle(rr, Brush(argb));
}

void StrokeRound(float x, float y, float w, float h, float rad, float lw, uint32_t argb) {
    if (!s_rt || w <= 0 || h <= 0) return;
    if (rad * 2.f > w) rad = w * 0.5f;
    if (rad * 2.f > h) rad = h * 0.5f;
    D2D1_ROUNDED_RECT rr = { D2D1::RectF(x, y, x + w, y + h), rad, rad };
    s_rt->DrawRoundedRectangle(rr, Brush(argb), lw);
}

void Line(float x1, float y1, float x2, float y2, float lw, uint32_t argb) {
    if (!s_rt) return;
    s_rt->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), Brush(argb), lw);
}

void Polyline(const D2D1_POINT_2F* pts, UINT n, float lw, uint32_t argb) {
    if (!s_rt || !pts || n < 2) return;
    for (UINT i = 0; i + 1 < n; ++i)
        s_rt->DrawLine(pts[i], pts[i + 1], Brush(argb), lw);
}

void FillEllipse(float cx, float cy, float rx, float ry, uint32_t argb) {
    if (!s_rt || rx <= 0 || ry <= 0) return;
    s_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rx, ry), Brush(argb));
}

// ---------- 文本 ----------
void Text(const wchar_t* s, float x, float y, float w, float h,
          float px, uint32_t argb, int align, int weight, bool numFont) {
    if (!s_rt || !s || !*s) return;
    IDWriteTextFormat* f = GetFmt(px, weight, numFont);
    if (!f) return;
    f->SetTextAlignment(align == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER
                        : align == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                     : DWRITE_TEXT_ALIGNMENT_LEADING);
    s_rt->DrawText(s, (UINT32)wcslen(s), f,
                   D2D1::RectF(x, y, x + w, y + h), Brush(argb));
}

float TextWidth(const wchar_t* s, float px, int weight, bool numFont) {
    if (!s_dw || !s || !*s) return 0.f;
    MKey k{ PackM(px, weight, numFont), std::wstring(s) };
    auto it = s_meas.find(k);
    if (it != s_meas.end()) return it->second;

    IDWriteTextFormat* f = GetFmt(px, weight, numFont);
    if (!f) return 0.f;
    IDWriteTextLayout* tl = nullptr;
    float w = 0.f;
    if (SUCCEEDED(s_dw->CreateTextLayout(s, (UINT32)wcslen(s), f,
                                         1e6f, 1e6f, &tl)) && tl) {
        DWRITE_TEXT_METRICS m{};
        tl->GetMetrics(&m);
        w = m.widthIncludingTrailingWhitespace;
        tl->Release();
    }
    if (s_meas.size() > 512) s_meas.clear();
    s_meas.emplace(k, w);
    return w;
}

// ---------- 裁剪/平移 ----------
// 平移用栈配对：PushTranslate 保存当前矩阵再叠加平移，PopTranslate 恢复。
// 骨架里只有滚动容器使用（深度 1），但按通用栈实现，避免隐式配对错误。
void PushClip(float x, float y, float w, float h) {
    if (!s_rt) return;
    s_rt->PushAxisAlignedClip(D2D1::RectF(x, y, x + w, y + h),
                              D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
}

void PopClip() {
    if (s_rt) s_rt->PopAxisAlignedClip();
}

void PushTranslate(float dx, float dy) {
    if (!s_rt) return;
    D2D1_MATRIX_3X2_F m;
    s_rt->GetTransform(&m);
    s_xf.push_back(m);
    m._31 += dx;
    m._32 += dy;
    s_rt->SetTransform(m);
}

void PopTranslate() {
    if (!s_rt || s_xf.empty()) return;
    s_rt->SetTransform(s_xf.back());
    s_xf.pop_back();
}

} // namespace TsD2D
