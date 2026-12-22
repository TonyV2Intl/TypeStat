// D2DBase.h —— Direct2D + DirectWrite 渲染底座（v0.6 第 2 轮）
//
// 原则：
//  * 工厂 / RenderTarget / 画刷 / 文本格式 / 文本测量全部缓存复用，
//    帧内零堆分配（首帧或缓存未命中时的一次性创建除外）。
//  * 坐标一律「逻辑 DIP」：RenderTarget 通过 SetDpi 完成物理换算，
//    绘制代码不再手写缩放乘法（与旧 GDI+ 的 S() 体系同构但解耦）。
//  * 设备丢失（EndDraw 返回 D2DERR_RECREATE_TARGET）自动释放并下帧重建，
//    调用方无感。
//  * ClearType 文本渲染：HwndRenderTarget 直绘路径默认可用，不经过
//    WIC 位图（第 1 轮分析的结论）。
//
// COM 由宿主（TypeStatUI 的 WinMain）在 GUI 线程 CoInitializeEx(STA)，
// 本模块不重复初始化、也不关闭 COM。
#pragma once
#include <windows.h>
#include <d2d1.h>
#include <stdint.h>

namespace TsD2D {

// 创建工厂 + DWrite + RenderTarget。dpi 传 0 = 按窗口实际 DPI；
// forceDcrt = 强制 DC 呈现路径（远程接管的控制台/RDP 中 HwndRenderTarget
// 可能 EndDraw 成功但内容不出屏，此时用 DCRT：D2D 光栅化 + GDI blit）。
// 失败返回 false（调用方应回退 GDI+ 路径，进程继续可用）。
bool  Init(HWND h, UINT dpi = 0, bool forceDcrt = false);
void  Shutdown();
bool  Ready();
HWND  Hwnd();
float Scale();                      // 当前 DPI 缩放（96 DPI = 1.0）
// 最近一次 Init 的诊断串（"fac=xxxxxxxx dw=xxxxxxxx rt=xxxxxxxx"）
const char* Diag();

void  Resize(UINT w, UINT h);       // WM_SIZE（物理像素；0 尺寸/最小化安全）
void  DpiChanged(HWND h);           // WM_DPICHANGED：SetDpi 对齐新缩放
void  ThemeChanged();               // 清画刷缓存（颜色随主题变化）
bool  RemoteSession();              // RDP/远程会话（DCRT 呈现路径）

// 帧生命周期；BeginFrame 返回 false = 设备重建中，本帧跳过（下帧自动恢复）。
// hdc 仅 DCRT（远程会话）模式需要：每帧 BindDC 后绘制，EndDraw 自动 blit。
bool  BeginFrame(HWND h, HDC hdc);
void  EndFrame();

// 缓存画刷（key = 0xAARRGGBB）
ID2D1SolidColorBrush* Brush(uint32_t argb);

// —— 图元（坐标/尺寸全部逻辑 DIP）——
void  Clear(uint32_t argb);
void  FillRect   (float x, float y, float w, float h, uint32_t argb);
void  FillRound  (float x, float y, float w, float h, float rad, uint32_t argb);
void  StrokeRound(float x, float y, float w, float h, float rad, float lw, uint32_t argb);
void  Line       (float x1, float y1, float x2, float y2, float lw, uint32_t argb);
void  Polyline   (const D2D1_POINT_2F* pts, UINT n, float lw, uint32_t argb); // DIP 点
void  FillEllipse(float cx, float cy, float rx, float ry, uint32_t argb);

// —— 文本（DWrite；单行、不折行——杜绝单字孤行；超出矩形被裁剪）——
// align: 0=左 1=中 2=右；文字在矩形内垂直居中；weight 400/700。
// numFont = true 用西文/数字族。
void  Text(const wchar_t* s, float x, float y, float w, float h,
           float px, uint32_t argb, int align = 0, int weight = 400,
           bool numFont = false);
// 文本宽度测量（缓存；用于自适应宽度控件，不会每帧建 TextLayout）
float TextWidth(const wchar_t* s, float px, int weight = 400, bool numFont = false);

// —— 裁剪/平移（滚动容器用；必须严格配对）——
void  PushClip(float x, float y, float w, float h);
void  PopClip();
void  PushTranslate(float dx, float dy);   // DIP
void  PopTranslate();

} // namespace TsD2D
