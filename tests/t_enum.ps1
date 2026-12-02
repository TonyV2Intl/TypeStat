$out = "C:\Windows\Temp\t_enum.out"
$L = New-Object System.Collections.Generic.List[string]
Add-Type @"
using System; using System.Text; using System.Runtime.InteropServices;
public class E {
  public delegate bool Proc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(Proc p, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  public static void Dump(System.Collections.Generic.List<string> L) {
    EnumWindows((h, l) => {
      var c = new StringBuilder(256); GetClassNameW(h, c, 256);
      var t = new StringBuilder(256); GetWindowTextW(h, t, 256);
      uint pid; GetWindowThreadProcessId(h, out pid);
      string name = "";
      try { name = System.Diagnostics.Process.GetProcessById((int)pid).ProcessName; } catch {}
      if (name.ToLower().Contains("typestat"))
        L.Add("hwnd=" + h + " class=" + c + " title=" + t + " pid=" + pid + " proc=" + name + " vis=" + IsWindowVisible(h));
      return true;
    }, IntPtr.Zero);
  }
}
"@
[E]::Dump($L)
$L.Add("---")
$L.Add("loader proc: " + ((Get-Process TypeStatLoader -ErrorAction SilentlyContinue | ForEach-Object { $_.Id }) -join ","))
[IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
