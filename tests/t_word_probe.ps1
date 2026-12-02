$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\t_word_probe.out"
$L = New-Object System.Collections.Generic.List[string]
. "C:\Windows\Temp\ime_helper.ps1"
function L($s) { $script:L.Add([string]$s) }

Add-Type @"
using System; using System.Text; using System.Runtime.InteropServices;
public class Win2 {
  public delegate bool EnumProc(IntPtr h, IntPtr lp);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr lp);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  public static string Desc(IntPtr h) {
    var t = new StringBuilder(512); GetWindowTextW(h, t, 512);
    var c = new StringBuilder(256); GetClassNameW(h, c, 256);
    return "class=" + c + " title=" + t;
  }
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

Get-Process WINWORD -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq 1 } | Stop-Process -Force
Start-Sleep -Milliseconds 800
$wp = Start-Process -FilePath "C:\Program Files\Microsoft Office\root\Office16\WINWORD.EXE" -ArgumentList @("`"C:\Windows\Temp\ts_word.docx`"") -PassThru
$hwnd = [IntPtr]::Zero
for ($i = 0; $i -lt 120; $i++) { Start-Sleep -Milliseconds 250; $hwnd = [Win2]::FindByClassTitle("OpusApp", "ts_word"); if ($hwnd -ne [IntPtr]::Zero) { break } }
L "word hwnd=$hwnd"
[Ime4]::Force($hwnd)
Start-Sleep -Milliseconds 2500
L ("fg0: " + [Win2]::Desc([Win2]::GetForegroundWindow()))
Shot "C:\Windows\Temp\wp0.png"

# 首次运行的"选择主题"对话框：点确定按钮（1024x768 下实测位置）
[Ime4]::Click(787, 553)
Start-Sleep -Milliseconds 2000
L ("fg1: " + [Win2]::Desc([Win2]::GetForegroundWindow()))
Shot "C:\Windows\Temp\wp1.png"

[Ime4]::Tap(0x0D, 40, 800)
Start-Sleep -Milliseconds 1500
L ("fg2: " + [Win2]::Desc([Win2]::GetForegroundWindow()))
Shot "C:\Windows\Temp\wp2.png"

[IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
