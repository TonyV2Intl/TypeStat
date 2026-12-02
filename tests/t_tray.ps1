$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\t_tray.out"
$L = New-Object System.Collections.Generic.List[string]
$script:L = $L
. "C:\Windows\Temp\ime_helper.ps1"
function L($s) { $script:L.Add([string]$s) }

Add-Type @"
using System; using System.Runtime.InteropServices; using System.Text;
public class TrayHit {
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindowW(string c, string t);
  [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
}
"@

try {
    $h = [TrayHit]::FindWindowW("TypeStatLoaderWnd", [NullString]::Value)
    L ("loader hwnd=" + $h)
    if ($h -eq [IntPtr]::Zero) { throw "loader window not found" }

    Get-Process TypeStatUI -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Milliseconds 400

    # 右键菜单：先把鼠标放好，再投递 WM_TRAY(RBUTTONUP)，菜单会出现在光标处
    [TrayHit]::SetCursorPos(600, 300) | Out-Null
    Start-Sleep -Milliseconds 200
    [TrayHit]::PostMessageW($h, 0x8001, [IntPtr]::Zero, [IntPtr]0x0205) | Out-Null   # WM_APP+1, WM_RBUTTONUP
    Start-Sleep -Milliseconds 900
    Shot "C:\Windows\Temp\tray_menu.png"

    # 菜单从光标 (600,300) 展开；第二项「查看统计」约在 (663,337)
    # 键盘不可靠：窗口不是前台时按键会落到别的窗口，直接点菜单项
    [Ime4]::Click(663, 337)
    Start-Sleep -Milliseconds 800
    Start-Sleep -Milliseconds 2500

    $ui = Get-Process TypeStatUI -ErrorAction SilentlyContinue
    L ("after menu: uiProcs=" + @($ui).Count)
    if ($ui) { $ui[0].Refresh(); L ("ui hwnd=" + $ui[0].MainWindowHandle) }
    Shot "C:\Windows\Temp\tray_ui.png"

    $ldr = Get-Process TypeStatLoader -ErrorAction SilentlyContinue
    $srv = Get-Process TypeStatServer -ErrorAction SilentlyContinue
    L ("loader=" + [bool]$ldr + " server=" + [bool]$srv)

    # 再点一次菜单，验证单实例（不会开出第二个）
    $h2 = [TrayHit]::FindWindowW("TypeStatLoaderWnd", [NullString]::Value)
    [TrayHit]::SetCursorPos(600, 300) | Out-Null
    [TrayHit]::PostMessageW($h2, 0x8001, [IntPtr]::Zero, [IntPtr]0x0205) | Out-Null
    Start-Sleep -Milliseconds 900
    [Ime4]::Click(663, 337)
    Start-Sleep -Milliseconds 2000
    L ("after second menu: uiProcs=" + @(Get-Process TypeStatUI -ErrorAction SilentlyContinue).Count)
} catch {
    L ("EXCEPTION: " + $_.Exception.Message)
} finally {
    [IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
}
