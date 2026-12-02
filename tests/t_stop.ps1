$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\t_stop.out"
$L = New-Object System.Collections.Generic.List[string]
$script:L = $L
. "C:\Windows\Temp\ime_helper.ps1"
function L($s) { $script:L.Add([string]$s) }

try {
    Get-Process notepad -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq 1 } | Stop-Process -Force
    Start-Sleep -Milliseconds 500
    $p = Start-Process notepad.exe -PassThru
    $hwnd = [IntPtr]::Zero
    for ($i = 0; $i -lt 60; $i++) { Start-Sleep -Milliseconds 100; $p.Refresh(); if ($p.MainWindowHandle -ne 0) { $hwnd = $p.MainWindowHandle; break } }
    [Ime4]::Force($hwnd)
    $edit = [Ime4]::FindWindowExW($hwnd, [IntPtr]::Zero, "RichEditD2DPT", $null)
    $r = New-Object Ime4+RECT
    [Ime4]::GetWindowRect($edit, [ref]$r) | Out-Null
    [Ime4]::Click([int](($r.Left + $r.Right) / 2), [int]($r.Top + 40))
    Start-Sleep -Milliseconds 800

    # 先确认统计在工作（用英文直通，避免输入法模式不确定）
    foreach ($vk in 0x41,0x42,0x43) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 800
    $before = Snap "before-stop"
    L ("doc before=[" + [Ime4]::GetTextOf($edit) + "]")

    $sw = [Diagnostics.Stopwatch]::StartNew()
    $r1 = (& "C:\ProgramData\TypeStat\TypeStatLoader.exe" --stop 2>$null | Out-String).Trim()
    L "stop cmd: $r1"

    $gone = -1
    for ($i = 0; $i -lt 40; $i++) {
        Start-Sleep -Milliseconds 200
        if (-not (Get-Process TypeStatLoader -ErrorAction SilentlyContinue)) { $gone = $sw.ElapsedMilliseconds; break }
    }
    L "loader exited after ${gone}ms (自 --stop 起)"

    # 停止后再输入
    Start-Sleep -Milliseconds 500
    foreach ($vk in 0x44,0x45,0x46,0x47,0x48) { [Ime4]::Key([uint16]$vk) }
    Start-Sleep -Milliseconds 1200
    $after = Snap "after-stop"
    D $before $after "AFTER_STOP_5KEYS"
    L ("doc after=[" + [Ime4]::GetTextOf($edit) + "]")
    L ("VERDICT: " + $(if (($after.commit -eq $before.commit) -and ($after.passthru -eq $before.passthru) -and
                            ($after.bulk -eq $before.bulk) -and ($after.noop -eq $before.noop) -and
                            ($after.cancel -eq $before.cancel)) { "PASS 停止后不再计数" } else { "FAIL 仍有事件" }))

    $p.CloseMainWindow() | Out-Null
} catch {
    L ("EXCEPTION: " + $_.Exception.Message)
} finally {
    if (Test-Path "C:\ProgramData\TypeStat\loader.log") {
        L "--- loader.log tail ---"
        $ll = [IO.File]::ReadAllLines("C:\ProgramData\TypeStat\loader.log")
        for ($i = [Math]::Max(0, $ll.Count - 8); $i -lt $ll.Count; $i++) { L ("  | " + $ll[$i]) }
    }
    [IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
}
