$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\t_ui.out"
$L = New-Object System.Collections.Generic.List[string]
$script:L = $L
. "C:\Windows\Temp\ime_helper.ps1"
function L($s) { $script:L.Add([string]$s) }

function RectOf($h) {
    $r = New-Object Ime4+RECT
    if ([Ime4]::GetWindowRect($h, [ref]$r)) {
        return "$($r.Right - $r.Left)x$($r.Bottom - $r.Top) at ($($r.Left),$($r.Top))"
    }
    return "?"
}

# 造一批可读的合成数据（直接按 40 字节事件格式追加），用于观感验证
function SeedData() {
    $dir = "C:\ProgramData\TypeStat"
    $exe = "$dir\TypeStatServer.exe"
    & $exe --reset 2>$null | Out-Null
    Start-Sleep -Milliseconds 400

    $apps = @(
        @{ n = "chrome";   w = @(320, 210, 265, 180, 240, 150, 90) },
        @{ n = "notepad";  w = @(180, 120, 210, 95,  160, 130, 60) },
        @{ n = "WINWORD";  w = @(95,  230, 60,  140, 80,  55,  30) },
        @{ n = "Code";     w = @(60,  45,  88,  30,  52,  70,  25) },
        @{ n = "explorer"; w = @(12,  8,   15,  6,   9,   5,   3) }
    )

    $fs = [IO.File]::Open("$dir\events.dat", [IO.FileMode]::Append, [IO.FileAccess]::Write, [IO.FileShare]::ReadWrite)
    $bw = New-Object IO.BinaryWriter($fs)
    $today = (Get-Date).Date
    foreach ($a in $apps) {
        for ($d = 0; $d -lt 7; $d++) {
            $chars = [int]$a.w[6 - $d]      # w[0] 是今天
            if ($chars -le 0) { continue }
            $ts = $today.AddDays(-$d).AddHours(10).AddMinutes(30).ToFileTime()
            $c1 = [int]($chars * 0.7)
            $p1 = $chars - $c1
            foreach ($rec in @(@(1, $c1), @(2, $p1))) {
                $bw.Write([uint32]0x54534531)
                $bw.Write([uint32]4242)
                $bw.Write([uint32]4242)
                $bw.Write([uint16]$rec[0])
                $bw.Write([uint16]0)
                $bw.Write([uint32]$rec[1])
                $bw.Write([uint64]$ts)
                $name = New-Object byte[] 12
                $nb = [Text.Encoding]::ASCII.GetBytes($a.n)
                [Array]::Copy($nb, $name, [Math]::Min($nb.Length, 11))
                $bw.Write($name)
            }
            # 某些天再放一条粘贴，验证"不计入主数字"
            if ($d -eq 0 -or $d -eq 2) {
                $bw.Write([uint32]0x54534531); $bw.Write([uint32]4242); $bw.Write([uint32]4242)
                $bw.Write([uint16]3); $bw.Write([uint16]0); $bw.Write([uint32]($chars % 40 + 12))
                $bw.Write([uint64]$ts)
                $name = New-Object byte[] 12
                $nb = [Text.Encoding]::ASCII.GetBytes($a.n)
                [Array]::Copy($nb, $name, [Math]::Min($nb.Length, 11))
                $bw.Write($name)
            }
        }
    }
    $bw.Flush(); $bw.Close(); $fs.Close()
    L ("seeded events.dat bytes=" + (Get-Item "$dir\events.dat").Length)
    & $exe --ingest-once 2>$null | Out-Null
    Start-Sleep -Milliseconds 400
}

try {
    if (-not (Get-Process TypeStatLoader -ErrorAction SilentlyContinue)) {
        Start-Process "C:\ProgramData\TypeStat\TypeStatLoader.exe" | Out-Null
        Start-Sleep -Milliseconds 3000
        L "loader started by test"
    } else { L "loader already running" }

    SeedData
    $q = (& "C:\ProgramData\TypeStat\TypeStatServer.exe" --query today 2>$null | Out-String).Trim()
    L ("api today: " + $q)

    Get-Process TypeStatUI -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Milliseconds 500

    # ---------- 100% ----------
    $p = Start-Process "C:\ProgramData\TypeStat\TypeStatUI.exe" -PassThru
    Start-Sleep -Milliseconds 3000
    $p.Refresh()
    L ("A ui pid=$($p.Id) exited=$($p.HasExited) hwnd=$($p.MainWindowHandle)")
    if ($p.MainWindowHandle -ne 0) {
        L ("A window " + (RectOf $p.MainWindowHandle))
        [Ime4]::Force($p.MainWindowHandle)
        Start-Sleep -Milliseconds 600
    }
    Shot "C:\Windows\Temp\ui_100.png"

    # ---------- 单实例 ----------
    $p2 = Start-Process "C:\ProgramData\TypeStat\TypeStatUI.exe" -PassThru
    Start-Sleep -Milliseconds 1800
    $cnt = (Get-Process TypeStatUI -ErrorAction SilentlyContinue | Measure-Object).Count
    L ("B single-instance procs=$cnt secondExited=$($p2.HasExited)")

    # ---------- 关闭 UI 不影响 loader/server ----------
    $p.CloseMainWindow() | Out-Null
    Start-Sleep -Milliseconds 1500
    L ("C after close: uiAlive=" + [bool](Get-Process TypeStatUI -ErrorAction SilentlyContinue) +
       " loader=" + [bool](Get-Process TypeStatLoader -ErrorAction SilentlyContinue) +
       " server=" + [bool](Get-Process TypeStatServer -ErrorAction SilentlyContinue))
    $q2 = & "C:\ProgramData\TypeStat\TypeStatServer.exe" --query today 2>$null
    L ("C api after ui close ok=" + ($q2 -match '"chars"'))

    # ---------- 150%：逻辑 660×440 → 物理 990×660，整屏放得下 ----------
    $env:TYPESTAT_UI_SCALE = "1.5"
    $env:TYPESTAT_UI_W = "660"
    $env:TYPESTAT_UI_H = "440"
    $p3 = Start-Process "C:\ProgramData\TypeStat\TypeStatUI.exe" -PassThru
    Start-Sleep -Milliseconds 3000
    $p3.Refresh()
    L ("D scale150 hwnd=$($p3.MainWindowHandle) " + $(if ($p3.MainWindowHandle -ne 0) { RectOf $p3.MainWindowHandle } else { "" }))
    if ($p3.MainWindowHandle -ne 0) { [Ime4]::Force($p3.MainWindowHandle); Start-Sleep -Milliseconds 500 }
    Shot "C:\Windows\Temp\ui_150.png"
    $env:TYPESTAT_UI_SCALE = ""; $env:TYPESTAT_UI_W = ""; $env:TYPESTAT_UI_H = ""
    Get-Process TypeStatUI -ErrorAction SilentlyContinue | Stop-Process -Force
} catch {
    L ("EXCEPTION: " + $_.Exception.Message)
} finally {
    [IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
}
