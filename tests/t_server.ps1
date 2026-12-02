$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\t_server.out"
$L = New-Object System.Collections.Generic.List[string]
$script:L = $L
. "C:\Windows\Temp\ime_helper.ps1"
function L($s) { $script:L.Add([string]$s) }

$DIR = "C:\ProgramData\TypeStat"
$SRVEXE = "$DIR\TypeStatServer.exe"
$LDREXE = "$DIR\TypeStatLoader.exe"
$DB  = "$DIR\stats.db"
$EV  = "$DIR\events.dat"

function Chk($name, $cond, $detail) {
    $r = if ($cond) { "PASS" } else { "FAIL" }
    $script:L.Add("CHECK [$r] $name :: $detail")
}
function Srv([string]$r) {
    $j = & $script:SRVEXE --query $r 2>$null
    try { return (($j | Out-String).Trim() | ConvertFrom-Json) } catch { return $null }
}
function Store($o) { if ($o) { return ($o | ConvertTo-Json -Depth 6 -Compress) } else { return "<null>" } }

function Write-Events([string]$path, $records) {
    $fs = [IO.File]::Open($path, [IO.FileMode]::Create, [IO.FileAccess]::Write)
    $bw = New-Object IO.BinaryWriter($fs)
    foreach ($r in $records) {
        $app = New-Object byte[] 12
        $ab = [Text.Encoding]::ASCII.GetBytes([string]$r.app)
        [Array]::Copy($ab, $app, [Math]::Min($ab.Length, 11))
        $bw.Write([uint32]0x54534531)
        $bw.Write([uint32]4242)
        $bw.Write([uint32]1717)
        $bw.Write([uint16]$r.kind)
        $bw.Write([uint16]0)
        $bw.Write([uint32]$r.chars)
        $bw.Write([uint64]$r.ft)
        $bw.Write($app)
    }
    $bw.Close(); $fs.Close()
}

function StopAll() {
    & $script:LDREXE --stop 2>$null | Out-Null
    Get-Process TypeStatLoader,TypeStatServer -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Milliseconds 600
}

function WaitServerJson([int]$ms) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $ms) {
        if (Test-Path "$script:DIR\server.json") {
            try { return (Get-Content "$script:DIR\server.json" -Raw | ConvertFrom-Json) } catch {}
        }
        Start-Sleep -Milliseconds 100
    }
    return $null
}

function HttpGet([int]$port, [string]$path) {
    try {
        $c = New-Object Net.Sockets.TcpClient("127.0.0.1", $port)
        $c.ReceiveTimeout = 4000
        $s = $c.GetStream()
        $req = "GET $path HTTP/1.1`r`nHost: 127.0.0.1`r`nConnection: close`r`n`r`n"
        $b = [Text.Encoding]::ASCII.GetBytes($req)
        $s.Write($b, 0, $b.Length); $s.Flush()
        $sr = New-Object IO.StreamReader($s)
        $all = $sr.ReadToEnd()
        $c.Close()
        $i = $all.IndexOf("`r`n`r`n")
        if ($i -lt 0) { return $null }
        return $all.Substring($i + 4)
    } catch { return $null }
}

try {
    L "=== PHASE A: 离线增量入库 / 今日 / 历史 / 按应用 ==="
    StopAll
    Remove-Item "$DB*", $EV, "$DIR\server.json" -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 300

    $todayFt = [DateTime]::UtcNow.ToFileTimeUtc()
    $ystFt = ([DateTime]::SpecifyKind((Get-Date).Date.AddDays(-1).AddHours(12), [DateTimeKind]::Local)).ToUniversalTime().ToFileTimeUtc()

    Write-Events $EV @(
        @{ kind = 1; chars = 10; ft = $todayFt; app = "notepad.exe" },
        @{ kind = 2; chars = 5;  ft = $todayFt; app = "notepad.exe" },
        @{ kind = 3; chars = 2;  ft = $todayFt; app = "notepad.exe" },
        @{ kind = 1; chars = 7;  ft = $ystFt;   app = "chrome.exe"  }
    )
    L ("events.dat size=" + (Get-Item $EV).Length + " (expect 160)")

    $r1 = & $SRVEXE --ingest-once 2>$null | Out-String
    L ("ingest#1 " + $r1.Trim())
    $r2 = & $SRVEXE --ingest-once 2>$null | Out-String
    L ("ingest#2 " + $r2.Trim())
    Chk "增量幂等" ($r2 -match '"added":0') $r2.Trim()

    $t = Srv "today"
    L ("today  " + (Store $t))
    Chk "今日 commit=10" ($t.totals.commit -eq 10) "got $($t.totals.commit)"
    Chk "今日 passthru=5" ($t.totals.passthru -eq 5) "got $($t.totals.passthru)"
    Chk "今日 bulk=2" ($t.totals.bulk -eq 2) "got $($t.totals.bulk)"
    Chk "今日 chars=17" ($t.totals.chars -eq 17) "got $($t.totals.chars)"
    Chk "今日 apps=1" (@($t.apps).Count -eq 1) "got $(@($t.apps).Count)"
    Chk "今日 days=1" (@($t.days).Count -eq 1) "got $(@($t.days).Count)"

    $y = Srv "yesterday"
    L ("yesterday " + (Store $y))
    Chk "昨日 commit=7" ($y.totals.commit -eq 7) "got $($y.totals.commit)"

    $a = Srv "all"
    L ("all " + (Store $a))
    Chk "全量 chars=24" ($a.totals.chars -eq 24) "got $($a.totals.chars)"
    Chk "全量 apps=2" (@($a.apps).Count -eq 2) "got $(@($a.apps).Count)"
    Chk "全量 days=2" (@($a.days).Count -eq 2) "got $(@($a.days).Count)"

    $d7 = Srv "7d"
    Chk "7d 含昨日" ($d7.totals.chars -eq 24) "got $($d7.totals.chars)"

    $hdr = [Text.Encoding]::ASCII.GetString((Get-Content $DB -Encoding Byte -TotalCount 16))
    Chk "SQLite 文件头" ($hdr -like "SQLite format 3*") ("hdr=" + $hdr.Replace(([char]0).ToString(), "<NUL>"))
    Chk "stats.db 体积" ((Get-Item $DB).Length -gt 8192) ("bytes=" + (Get-Item $DB).Length)

    L ""
    L "=== PHASE B: --reset 清库 + 清文件 ==="
    & $SRVEXE --reset 2>$null | Out-String | ForEach-Object { L ("reset " + $_.Trim()) }
    $t0 = Srv "today"
    Chk "reset 后 today=0" ($t0.totals.events -eq 0 -and $t0.totals.chars -eq 0) (Store $t0)
    Chk "reset 后 events.dat=0" ((Get-Item $EV).Length -eq 0) ("bytes=" + (Get-Item $EV).Length)

    L ""
    L "=== PHASE C: 真实输入（记事本）→ 服务端 vs 原始事件 对账 ==="
    Remove-Item "$DB*", $EV, "$DIR\server.json" -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 300
    $t0 = Get-Date
    Start-Process -FilePath $LDREXE -WindowStyle Hidden | Out-Null
    $sj = WaitServerJson 9000
    Chk "server.json 生成" ($null -ne $sj) ("elapsed=" + [int]((Get-Date) - $t0).TotalMilliseconds + "ms")
    if ($sj) { L ("server.json " + (Get-Content "$DIR\server.json" -Raw)) }

    $sw = [Diagnostics.Stopwatch]::StartNew()
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File "C:\Windows\Temp\t_notepad.ps1" | Out-Null
    L ("notepad 测试耗时 " + $sw.ElapsedMilliseconds + "ms")
    Start-Sleep -Milliseconds 2500   # 等服务端入库

    $raw = GetStats
    $s = SumOf $raw
    $srv = Srv "today"
    L ("raw   commit=$($s.commit) passthru=$($s.passthru) bulk=$($s.bulk) cancel=$($s.cancel) pwd=$($s.pwd)")
    L ("srv   " + (Store $srv))
    Chk "服务端 commit == 原始" ($srv.totals.commit -eq $s.commit) "$($srv.totals.commit) vs $($s.commit)"
    Chk "服务端 passthru == 原始" ($srv.totals.passthru -eq $s.passthru) "$($srv.totals.passthru) vs $($s.passthru)"
    Chk "服务端 bulk == 原始" ($srv.totals.bulk -eq $s.bulk) "$($srv.totals.bulk) vs $($s.bulk)"
    Chk "服务端 cancel == 原始" ($srv.totals.cancel -eq $s.cancel) "$($srv.totals.cancel) vs $($s.cancel)"
    Chk "服务端 pwd_skip == 原始" ($srv.totals.pwd_skip -eq $s.pwd) "$($srv.totals.pwd_skip) vs $($s.pwd)"
    $np = @($srv.apps | Where-Object { $_.app -eq "notepad.exe" })
    Chk "按应用含 notepad.exe" ($np.Count -eq 1) ("apps=" + (@($srv.apps | ForEach-Object { $_.app }) -join ","))

    if ($sj) {
        $body = HttpGet ([int]$sj.port) "/api/summary?range=today"
        $hj = HttpGet ([int]$sj.port) "/api/health"
        L ("http /api/health " + $hj)
        $ok = $false
        try { $hj2 = $hj | ConvertFrom-Json; $ok = ($hj2.ok -eq $true) } catch {}
        Chk "HTTP health" $ok $hj
        $ok2 = $false
        try { $b2 = $body | ConvertFrom-Json; $ok2 = ($b2.totals.commit -eq $s.commit) } catch {}
        Chk "HTTP summary 与 CLI 一致" $ok2 $body
    }

    L ""
    L "=== PHASE D: 重启后持久化 ==="
    & $LDREXE --stop 2>$null | Out-Null
    Start-Sleep -Milliseconds 2500
    $g1 = -not (Get-Process TypeStatLoader -ErrorAction SilentlyContinue)
    $g2 = -not (Get-Process TypeStatServer -ErrorAction SilentlyContinue)
    L ("stop 后 loader_exited=$g1 server_exited=$g2")
    Chk "loader 退出" $g1 ""
    Chk "server 随父退出" $g2 ""
    Chk "server.json 已删除" (-not (Test-Path "$DIR\server.json")) ""

    Start-Process -FilePath $LDREXE -WindowStyle Hidden | Out-Null
    $sj2 = WaitServerJson 9000
    Start-Sleep -Milliseconds 2500
    $srv2 = Srv "today"
    L ("重启后 " + (Store $srv2))
    Chk "重启后 commit 不变" ($srv2.totals.commit -eq $s.commit) "$($srv2.totals.commit) vs $($s.commit)"
    Chk "重启后 bulk 不变" ($srv2.totals.bulk -eq $s.bulk) "$($srv2.totals.bulk) vs $($s.bulk)"
    Chk "重启后 server.json 更新" ($sj2 -and $sj2.pid -ne $sj.pid) ("old=$($sj.pid) new=$($sj2.pid)")

    L ""
    L "=== PHASE E: 最终停止 / 残留检查 ==="
    $t0 = Get-Date
    & $LDREXE --stop 2>$null | Out-Null
    $sw2 = [Diagnostics.Stopwatch]::StartNew()
    while ($sw2.ElapsedMilliseconds -lt 6000) {
        if (-not (Get-Process TypeStatLoader -ErrorAction SilentlyContinue) -and
            -not (Get-Process TypeStatServer -ErrorAction SilentlyContinue)) { break }
        Start-Sleep -Milliseconds 50
    }
    L ("stop 耗时 " + $sw2.ElapsedMilliseconds + "ms")
    Chk "停止 < 3s" ($sw2.ElapsedMilliseconds -lt 3000) ($sw2.ElapsedMilliseconds.ToString() + "ms")
    Start-Sleep -Milliseconds 400
    $e1 = $true; try { $h = [Threading.EventWaitHandle]::OpenExisting("Local\TypeStat.Stop"); $h.Dispose(); $e1 = $false } catch {}
    $e2 = $true; try { $h = [Threading.EventWaitHandle]::OpenExisting("Local\TypeStat.ServerStop"); $h.Dispose(); $e2 = $false } catch {}
    Chk "Stop 事件已销毁" $e1 ""
    Chk "ServerStop 事件已销毁" $e2 ""
    Chk "无 server.json 残留" (-not (Test-Path "$DIR\server.json")) ""
} catch {
    L ("EXCEPTION: " + $_.Exception.Message + " @ " + $_.InvocationInfo.ScriptLineNumber)
} finally {
    try { & $script:LDREXE --stop 2>$null | Out-Null } catch {}
    [IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
}
