param(
    [int]$DelayMs = $(if ($env:TS_DELAY) { [int]$env:TS_DELAY } else { -1 }),
    [string]$Tag = $(if ($env:TS_TAG) { $env:TS_TAG } else { "main" })
)
$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\t_notepad_$Tag.out"
$L = New-Object System.Collections.Generic.List[string]
function L($s) { $script:L.Add([string]$s) }

function GetStats {
    $j = & "C:\ProgramData\TypeStat\TypeStatLoader.exe" --stats 2>$null
    try { return (($j | Out-String).Trim() | ConvertFrom-Json) } catch { return $null }
}
function SumOf($s) {
    if (-not $s) { return @{commit=0;passthru=0;bulk=0;cancel=0;pwd=0;noop=0;init=0} }
    return @{
        commit=$s.totals.commit; passthru=$s.totals.passthru; bulk=$s.totals.bulk
        cancel=$s.totals.cancel; pwd=$s.totals.pwd_skip; noop=$s.totals.noop; init=$s.totals.init
    }
}
function Snap($label) {
    $s = SumOf (GetStats)
    L ("SNAP [$label] commit=$($s.commit) passthru=$($s.passthru) bulk=$($s.bulk) cancel=$($s.cancel) pwd=$($s.pwd) noop=$($s.noop) init=$($s.init)")
    return $s
}
function D($a, $b, $name) {
    L ("DELTA [$name] commit=+$($b.commit-$a.commit) passthru=+$($b.passthru-$a.passthru) bulk=+$($b.bulk-$a.bulk) cancel=+$($b.cancel-$a.cancel) pwd=+$($b.pwd-$a.pwd) noop=+$($b.noop-$a.noop)")
}

try {
    Add-Type -AssemblyName System.Drawing, System.Windows.Forms
    Add-Type @"
using System;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

public class Ime4 {
  [StructLayout(LayoutKind.Sequential)]
  public struct KEYBDINPUT { public ushort wVk; public ushort wScan; public uint dwFlags; public uint time; public IntPtr dwExtraInfo; }
  [StructLayout(LayoutKind.Explicit, Size = 40)]
  public struct INPUT { [FieldOffset(0)] public uint type; [FieldOffset(8)] public KEYBDINPUT ki; }
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }

  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, INPUT[] p, int cb);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool f);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
  [DllImport("user32.dll")] public static extern IntPtr SetFocus(IntPtr h);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr SendMessageW(IntPtr h, uint m, IntPtr w, StringBuilder l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr SendMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr FindWindowExW(IntPtr p, IntPtr a, string c, string t);
  [DllImport("user32.dll")] public static extern uint MapVirtualKey(uint code, uint type);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, uint dx, uint dy, uint d, UIntPtr e);
  [DllImport("imm32.dll")] public static extern IntPtr ImmGetContext(IntPtr hwnd);
  [DllImport("imm32.dll")] public static extern bool ImmGetConversionStatus(IntPtr himc, out int conv, out int sent);
  [DllImport("imm32.dll")] public static extern bool ImmReleaseContext(IntPtr hwnd, IntPtr himc);
  [DllImport("user32.dll")] public static extern bool OpenClipboard(IntPtr h);
  [DllImport("user32.dll")] public static extern bool EmptyClipboard();
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr SetClipboardData(uint fmt, IntPtr mem);
  [DllImport("user32.dll")] public static extern IntPtr CloseClipboard();
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr GlobalAlloc(uint flags, UIntPtr bytes);
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode)] public static extern IntPtr GlobalLock(IntPtr h);
  [DllImport("kernel32.dll")] public static extern bool GlobalUnlock(IntPtr h);

  public const uint KEYEVENTF_KEYUP = 0x0002;
  public const uint MOUSEEVENTF_LEFTDOWN = 0x0002, MOUSEEVENTF_LEFTUP = 0x0004;

  static INPUT[] K(ushort vk, bool up) {
    INPUT[] a = new INPUT[1];
    a[0].type = 1; a[0].ki.wVk = vk;
    a[0].ki.wScan = (ushort)MapVirtualKey(vk, 0);
    if (up) a[0].ki.dwFlags = KEYEVENTF_KEYUP;
    return a;
  }
  public static void Tap(ushort vk, int holdMs, int gapMs) {
    SendInput(1, K(vk, false), Marshal.SizeOf(typeof(INPUT)));
    Thread.Sleep(holdMs);
    SendInput(1, K(vk, true), Marshal.SizeOf(typeof(INPUT)));
    Thread.Sleep(gapMs);
  }
  public static void Key(ushort vk) { Tap(vk, 40, 120); }
  public static void TapShift() { Tap(0x10, 70, 600); }
  public static void Click(int x, int y) {
    SetCursorPos(x, y); Thread.Sleep(120);
    mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, UIntPtr.Zero); Thread.Sleep(60);
    mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, UIntPtr.Zero); Thread.Sleep(400);
  }
  public static string GetTextOf(IntPtr h) {
    int n = (int)SendMessageW(h, 0x000E, IntPtr.Zero, IntPtr.Zero);
    if (n <= 0) return "";
    if (n > 16384) n = 16384;
    var sb = new StringBuilder(n + 2);
    SendMessageW(h, 0x000D, (IntPtr)(n + 1), sb);
    return sb.ToString();
  }
  public static void Force(IntPtr h) {
    uint pid; uint tid = GetWindowThreadProcessId(h, out pid);
    uint me = GetCurrentThreadId();
    AttachThreadInput(me, tid, true);
    ShowWindow(h, 9); SetForegroundWindow(h); SetFocus(h);
    AttachThreadInput(me, tid, false);
    Thread.Sleep(400);
  }
  public static int ConvMode(IntPtr hwnd) {
    IntPtr himc = ImmGetContext(hwnd);
    if (himc == IntPtr.Zero) return -1;
    int conv, sent;
    bool ok = ImmGetConversionStatus(himc, out conv, out sent);
    ImmReleaseContext(hwnd, himc);
    return ok ? conv : -1;
  }
  public static void SetClip(string s) {
    OpenClipboard(IntPtr.Zero); EmptyClipboard();
    IntPtr mem = GlobalAlloc(0x0042, (UIntPtr)((s.Length + 1) * 2));
    IntPtr p = GlobalLock(mem);
    Marshal.Copy(s.ToCharArray(), 0, p, s.Length);
    Marshal.WriteInt16(p, s.Length * 2, 0);
    GlobalUnlock(mem);
    SetClipboardData(13, mem);
    CloseClipboard();
  }
  public static void CtrlV() { Ctrl(0x56); }
  public static void Ctrl(ushort vk) {
    SendInput(1, K(0x11, false), Marshal.SizeOf(typeof(INPUT))); Thread.Sleep(30);
    SendInput(1, K(vk, false), Marshal.SizeOf(typeof(INPUT))); Thread.Sleep(40);
    SendInput(1, K(vk, true), Marshal.SizeOf(typeof(INPUT))); Thread.Sleep(30);
    SendInput(1, K(0x11, true), Marshal.SizeOf(typeof(INPUT))); Thread.Sleep(250);
  }
}
"@

    $sid = (Get-Process -Id $PID).SessionId
    L "SessionId=$sid tag=$Tag delay=$DelayMs"

    Get-Process notepad -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $sid } | ForEach-Object { $_.Kill() }
    Start-Sleep -Milliseconds 500

    Remove-Item "C:\ProgramData\TypeStat\core.log" -ErrorAction SilentlyContinue
    $env:TYPESTAT_DEBUG = "1"
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $p = Start-Process notepad.exe -PassThru
    $hwnd = [IntPtr]::Zero
    for ($i = 0; $i -lt 80; $i++) {
        Start-Sleep -Milliseconds 80
        $p.Refresh()
        if ($p.MainWindowHandle -ne 0) { $hwnd = $p.MainWindowHandle; break }
    }
    $winMs = $sw.ElapsedMilliseconds
    L "notepad pid=$($p.Id) hwnd=$hwnd windowMs=$winMs"
    if ($hwnd -eq [IntPtr]::Zero) { throw "notepad 窗口未出现" }

    [Ime4]::Force($hwnd)
    $edit = [Ime4]::FindWindowExW($hwnd, [IntPtr]::Zero, "RichEditD2DPT", $null)
    if ($edit -eq [IntPtr]::Zero) { throw "找不到 RichEditD2DPT" }
    $r = New-Object Ime4+RECT
    [Ime4]::GetWindowRect($edit, [ref]$r) | Out-Null
    [Ime4]::Click([int](($r.Left + $r.Right) / 2), [int]($r.Top + 40))
    L ("fg = " + ([Ime4]::GetForegroundWindow() -eq $hwnd) + " edit=" + $edit)

    # 探测当前输入法模式：打一个 'a'，看它是否直接落到文档
    [Ime4]::Tap(0x41, 40, 400)
    Start-Sleep -Milliseconds 500
    $probe = [Ime4]::GetTextOf($edit)
    L ("mode probe: doc=[" + $probe + "] convMode=" + [Ime4]::ConvMode($hwnd))
    if ($probe.Length -gt 0) {
        L "当前是英文模式，Shift 切中文"
        [Ime4]::TapShift(); Start-Sleep -Milliseconds 500
        L ("after shift convMode=" + [Ime4]::ConvMode($hwnd))
    } else {
        L "当前是中文模式（'a' 进入组合未落字），ESC 取消"
        [Ime4]::Tap(0x1B, 40, 300)
    }
    # 清空文档：删除不产生字符，不计入统计
    [Ime4]::Ctrl(0x41); [Ime4]::Tap(0x2E, 40, 400)
    [Ime4]::Ctrl(0x41); [Ime4]::Tap(0x2E, 40, 400)
    Start-Sleep -Milliseconds 400
    L ("after clear doc=[" + [Ime4]::GetTextOf($edit) + "]")

    # 清空计数，建立干净基线
    & "C:\ProgramData\TypeStat\TypeStatLoader.exe" --stats --reset 2>$null | Out-Null
    Start-Sleep -Milliseconds 300

    # ---------- 时序模式：延迟 N 毫秒后立刻打字，看是否被统计 ----------
    if ($DelayMs -ge 0) {
        if ($DelayMs -gt 0) { Start-Sleep -Milliseconds $DelayMs }
        $typeAt = $sw.ElapsedMilliseconds
        $a = Snap "timing-before"
        foreach ($vk in 0x4E,0x49,0x48,0x41,0x4F) { [Ime4]::Tap([uint16]$vk, 20, 40) }
        [Ime4]::Tap(0x20, 20, 60)
        Start-Sleep -Milliseconds 2000
        $b = Snap "timing-after"
        D $a $b "TIMING"
        $doc = [Ime4]::GetTextOf($edit)
        L ("TIMING_RESULT delay=$DelayMs typeAtMs=$typeAt windowMs=$winMs commit=$($b.commit-$a.commit) docLen=" + $doc.Length + " doc=[" + $doc + "]")
        $p.CloseMainWindow() | Out-Null
        return
    }

    $before = Snap "baseline"

    # ---------- P1 上屏 1 ----------
    $a = $before
    foreach ($vk in 0x4E,0x49,0x48,0x41,0x4F) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 700
    [Ime4]::Key(0x20)
    Start-Sleep -Milliseconds 900
    $b = Snap "p1-after"
    D $a $b "P1_commit_nihao"
    L ("doc1=[" + [Ime4]::GetTextOf($edit) + "] len=" + ([Ime4]::GetTextOf($edit)).Length)

    # ---------- P2 上屏 2 ----------
    $a = $b
    foreach ($vk in 0x53,0x48,0x49,0x4A,0x49,0x45) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 700
    [Ime4]::Key(0x20)
    Start-Sleep -Milliseconds 900
    $b = Snap "p2-after"
    D $a $b "P2_commit_shijie"
    L ("doc2=[" + [Ime4]::GetTextOf($edit) + "] len=" + ([Ime4]::GetTextOf($edit)).Length)

    # ---------- P3 英文直通 ----------
    [Ime4]::TapShift(); Start-Sleep -Milliseconds 500
    L ("p3 convMode=" + [Ime4]::ConvMode($hwnd))
    $a = $b
    foreach ($vk in 0x41,0x42,0x43,0x44,0x45,0x46) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 900
    $b = Snap "p3-after"
    D $a $b "P3_passthru_abcdef"
    L ("doc3=[" + [Ime4]::GetTextOf($edit) + "] len=" + ([Ime4]::GetTextOf($edit)).Length)

    # ---------- P4 粘贴 ----------
    [Ime4]::SetClip("PASTED")
    Start-Sleep -Milliseconds 200
    $a = $b
    [Ime4]::CtrlV()
    Start-Sleep -Milliseconds 900
    $b = Snap "p4-after"
    D $a $b "P4_paste_6"
    L ("doc4=[" + [Ime4]::GetTextOf($edit) + "] len=" + ([Ime4]::GetTextOf($edit)).Length)

    # ---------- P5 ESC 取消 ----------
    [Ime4]::TapShift(); Start-Sleep -Milliseconds 500   # 回中文
    L ("p5 convMode=" + [Ime4]::ConvMode($hwnd))
    $a = $b
    foreach ($vk in 0x4E,0x49,0x48,0x41,0x4F) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 700
    [Ime4]::Key(0x1B)
    Start-Sleep -Milliseconds 900
    $b = Snap "p5-after"
    D $a $b "P5_esc_cancel"
    L ("doc5=[" + [Ime4]::GetTextOf($edit) + "] len=" + ([Ime4]::GetTextOf($edit)).Length)

    # ---------- P6 连续快速上屏 ----------
    $a = $b
    foreach ($vk in 0x4E,0x49,0x48,0x41,0x4F) { [Ime4]::Tap([uint16]$vk, 20, 30) }
    [Ime4]::Tap(0x20, 20, 60)
    foreach ($vk in 0x53,0x48,0x49,0x4A,0x49,0x45) { [Ime4]::Tap([uint16]$vk, 20, 30) }
    [Ime4]::Tap(0x20, 20, 60)
    Start-Sleep -Milliseconds 1500
    $b = Snap "p6-after"
    D $a $b "P6_rapid_two_commits"
    L ("doc6=[" + [Ime4]::GetTextOf($edit) + "] len=" + ([Ime4]::GetTextOf($edit)).Length)

    # ---------- P7 组合中途切焦点 ----------
    $a = $b
    foreach ($vk in 0x4E,0x49,0x48,0x41,0x4F) { [Ime4]::Tap([uint16]$vk, 20, 40) }
    Start-Sleep -Milliseconds 400
    L ("composing doclen=" + ([Ime4]::GetTextOf($edit)).Length)
    $f = New-Object System.Windows.Forms.Form
    $f.Text = "FocusProbe"; $f.Width = 420; $f.Height = 200
    $f.StartPosition = "CenterScreen"
    $f.Show(); $f.Activate()
    Start-Sleep -Milliseconds 1200
    $f.Close(); $f.Dispose()
    [Ime4]::Force($hwnd) | Out-Null
    Start-Sleep -Milliseconds 1200
    $b = Snap "p7-after"
    D $a $b "P7_focus_switch_mid_compose"
    L ("doc7=[" + [Ime4]::GetTextOf($edit) + "] len=" + ([Ime4]::GetTextOf($edit)).Length)

    # ---------- P7b 切回后继续上屏：判断旧组合是否被 IME 保留 ----------
    $a = $b
    foreach ($vk in 0x53,0x48,0x49,0x4A,0x49,0x45) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 700
    [Ime4]::Key(0x20)
    Start-Sleep -Milliseconds 1000
    $b = Snap "p7b-after"
    D $a $b "P7b_commit_after_refocus"
    L ("doc7b=[" + [Ime4]::GetTextOf($edit) + "] len=" + ([Ime4]::GetTextOf($edit)).Length)

    $final = [Ime4]::GetTextOf($edit)
    L ("FINAL doc len=" + $final.Length + " text=[" + $final + "]")
    $s = Snap "final"
    $counted = $s.commit + $s.passthru   # 口径：粘贴不计入打字量
    L ("RECONCILE typed=$counted docLen=" + $final.Length + " docMinusPaste=" + ($final.Length - $s.bulk) + " diff=" + ($counted - ($final.Length - $s.bulk)) + " bulk=" + $s.bulk)
    L ("FULLSTATS " + ((& "C:\ProgramData\TypeStat\TypeStatLoader.exe" --stats 2>$null | Out-String).Trim()))

    $p.CloseMainWindow() | Out-Null
} catch {
    L ("EXCEPTION: " + $_.Exception.Message)
    L ($_.ScriptStackTrace)
} finally {
    if ((Test-Path "C:\ProgramData\TypeStat\core.log") -and $Tag -eq "main") {
        L "--- core.log ---"
        foreach ($ln in [IO.File]::ReadAllLines("C:\ProgramData\TypeStat\core.log")) { L ("  | " + $ln) }
    }
    if (Test-Path "C:\ProgramData\TypeStat\loader.log") {
        L "--- loader.log tail ---"
        $ll = [IO.File]::ReadAllLines("C:\ProgramData\TypeStat\loader.log")
        $start = [Math]::Max(0, $ll.Count - 25)
        for ($i = $start; $i -lt $ll.Count; $i++) { L ("  | " + $ll[$i]) }
    }
    [IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
}
