$ErrorActionPreference = 'Stop'
$log = New-Object System.Collections.Generic.List[string]
function L($s) { $script:log.Add([string]$s) }
$temp = "C:\Windows\Temp"
$POC  = "C:\ts\poc"
$PROBE_LOG = "C:\ProgramData\TypeStat\tsfprobe.log"

try {
  Add-Type -AssemblyName System.Drawing, System.Windows.Forms
  Add-Type @"
using System;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

public class Ime3 {
  [StructLayout(LayoutKind.Sequential)]
  public struct KEYBDINPUT { public ushort wVk; public ushort wScan; public uint dwFlags; public uint time; public IntPtr dwExtraInfo; }
  [StructLayout(LayoutKind.Explicit, Size = 40)]
  public struct INPUT { [FieldOffset(0)] public uint type; [FieldOffset(8)] public KEYBDINPUT ki; }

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
  [DllImport("user32.dll")] public static extern IntPtr GetKeyboardLayout(uint tid);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, uint dx, uint dy, uint d, UIntPtr e);

  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }

  public const uint KEYEVENTF_KEYUP = 0x0002;
  public const uint MOUSEEVENTF_LEFTDOWN = 0x0002, MOUSEEVENTF_LEFTUP = 0x0004;

  static INPUT[] K(ushort vk, bool up) {
    INPUT[] a = new INPUT[1];
    a[0].type = 1; a[0].ki.wVk = vk;
    a[0].ki.wScan = (ushort)MapVirtualKey(vk, 0);
    if (up) a[0].ki.dwFlags = KEYEVENTF_KEYUP;
    return a;
  }
  public static void Tap(ushort vk, int holdMs = 40) {
    SendInput(1, K(vk, false), Marshal.SizeOf(typeof(INPUT)));
    Thread.Sleep(holdMs);
    SendInput(1, K(vk, true), Marshal.SizeOf(typeof(INPUT)));
    Thread.Sleep(120);
  }
  public static void TapShift() {
    SendInput(1, K(0x10, false), Marshal.SizeOf(typeof(INPUT)));
    Thread.Sleep(70);
    SendInput(1, K(0x10, true), Marshal.SizeOf(typeof(INPUT)));
    Thread.Sleep(600);
  }
  public static void Click(int x, int y) {
    SetCursorPos(x, y);
    Thread.Sleep(120);
    mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, UIntPtr.Zero);
    Thread.Sleep(60);
    mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, UIntPtr.Zero);
    Thread.Sleep(400);
  }
  public static string GetTextOf(IntPtr h) {
    int n = (int)SendMessageW(h, 0x000E, IntPtr.Zero, IntPtr.Zero);
    if (n <= 0) return "";
    if (n > 8192) n = 8192;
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
  public static string Layout(IntPtr hwnd) {
    uint pid; uint tid = GetWindowThreadProcessId(hwnd, out pid);
    return "HKL=0x" + GetKeyboardLayout(tid).ToInt64().ToString("X8");
  }
}
"@

  function ReadLog([string]$path) {
    if (-not (Test-Path $path)) { return "" }
    try {
      $fs = New-Object IO.FileStream($path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
      $sr = New-Object IO.StreamReader($fs, [Text.Encoding]::UTF8)
      $t = $sr.ReadToEnd(); $sr.Dispose(); $fs.Dispose(); return $t
    } catch { return "<read fail: " + $_.Exception.Message + ">" }
  }

  function Shot([string]$path) {
    try {
      $b = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
      $bmp = New-Object System.Drawing.Bitmap($b.Width, $b.Height)
      $g = [System.Drawing.Graphics]::FromImage($bmp)
      $g.CopyFromScreen($b.X, $b.Y, 0, 0, $bmp.Size)
      $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
      $g.Dispose(); $bmp.Dispose()
    } catch { L ("shot fail: " + $_.Exception.Message) }
  }

  $sid = (Get-Process -Id $PID).SessionId
  L "SessionId = $sid"
  Get-Process notepad -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $sid } | ForEach-Object { $_.Kill() }
  Start-Sleep -Milliseconds 600
  Remove-Item $PROBE_LOG -ErrorAction SilentlyContinue

  $p = Start-Process notepad.exe -PassThru
  $hwnd = [IntPtr]::Zero
  for ($i = 0; $i -lt 40; $i++) { Start-Sleep -Milliseconds 250; $p.Refresh(); if ($p.MainWindowHandle -ne 0) { $hwnd = $p.MainWindowHandle; break } }
  L "notepad pid = $($p.Id)  hwnd = $hwnd"
  if ($hwnd -eq [IntPtr]::Zero) { throw "notepad 窗口未出现" }
  [Ime3]::Force($hwnd)
  Start-Sleep -Milliseconds 800

  $edit = [Ime3]::FindWindowExW($hwnd, [IntPtr]::Zero, "RichEditD2DPT", $null)
  L "edit = $edit"
  $r = New-Object Ime3+RECT
  [Ime3]::GetWindowRect($edit, [ref]$r) | Out-Null
  [Ime3]::Click([int](($r.Left + $r.Right) / 2), [int]($r.Top + 60))
  L ("after click, fg match = " + ([Ime3]::GetForegroundWindow() -eq $hwnd))
  L ("layout : " + [Ime3]::Layout($hwnd))

  # ---------- 注入 ----------
  L "--- inject ---"
  $outf = "$temp\inj.out"
  Remove-Item $outf -ErrorAction SilentlyContinue
  $ip = Start-Process -FilePath "$POC\injector.exe" -ArgumentList @("$($p.Id)", "$POC\tsfprobe.dll") -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outf
  L ("injector exit = " + $ip.ExitCode)
  if (Test-Path $outf) { L ("injector out : " + ([IO.File]::ReadAllText($outf).Trim())) }

  # 等 DLL 完成初始化（它内部 Sleep 200ms + 挂钩 + 投递 WM_NULL）
  for ($i = 0; $i -lt 20; $i++) {
    Start-Sleep -Milliseconds 300
    if (Test-Path $PROBE_LOG) { break }
  }
  L ("probe log exists = " + (Test-Path $PROBE_LOG))
  if (Test-Path $PROBE_LOG) {
    L "--- probe log after attach ---"
    foreach ($line in ((ReadLog $PROBE_LOG) -split "`r?`n")) { L ("  | " + $line) }
  }

  # ---------- 打字 ----------
  L "--- TapShift (切中文) ---"
  [Ime3]::TapShift()
  Shot("$temp\p1_aftershift.png")

  L "--- type nihao ---"
  foreach ($vk in 0x4E,0x49,0x48,0x41,0x4F) { [Ime3]::Tap([uint16]$vk) }
  Start-Sleep -Milliseconds 1200
  L ("composing : [" + [Ime3]::GetTextOf($edit) + "]")
  Shot("$temp\p2_composing.png")

  L "--- space (上屏第 1 段) ---"
  [Ime3]::Tap(0x20)
  Start-Sleep -Milliseconds 1200
  $t = [Ime3]::GetTextOf($edit)
  L ("committed : [" + $t + "]  len=" + $t.Length)
  Shot("$temp\p3_committed.png")

  L "--- type shijian + space (上屏第 2 段) ---"
  foreach ($vk in 0x53,0x48,0x49,0x4A,0x49,0x41,0x4E) { [Ime3]::Tap([uint16]$vk) }
  Start-Sleep -Milliseconds 900
  [Ime3]::Tap(0x20)
  Start-Sleep -Milliseconds 1200
  $t2 = [Ime3]::GetTextOf($edit)
  L ("final     : [" + $t2 + "]  len=" + $t2.Length)

  # ---------- 英文直通字符（切回英文模式后键入 abc123） ----------
  L "--- TapShift (切回英文) ---"
  [Ime3]::TapShift()
  Start-Sleep -Milliseconds 500
  foreach ($vk in 0x41,0x42,0x43,0x31,0x32,0x33) { [Ime3]::Tap([uint16]$vk) }
  Start-Sleep -Milliseconds 900
  $t3 = [Ime3]::GetTextOf($edit)
  L ("after english: [" + $t3 + "]  len=" + $t3.Length)
  Shot("$temp\p4_english.png")

  # ---------- 再读一次日志 ----------
  Start-Sleep -Milliseconds 800
  if (Test-Path $PROBE_LOG) {
    L "--- probe log final ---"
    foreach ($line in ((ReadLog $PROBE_LOG) -split "`r?`n")) { L ("  | " + $line) }
  } else {
    L "!! 没有生成 probe 日志（DLL 未加载或初始化失败）"
  }

  $p.CloseMainWindow() | Out-Null
  Start-Sleep -Milliseconds 600
  if (-not $p.HasExited) { $p.Kill() }
}
catch {
  L ("EXCEPTION: " + $_.Exception.Message + " @line " + $_.InvocationInfo.ScriptLineNumber)
}
finally {
  try { [IO.File]::WriteAllLines("$temp\poc.out", $script:log, (New-Object Text.UTF8Encoding $false)) } catch {}
}
