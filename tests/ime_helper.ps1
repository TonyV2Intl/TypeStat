# ime_helper.ps1 —— 测试用公共函数（仅测试端使用，产品代码不依赖）
# 被 t_chrome.ps1 / t_word.ps1 dot-source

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
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }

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
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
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
  public static string GetClip() {
    if (!OpenClipboard(IntPtr.Zero)) return "";
    IntPtr h = GetClipboardData(13);
    string r = "";
    if (h != IntPtr.Zero) {
      IntPtr p = GlobalLock(h);
      if (p != IntPtr.Zero) { r = Marshal.PtrToStringUni(p); GlobalUnlock(h); }
    }
    CloseClipboard();
    return r;
  }
  [DllImport("user32.dll")] public static extern IntPtr GetClipboardData(uint fmt);
  public static void CtrlV() { Ctrl(0x56); }
  public static void Ctrl(ushort vk) {
    SendInput(1, K(0x11, false), Marshal.SizeOf(typeof(INPUT))); Thread.Sleep(30);
    SendInput(1, K(vk, false), Marshal.SizeOf(typeof(INPUT))); Thread.Sleep(40);
    SendInput(1, K(vk, true), Marshal.SizeOf(typeof(INPUT))); Thread.Sleep(30);
    SendInput(1, K(0x11, true), Marshal.SizeOf(typeof(INPUT))); Thread.Sleep(250);
  }
}
"@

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
    $script:L.Add("SNAP [$label] commit=$($s.commit) passthru=$($s.passthru) bulk=$($s.bulk) cancel=$($s.cancel) pwd=$($s.pwd) noop=$($s.noop) init=$($s.init)")
    return $s
}
function D($a, $b, $name) {
    $script:L.Add("DELTA [$name] commit=+$($b.commit-$a.commit) passthru=+$($b.passthru-$a.passthru) bulk=+$($b.bulk-$a.bulk) cancel=+$($b.cancel-$a.cancel) pwd=+$($b.pwd-$a.pwd) noop=+$($b.noop-$a.noop)")
}
function ResetStats {
    & "C:\ProgramData\TypeStat\TypeStatLoader.exe" --stats --reset 2>$null | Out-Null
    Start-Sleep -Milliseconds 300
}
function Shot([string]$path) {
    try {
        $b = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
        $bmp = New-Object System.Drawing.Bitmap($b.Width, $b.Height)
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.CopyFromScreen($b.X, $b.Y, 0, 0, $bmp.Size)
        $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
        $g.Dispose(); $bmp.Dispose()
    } catch { $script:L.Add("shot fail: " + $_.Exception.Message) }
}
