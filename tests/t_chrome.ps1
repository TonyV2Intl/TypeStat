$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\t_chrome.out"
$L = New-Object System.Collections.Generic.List[string]
$script:L = $L
. "C:\Windows\Temp\ime_helper.ps1"
function L($s) { $script:L.Add([string]$s) }

Add-Type @"
using System;
using System.Text;
using System.Runtime.InteropServices;
public class Win {
  public delegate bool EnumProc(IntPtr h, IntPtr lp);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr lp);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  public static IntPtr FindByClassTitle(string cls, string titlePart) {
    IntPtr found = IntPtr.Zero;
    EnumWindows((h, lp) => {
      if (!IsWindowVisible(h)) return true;
      var sb = new StringBuilder(512); GetClassNameW(h, sb, 512);
      if (sb.ToString() != cls) return true;
      var tb = new StringBuilder(512); GetWindowTextW(h, tb, 512);
      if (tb.ToString().IndexOf(titlePart, StringComparison.OrdinalIgnoreCase) >= 0) { found = h; return false; }
      return true;
    }, IntPtr.Zero);
    return found;
  }
}
"@

try {
    $sid = (Get-Process -Id $PID).SessionId
    L "SessionId=$sid"

    $html = @'
<!doctype html><html><head><meta charset="utf-8"><title>TypeStat Test</title>
<style>
  html,body{margin:0;padding:0;background:#fff;font:16px "Microsoft YaHei"}
  #ta{position:absolute;left:0;top:0;right:0;bottom:140px;width:100%;box-sizing:border-box;
      border:2px solid #4a90d9;font-size:20px;padding:10px}
  #pw{position:absolute;left:20px;bottom:40px;width:420px;height:40px;font-size:18px;border:2px solid #d94a4a}
  #tip{position:absolute;left:20px;bottom:100px;color:#888}
</style></head><body>
<textarea id="ta"></textarea>
<div id="tip">下方为密码框（隐私检查）</div>
<input id="pw" type="password">
</body></html>
'@
    [IO.File]::WriteAllText("C:\Windows\Temp\ts_test.html", $html, (New-Object Text.UTF8Encoding($false)))

    Get-Process chrome -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $sid } | Stop-Process -Force
    Start-Sleep -Milliseconds 600
    Remove-Item "C:\Windows\Temp\chromets" -Recurse -Force -ErrorAction SilentlyContinue

    $chrome = "C:\Program Files\Google\Chrome\Application\chrome.exe"
    $args = @("--no-first-run","--no-default-browser-check","--disable-sync",
              "--user-data-dir=C:\Windows\Temp\chromets","--new-window",
              "file:///C:/Windows/Temp/ts_test.html")
    $cp = Start-Process -FilePath $chrome -ArgumentList $args -PassThru
    L "chrome pid=$($cp.Id)"

    $hwnd = [IntPtr]::Zero
    for ($i = 0; $i -lt 80; $i++) {
        Start-Sleep -Milliseconds 150
        $hwnd = [Win]::FindByClassTitle("Chrome_WidgetWin_1", "TypeStat Test")
        if ($hwnd -ne [IntPtr]::Zero) { break }
    }
    L "chrome hwnd=$hwnd"
    if ($hwnd -eq [IntPtr]::Zero) { throw "chrome 窗口未出现" }

    [Ime4]::Force($hwnd)
    Start-Sleep -Milliseconds 1500

    # 视口原点：客户区左上角；页面里 textarea 铺满上半屏，点窗口中心必落在其中
    $cr = New-Object Ime4+RECT
    [Ime4]::GetClientRect($hwnd, [ref]$cr) | Out-Null
    $pt = New-Object Ime4+POINT
    $pt.X = 0; $pt.Y = 0
    [Ime4]::ClientToScreen($hwnd, [ref]$pt) | Out-Null
    $cx = [int](($cr.Right - $cr.Left) / 2); $cy = [int](($cr.Bottom - $cr.Top) / 2)
    L "client=$($cr.Right)x$($cr.Bottom) origin=($($pt.X),$($pt.Y)) click=($cx,$cy)"
    [Ime4]::Click($pt.X + $cx, $pt.Y + $cy)
    L ("fg=" + ([Ime4]::GetForegroundWindow() -eq $hwnd))

    # 探测输入法模式
    [Ime4]::Tap(0x41, 40, 600)
    Start-Sleep -Milliseconds 700
    [Ime4]::Tap(0x1B, 40, 400)   # 组合中则取消，避免复制时被提交成字母
    [Ime4]::SetClip("")
    [Ime4]::Ctrl(0x41); [Ime4]::Ctrl(0x43)
    Start-Sleep -Milliseconds 400
    $probe = [Ime4]::GetClip()
    L "mode probe clip=[$probe]"
    if ($probe.Length -gt 0) {
        L "英文模式 -> Shift 切中文"
        [Ime4]::TapShift(); Start-Sleep -Milliseconds 600
    } else {
        L "中文模式（'a' 未落字）-> ESC"
        [Ime4]::Tap(0x1B, 40, 300)
    }
    # 清空
    [Ime4]::Ctrl(0x41); [Ime4]::Tap(0x2E, 40, 400)
    [Ime4]::Ctrl(0x41); [Ime4]::Tap(0x2E, 40, 400)
    Start-Sleep -Milliseconds 400

    ResetStats
    $base = Snap "baseline"

    # P1 上屏
    $a = $base
    foreach ($vk in 0x4E,0x49,0x48,0x41,0x4F) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 700
    [Ime4]::Key(0x20)
    Start-Sleep -Milliseconds 1000
    $b = Snap "p1-after"
    D $a $b "P1_commit_nihao"

    # P2 英文直通
    [Ime4]::TapShift(); Start-Sleep -Milliseconds 600
    $a = $b
    foreach ($vk in 0x41,0x42,0x43) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 900
    $b = Snap "p2-after"
    D $a $b "P2_passthru_abc"

    # P3 粘贴
    [Ime4]::SetClip("PASTED")
    Start-Sleep -Milliseconds 200
    $a = $b
    [Ime4]::CtrlV()
    Start-Sleep -Milliseconds 900
    $b = Snap "p3-after"
    D $a $b "P3_paste_6"

    # 读回 textarea 内容（地面真值）
    [Ime4]::SetClip("")
    [Ime4]::Ctrl(0x41); [Ime4]::Ctrl(0x43)
    Start-Sleep -Milliseconds 500
    $taText = [Ime4]::GetClip()
    L ("textarea clip=[$taText] len=" + $taText.Length)

    # P4 密码框：Tab 到密码框
    $beforePwd = $b
    [Ime4]::Tap(0x09, 40, 500)
    L "tab -> password"
    foreach ($vk in 0x41,0x42,0x43,0x31,0x32,0x33) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 1000
    $b = Snap "p4-after"
    D $beforePwd $b "P4_password_6chars"
    Shot "C:\Windows\Temp\chrome_pwd.png"

    $s = Snap "final"
    $counted = $s.commit + $s.passthru   # 口径：粘贴不计入打字量
    L ("RECONCILE typed=$counted boxLen=" + $taText.Length + " boxMinusPaste=" + ($taText.Length - $s.bulk) + " diff=" + ($counted - ($taText.Length - $s.bulk)) + " bulk=" + $s.bulk)
    L ("FULLSTATS " + ((& "C:\ProgramData\TypeStat\TypeStatLoader.exe" --stats 2>$null | Out-String).Trim()))
} catch {
    L ("EXCEPTION: " + $_.Exception.Message)
    L ($_.ScriptStackTrace)
} finally {
    [IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
}
