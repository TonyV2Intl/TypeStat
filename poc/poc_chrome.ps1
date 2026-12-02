$ErrorActionPreference = 'Stop'
$log = New-Object System.Collections.Generic.List[string]
function L($s) { $script:log.Add([string]$s) }
$temp = "C:\Windows\Temp"

try {
  Add-Type -AssemblyName System.Drawing, System.Windows.Forms
  Add-Type @"
using System;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

public class Cv {
  [StructLayout(LayoutKind.Sequential)]
  public struct KEYBDINPUT { public ushort wVk; public ushort wScan; public uint dwFlags; public uint time; public IntPtr dwExtraInfo; }
  [StructLayout(LayoutKind.Explicit, Size = 40)]
  public struct INPUT { [FieldOffset(0)] public uint type; [FieldOffset(8)] public KEYBDINPUT ki; }
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }

  public delegate bool EnumProc(IntPtr h, IntPtr l);

  [DllImport("user32.dll", SetLastError=true)] public static extern uint SendInput(uint n, INPUT[] p, int cb);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool f);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
  [DllImport("user32.dll")] public static extern IntPtr SetFocus(IntPtr h);
  [DllImport("user32.dll")] public static extern uint MapVirtualKey(uint code, uint type);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, uint dx, uint dy, uint d, UIntPtr e);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);

  public const uint KEYEVENTF_KEYUP = 0x0002;
  public const uint MOUSEEVENTF_LEFTDOWN = 0x0002, MOUSEEVENTF_LEFTUP = 0x0004;

  static INPUT[] K(ushort vk, bool up) {
    INPUT[] a = new INPUT[1];
    a[0].type = 1; a[0].ki.wVk = vk; a[0].ki.wScan = (ushort)MapVirtualKey(vk, 0);
    if (up) a[0].ki.dwFlags = KEYEVENTF_KEYUP;
    return a;
  }
  public static void Tap(ushort vk, int hold = 40) {
    SendInput(1, K(vk, false), Marshal.SizeOf(typeof(INPUT)));
    Thread.Sleep(hold);
    SendInput(1, K(vk, true), Marshal.SizeOf(typeof(INPUT)));
    Thread.Sleep(130);
  }
  public static void Combo(ushort mod, ushort vk) {
    SendInput(1, K(mod, false), Marshal.SizeOf(typeof(INPUT)));
    Thread.Sleep(40);
    Tap(vk, 40);
    SendInput(1, K(mod, true), Marshal.SizeOf(typeof(INPUT)));
    Thread.Sleep(250);
  }
  public static void Shift() {
    SendInput(1, K(0x10, false), Marshal.SizeOf(typeof(INPUT)));
    Thread.Sleep(70);
    SendInput(1, K(0x10, true), Marshal.SizeOf(typeof(INPUT)));
    Thread.Sleep(500);
  }
  public static void Click(int x, int y) {
    SetCursorPos(x, y); Thread.Sleep(150);
    mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, UIntPtr.Zero); Thread.Sleep(60);
    mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, UIntPtr.Zero); Thread.Sleep(450);
  }
  public static void Force(IntPtr h) {
    uint pid; uint tid = GetWindowThreadProcessId(h, out pid);
    uint me = GetCurrentThreadId();
    AttachThreadInput(me, tid, true);
    ShowWindow(h, 9); SetForegroundWindow(h); SetFocus(h);
    AttachThreadInput(me, tid, false);
    Thread.Sleep(400);
  }
  public static string Cls(IntPtr h) { var sb = new StringBuilder(256); GetClassNameW(h, sb, 256); return sb.ToString(); }
  public static string Ttl(IntPtr h) { var sb = new StringBuilder(512); GetWindowTextW(h, sb, 512); return sb.ToString(); }
  public static System.Collections.Generic.List<IntPtr> TopWindows() {
    var l = new System.Collections.Generic.List<IntPtr>();
    EnumWindows(delegate(IntPtr h, IntPtr x) {
      if (IsWindowVisible(h) && Ttl(h).Length > 0) l.Add(h);
      return true;
    }, IntPtr.Zero);
    return l;
  }
}
"@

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

  # 测试页
  $html = '<!doctype html><meta charset="utf-8"><title>TSF Test</title><body style="margin:0;background:#fff"><textarea id="t" style="width:100%;height:300px;font-size:28px;border:0;outline:0;padding:20px"></textarea><input id="p" type="password" style="width:100%;height:60px;font-size:24px;padding:20px" placeholder="password field"></body>'
  [IO.File]::WriteAllText("$temp\tsftest.html", $html, (New-Object Text.UTF8Encoding $false))
  L "html written"

  Get-Process chrome -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $sid } | ForEach-Object { $_.Kill() }
  Start-Sleep -Milliseconds 600

  $cargs = @("--new-window","--no-first-run","--no-default-browser-check","--disable-features=Translate",
            "--user-data-dir=$temp\cprof","--window-size=1000,700","--window-position=0,0",
            "file:///$($temp.Replace('\','/'))/tsftest.html")
  $p = Start-Process "C:\Program Files\Google\Chrome\Application\chrome.exe" -ArgumentList $cargs -PassThru
  L ("chrome start pid=" + $p.Id)

  $hwnd = [IntPtr]::Zero
  for ($i = 0; $i -lt 60; $i++) {
    Start-Sleep -Milliseconds 400
    $w = [Cv]::TopWindows() | Where-Object { [Cv]::Cls($_) -eq "Chrome_WidgetWin_1" -and [Cv]::Ttl($_) -match "TSF Test|Chrome" } | Select-Object -First 1
    if ($w) { $hwnd = $w; break }
  }
  L "chrome hwnd = $hwnd  title=" + [Cv]::Ttl($hwnd)
  if ($hwnd -eq [IntPtr]::Zero) { throw "找不到 Chrome 窗口" }

  [Cv]::Force($hwnd)
  Start-Sleep -Milliseconds 1200
  $r = New-Object Cv+RECT
  [Cv]::GetWindowRect($hwnd, [ref]$r) | Out-Null
  L ("rect = " + $r.Left + "," + $r.Top + " - " + $r.Right + "," + $r.Bottom)

  # 点进 textarea（页面顶部区域，但要避开标签栏，大约 y+120）
  [Cv]::Click(200, $r.Top + 150)
  Start-Sleep -Milliseconds 500
  Shot("$temp\cr0_focus.png")

  # ---------- 注入探针到 Chrome 浏览器进程 ----------
  $bpid = 0
  [void][Cv]::GetWindowThreadProcessId($hwnd, [ref]$bpid)
  L ("browser pid = " + $bpid)
  $outf = "$temp\injch.out"
  Remove-Item $outf -ErrorAction SilentlyContinue
  Remove-Item "C:\ProgramData\TypeStat\tsfprobe.log" -ErrorAction SilentlyContinue
  $ip = Start-Process -FilePath "C:\ts\poc\injector.exe" -ArgumentList @("$bpid", "C:\ts\poc\tsfprobe.dll") -NoNewWindow -Wait -PassThru -RedirectStandardOutput $outf
  L ("injector exit = " + $ip.ExitCode)
  if (Test-Path $outf) { L ("injector out : " + ([IO.File]::ReadAllText($outf).Trim())) }
  for ($i=0; $i -lt 20; $i++) { Start-Sleep -Milliseconds 300; if (Test-Path "C:\ProgramData\TypeStat\tsfprobe.log") { break } }
  L ("probe log exists = " + (Test-Path "C:\ProgramData\TypeStat\tsfprobe.log"))

  # 确保中文
  [Cv]::Shift()
  Start-Sleep -Milliseconds 300

  foreach ($vk in 0x4E,0x49,0x48,0x41,0x4F) { [Cv]::Tap([uint16]$vk) }   # nihao
  Start-Sleep -Milliseconds 1100
  Shot("$temp\cr1_composing.png")

  [Cv]::Tap(0x20)
  Start-Sleep -Milliseconds 900
  Shot("$temp\cr2_committed.png")

  # Ctrl+A / Ctrl+C 取内容
  [Cv]::Combo(0x11, 0x41)
  Start-Sleep -Milliseconds 300
  [Cv]::Combo(0x11, 0x43)
  Start-Sleep -Milliseconds 600
  try {
    $clip = [System.Windows.Forms.Clipboard]::GetText()
    L ("clipboard = [" + $clip + "]  len=" + $clip.Length)
  } catch { L ("clipboard ERR " + $_.Exception.Message) }

  L "--- 第二段 shijian ---"
  foreach ($vk in 0x53,0x48,0x49,0x4A,0x49,0x41,0x4E) { [Cv]::Tap([uint16]$vk) }
  Start-Sleep -Milliseconds 900
  [Cv]::Tap(0x20)
  Start-Sleep -Milliseconds 900
  [Cv]::Combo(0x11, 0x41)
  Start-Sleep -Milliseconds 300
  [Cv]::Combo(0x11, 0x43)
  Start-Sleep -Milliseconds 600
  try {
    $clip2 = [System.Windows.Forms.Clipboard]::GetText()
    L ("clipboard2 = [" + $clip2 + "]  len=" + $clip2.Length)
  } catch { L ("clipboard2 ERR " + $_.Exception.Message) }

  L "--- probe log ---"
  $plog = "C:\ProgramData\TypeStat\tsfprobe.log"
  if (Test-Path $plog) {
    try {
      $fs = New-Object IO.FileStream($plog, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
      $sr = New-Object IO.StreamReader($fs, [Text.Encoding]::UTF8)
      $t = $sr.ReadToEnd(); $sr.Dispose(); $fs.Dispose()
      foreach ($line in ($t -split "`r?`n")) { L ("  | " + $line) }
    } catch { L ("read log fail: " + $_.Exception.Message) }
  } else { L "!! 没有 probe 日志" }

  L "--- 截图完成 ---"
}
catch {
  L ("EXCEPTION: " + $_.Exception.Message + " @line " + $_.InvocationInfo.ScriptLineNumber)
}
finally {
  try { [IO.File]::WriteAllLines("$temp\pocch.out", $script:log, (New-Object Text.UTF8Encoding $false)) } catch {}
}
