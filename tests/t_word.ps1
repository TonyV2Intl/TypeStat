$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\t_word.out"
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

    Get-Process WINWORD -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $sid } | Stop-Process -Force
    Start-Sleep -Milliseconds 800

    $docPath = "C:\Windows\Temp\ts_word.docx"
    Remove-Item $docPath -ErrorAction SilentlyContinue
    # 用 COM 建一个空文档，避免 Word 启动页
    $ok = $false
    try {
        $wa = New-Object -ComObject Word.Application
        $wa.Visible = $false
        $wa.DisplayAlerts = 0
        $d = $wa.Documents.Add()
        $d.SaveAs2($docPath, 16)   # wdFormatDocumentDefault
        $d.Close(0)
        $wa.Quit()
        [void][Runtime.InteropServices.Marshal]::ReleaseComObject($wa)
        $ok = $true
        L "COM 建文档成功"
    } catch {
        L ("COM 建文档失败: " + $_.Exception.Message)
    }
    Start-Sleep -Milliseconds 800
    if (-not (Test-Path $docPath)) { throw "没有可用的 docx" }

    Remove-Item "C:\ProgramData\TypeStat\core.log" -ErrorAction SilentlyContinue
    $env:TYPESTAT_DEBUG = "1"

    $wp = Start-Process -FilePath "C:\Program Files\Microsoft Office\root\Office16\WINWORD.EXE" -ArgumentList @("`"$docPath`"") -PassThru
    L "winword pid=$($wp.Id)"

    $hwnd = [IntPtr]::Zero
    for ($i = 0; $i -lt 120; $i++) {
        Start-Sleep -Milliseconds 250
        $hwnd = [Win]::FindByClassTitle("OpusApp", "ts_word")
        if ($hwnd -ne [IntPtr]::Zero) { break }
    }
    L "word hwnd=$hwnd"
    if ($hwnd -eq [IntPtr]::Zero) { throw "Word 窗口未出现" }

    [Ime4]::Force($hwnd)
    [Ime4]::ShowWindow($hwnd, 3) | Out-Null   # SW_MAXIMIZE：窗口不满屏时按客户区算坐标会点到窗外
    Start-Sleep -Milliseconds 2500
    Shot "C:\Windows\Temp\word_open.png"

    $cr = New-Object Ime4+RECT
    [Ime4]::GetClientRect($hwnd, [ref]$cr) | Out-Null
    $pt = New-Object Ime4+POINT
    $pt.X = 0; $pt.Y = 0
    [Ime4]::ClientToScreen($hwnd, [ref]$pt) | Out-Null
    $w = $cr.Right - $cr.Left; $h = $cr.Bottom - $cr.Top
    L "word client=${w}x${h} origin=($($pt.X),$($pt.Y))"
    [Ime4]::Click($pt.X + [int]($w/2), $pt.Y + [int]($h*0.55))
    Start-Sleep -Milliseconds 500
    if (-not ([Ime4]::GetForegroundWindow() -eq $hwnd)) {
        L "首次点击未取得焦点，重试"
        [Ime4]::Force($hwnd)
        [Ime4]::Click($pt.X + [int]($w/2), $pt.Y + [int]($h*0.55))
    }
    L ("fg=" + ([Ime4]::GetForegroundWindow() -eq $hwnd))

    # 探测输入法模式
    [Ime4]::Tap(0x41, 40, 600)
    Start-Sleep -Milliseconds 700
    [Ime4]::Tap(0x1B, 40, 400)   # 组合中则取消，避免复制时被提交成字母
    [Ime4]::SetClip("")
    [Ime4]::Ctrl(0x41); [Ime4]::Ctrl(0x43)
    Start-Sleep -Milliseconds 600
    $probe = [Ime4]::GetClip()
    L "mode probe clip=[$probe]"
    if ($probe.Length -gt 0) { L "英文 -> Shift 切中文"; [Ime4]::TapShift(); Start-Sleep -Milliseconds 600 }
    else { L "中文（'a' 未落字）-> ESC"; [Ime4]::Tap(0x1B, 40, 300) }
    [Ime4]::Ctrl(0x41); [Ime4]::Tap(0x2E, 40, 500)
    [Ime4]::Ctrl(0x41); [Ime4]::Tap(0x2E, 40, 500)
    Start-Sleep -Milliseconds 400

    ResetStats
    $base = Snap "baseline"

    # P1 上屏
    $a = $base
    foreach ($vk in 0x4E,0x49,0x48,0x41,0x4F) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 800
    [Ime4]::Key(0x20)
    Start-Sleep -Milliseconds 1200
    $b = Snap "p1-after"
    D $a $b "P1_commit_nihao"

    # P2 上屏 2
    $a = $b
    foreach ($vk in 0x53,0x48,0x49,0x4A,0x49,0x45) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 800
    [Ime4]::Key(0x20)
    Start-Sleep -Milliseconds 1200
    $b = Snap "p2-after"
    D $a $b "P2_commit_shijie"

    # P3 英文直通
    [Ime4]::TapShift(); Start-Sleep -Milliseconds 600
    $a = $b
    foreach ($vk in 0x41,0x42,0x43,0x44,0x45,0x46) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 1200
    $b = Snap "p3-after"
    D $a $b "P3_passthru_abcdef"

    # P4 粘贴
    [Ime4]::SetClip("PASTED")
    Start-Sleep -Milliseconds 300
    $a = $b
    [Ime4]::CtrlV()
    Start-Sleep -Milliseconds 1200
    $b = Snap "p4-after"
    D $a $b "P4_paste_6"

    # 读回文档
    [Ime4]::SetClip("")
    [Ime4]::Ctrl(0x41); [Ime4]::Ctrl(0x43)
    Start-Sleep -Milliseconds 800
    $txt = [Ime4]::GetClip()
    $clean = $txt -replace "[`r`n]", ""
    L ("word doc=[" + $txt + "] lenRaw=" + $txt.Length + " lenClean=" + $clean.Length)

    $s = Snap "final"
    $counted = $s.commit + $s.passthru   # 口径：粘贴不计入打字量
    L ("RECONCILE typed=$counted docLen=" + $clean.Length + " docMinusPaste=" + ($clean.Length - $s.bulk) + " diff=" + ($counted - ($clean.Length - $s.bulk)) + " bulk=" + $s.bulk)
    L ("FULLSTATS " + ((& "C:\ProgramData\TypeStat\TypeStatLoader.exe" --stats 2>$null | Out-String).Trim()))
    Shot "C:\Windows\Temp\word_typed.png"
} catch {
    L ("EXCEPTION: " + $_.Exception.Message)
    L ($_.ScriptStackTrace)
} finally {
    if (Test-Path "C:\ProgramData\TypeStat\core.log") {
        L "--- core.log ---"
        foreach ($ln in [IO.File]::ReadAllLines("C:\ProgramData\TypeStat\core.log")) { L ("  | " + $ln) }
    }
    [IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
}
