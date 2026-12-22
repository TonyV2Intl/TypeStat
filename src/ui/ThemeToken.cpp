// ThemeToken.cpp —— Light/Dark 两套 token 常量与当前主题管理
//
// 主题状态只在这里维护；切换主题后调用方负责 TsD2D::ThemeChanged()
// （清画刷缓存）并触发整窗重绘，本模块不依赖任何绘制代码。
#include "ThemeToken.h"
#include <windows.h>

namespace TsTheme {

namespace {

// ---------- 浅色（设计稿 :root） ----------
const Tok kLight = {
    /*background     */ 0xFFF3F2EF,
    /*foreground     */ 0xFF1C1B19,
    /*card           */ 0xFFFCFBF9,
    /*cardFg         */ 0xFF1C1B19,
    /*popover        */ 0xFFFAF9F7,
    /*muted          */ 0xFFEAE8E3,
    /*mutedFg        */ 0xFF5C5A54,
    /*subtleFg       */ 0xFF807D75,
    /*border         */ 0xFFDEDBD4,
    /*borderStrong   */ 0xFFC8C4BB,
    /*input          */ 0xFFF8F7F4,
    /*chrome         */ 0xFFECEAE5,
    /*surface2       */ 0xFFF0EEE9,
    /*primary        */ 0xFF0F5FA6,
    /*primaryHover   */ 0xFF0B4E8A,
    /*primarySoft    */ 0xFFE3EEF8,
    /*primaryFg      */ 0xFFFFFFFF,
    /*ring           */ 0xFF0F5FA6,
    /*chartBar       */ 0xFFA9C2DA,
    /*chartBarStrong */ 0xFF0F5FA6,
    /*success        */ 0xFF0B6B5A,
    /*successSoft    */ 0xFFE2F0EC,
    /*trustBorder    */ 0xFFBFDDD5,
    /*trustMuted     */ 0xFF3F6E63,
    /*trustIconBg    */ 0xFFCDE7DF,
    /*trustChipBg    */ 0xFFF2FAF7,
    /*warning        */ 0xFF84560A,
    /*warningSoft    */ 0xFFF8EEDA,
    /*warningBorder  */ 0xFFE2C489,
    /*error          */ 0xFF9E3728,
    /*errorSoft      */ 0xFFF8E6E2,
    /*errorBorder    */ 0xFFE3B8AE,
    /*errorFg        */ 0xFFFFFFFF,
    /*switchKnob     */ 0xFFFFFFFF,
    /*closeHover     */ 0xFFC42B1C,
    /*scrim          */ 0x881C1B19,
    /* rSm rMd rLg   */ 4.f, 8.f, 12.f,
    /* 间距           */ 24.f, 16.f, 8.f, 16.f,
    /* 字号           */ 17.f, 13.5f, 13.f, 12.f, 11.f, 9.5f, 36.f,
    /* 字族           */ L"Microsoft YaHei UI", L"Segoe UI",
    /*dark            */ false,
};

// ---------- 深色（设计稿 .dark） ----------
const Tok kDark = {
    /*background     */ 0xFF191B1E,
    /*foreground     */ 0xFFF1EFEA,
    /*card           */ 0xFF22252A,
    /*cardFg         */ 0xFFF1EFEA,
    /*popover        */ 0xFF2A2D33,
    /*muted          */ 0xFF2A2D32,
    /*mutedFg        */ 0xFFB8B5AD,
    /*subtleFg       */ 0xFF8C8A83,
    /*border         */ 0xFF34383F,
    /*borderStrong   */ 0xFF4A4F57,
    /*input          */ 0xFF1E2125,
    /*chrome         */ 0xFF141619,
    /*surface2       */ 0xFF272A2F,
    /*primary        */ 0xFF6DB8F0,
    /*primaryHover   */ 0xFF8AC8F5,
    /*primarySoft    */ 0xFF1C3245,
    /*primaryFg      */ 0xFF0A1A29,
    /*ring           */ 0xFF6DB8F0,
    /*chartBar       */ 0xFF3F5A70,
    /*chartBarStrong */ 0xFF6DB8F0,
    /*success        */ 0xFF66CFB7,
    /*successSoft    */ 0xFF15322C,
    /*trustBorder    */ 0xFF2B554B,
    /*trustMuted     */ 0xFF9BC9BE,
    /*trustIconBg    */ 0xFF1C4038,
    /*trustChipBg    */ 0xFF193A33,
    /*warning        */ 0xFFF0B65A,
    /*warningSoft    */ 0xFF352916,
    /*warningBorder  */ 0xFF6A5227,
    /*error          */ 0xFFF08C7C,
    /*errorSoft      */ 0xFF3A211D,
    /*errorBorder    */ 0xFF6E3E36,
    /*errorFg        */ 0xFF2A0D09,
    /*switchKnob     */ 0xFF0A1A29,
    /*closeHover     */ 0xFFC42B1C,
    /*scrim          */ 0xAA000000,
    /* rSm rMd rLg   */ 4.f, 8.f, 12.f,
    /* 间距           */ 24.f, 16.f, 8.f, 16.f,
    /* 字号           */ 17.f, 13.5f, 13.f, 12.f, 11.f, 9.5f, 36.f,
    /* 字族           */ L"Microsoft YaHei UI", L"Segoe UI",
    /*dark            */ true,
};

const Tok* g_cur = &kLight;
bool g_manual = false;   // Ctrl+T 手动翻转后不再跟随系统

// 读系统 AppsUseLightTheme（键缺失按浅色）。与 TypeStatUI.cpp 的 ReadSysDark
// 各自独立，不改动旧代码。
bool ReadSysDark() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &k) != ERROR_SUCCESS)
        return false;
    DWORD v = 1, sz = sizeof(v);
    RegQueryValueExW(k, L"AppsUseLightTheme", nullptr, nullptr, (BYTE*)&v, &sz);
    RegCloseKey(k);
    return v == 0;
}

} // namespace

const Tok* Current() { return g_cur; }

void SetDark(bool dark) {
    g_manual = true;
    const Tok* want = dark ? &kDark : &kLight;
    if (want != g_cur) g_cur = want;
}

bool IsDark() { return g_cur->dark; }

bool RefreshFromSystem() {
    if (g_manual) return false;                 // 手动模式优先
    const Tok* want = ReadSysDark() ? &kDark : &kLight;
    if (want == g_cur) return false;
    g_cur = want;
    return true;
}

} // namespace TsTheme
