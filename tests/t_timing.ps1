$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\t_timing.out"
$L = New-Object System.Collections.Generic.List[string]
$script:L = $L
. "C:\Windows\Temp\ime_helper.ps1"
function L($s) { $script:L.Add([string]$s) }

$delays = @(0, 100, 250, 500)
foreach ($d in $delays) {
    Get-Process notepad -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq 1 } | Stop-Process -Force
    Start-Sleep -Milliseconds 600
    Remove-Item "C:\ProgramData\TypeStat\core.log" -ErrorAction SilentlyContinue
    ResetStats
    $env:TYPESTAT_DEBUG = "1"

    $t0 = Get-Date
    $p = Start-Process notepad.exe -PassThru
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $hwnd = [IntPtr]::Zero
    for ($i = 0; $i -lt 500; $i++) {
        Start-Sleep -Milliseconds 20
        $p.Refresh()
        if ($p.MainWindowHandle -ne 0) { $hwnd = $p.MainWindowHandle; break }
    }
    $winMs = $sw.ElapsedMilliseconds
    if ($hwnd -eq [IntPtr]::Zero) { L "delay=$d 窗口未出现"; continue }
    if ($d -gt 0) { Start-Sleep -Milliseconds $d }
    $typeAt = $sw.ElapsedMilliseconds

    # 空格：中文/英文模式下都直接落字，不依赖输入法状态
    [Ime4]::Tap(0x20, 30, 90); [Ime4]::Tap(0x20, 30, 90); [Ime4]::Tap(0x20, 30, 90)
    Start-Sleep -Milliseconds 1200

    $edit = [Ime4]::FindWindowExW($hwnd, [IntPtr]::Zero, "RichEditD2DPT", $null)
    $doc = if ($edit -ne [IntPtr]::Zero) { [Ime4]::GetTextOf($edit) } else { "" }
    $s = SumOf (GetStats)

    # 从 core.log 取 TSF 就绪时刻
    $initMs = -1; $attachMs = -1
    if (Test-Path "C:\ProgramData\TypeStat\core.log") {
        foreach ($ln in [IO.File]::ReadAllLines("C:\ProgramData\TypeStat\core.log")) {
            if ($initMs -lt 0 -and $ln -match "^(\d\d):(\d\d):(\d\d)\.(\d\d\d) .*init on tid=") {
                $ts = $t0.Date.AddHours([int]$Matches[1]).AddMinutes([int]$Matches[2]).AddSeconds([int]$Matches[3]).AddMilliseconds([int]$Matches[4])
                $initMs = [int](($ts - $t0).TotalMilliseconds)
            }
            if ($attachMs -lt 0 -and $ln -match "^(\d\d):(\d\d):(\d\d)\.(\d\d\d) .*attach ctx=") {
                $ts = $t0.Date.AddHours([int]$Matches[1]).AddMinutes([int]$Matches[2]).AddSeconds([int]$Matches[3]).AddMilliseconds([int]$Matches[4])
                $attachMs = [int](($ts - $t0).TotalMilliseconds)
            }
        }
    }
    L ("RESULT delay=$d winMs=$winMs initMs=$initMs attachMs=$attachMs typeAtMs=$typeAt $([char]0x7c) passthru=$($s.passthru) noop=$($s.noop) docLen=" + $doc.Length)
    Get-Process notepad -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq 1 } | Stop-Process -Force
}
[IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
