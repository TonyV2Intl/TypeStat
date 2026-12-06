#Requires -Version 5.1
<#
    TypeStat 部署自检
    ------------------------------------------------------------------
    用法：
      powershell -ExecutionPolicy Bypass -File verify.ps1
      powershell -ExecutionPolicy Bypass -File verify.ps1 -InstallDir "D:\Apps\TypeStat"

    检查：进程 -> server.json -> HTTP API -> 数据目录可写 -> 文件签名
    退出码：0 全部通过；1 有硬性失败
#>
[CmdletBinding()]
param(
    [string]$InstallDir = ""
)

$ErrorActionPreference = 'Continue'
$script:Fail = 0
$script:Warn = 0

function Item-Ok([string]$Text)   { Write-Host ("  [OK]   " + $Text) -ForegroundColor Green }
function Item-Warn([string]$Text) { Write-Host ("  [WARN] " + $Text) -ForegroundColor Yellow; $script:Warn++ }
function Item-Fail([string]$Text) { Write-Host ("  [FAIL] " + $Text) -ForegroundColor Red; $script:Fail++ }

if (-not $InstallDir) {
    $InstallDir = Join-Path $env:LOCALAPPDATA 'Programs\TypeStat'
}
$InstallDir = [IO.Path]::GetFullPath($InstallDir).TrimEnd('\')

Write-Host ""
Write-Host "TypeStat 自检  $InstallDir" -ForegroundColor White
Write-Host "----------------------------------------" -ForegroundColor DarkGray

# 1. 文件
$files = @('TypeStatLoader.exe', 'TypeStatServer.exe', 'TypeStatUI.exe', 'TypeStatCore.dll', 'TypeStatUpdater.exe')
$missing = @($files | Where-Object { -not (Test-Path -LiteralPath (Join-Path $InstallDir $_)) })
if ($missing.Count -eq 0) { Item-Ok "程序文件齐全" }
else { Item-Fail ("缺少文件：" + ($missing -join ', ')) }

# 2. 进程
function Find-Proc([string]$Name) {
    foreach ($p in @(Get-Process -Name $Name -ErrorAction SilentlyContinue)) {
        $path = $null
        try { $path = $p.Path } catch { }
        if ($path -and $path.StartsWith($InstallDir, [StringComparison]::OrdinalIgnoreCase)) { return $p }
    }
    return $null
}
$loader = Find-Proc 'TypeStatLoader'
$server = Find-Proc 'TypeStatServer'
if ($loader) { Item-Ok ("加载器在运行 pid=" + $loader.Id) } else { Item-Fail "加载器未运行" }
if ($server) { Item-Ok ("聚合服务在运行 pid=" + $server.Id) } else { Item-Fail "聚合服务未运行（计数会涨，但统计接口不可用）" }

# 3. server.json
$jsonPath = Join-Path $env:ProgramData 'TypeStat\server.json'
$port = 0
$token = ''
if (-not (Test-Path -LiteralPath $jsonPath)) {
    Item-Fail "找不到 server.json（服务未启动或启动失败）"
} else {
    try {
        $info = Get-Content -LiteralPath $jsonPath -Raw -Encoding UTF8 | ConvertFrom-Json
        $port = [int]$info.port
        $token = [string]$info.token
        $alive = $false
        try { $alive = [bool](Get-Process -Id ([int]$info.pid) -ErrorAction Stop) } catch { }
        if ($port -gt 0 -and $alive) {
            Item-Ok ("server.json 有效：port=$port version=$($info.version)")
        } else {
            Item-Fail "server.json 指向的进程已退出（残留文件）"
        }
    } catch {
        Item-Fail ("server.json 解析失败：" + $_.Exception.Message)
    }
}

# 4. HTTP API（绕过系统代理）
$apiOk = $false
if ($port -gt 0) {
    try {
        $req = [System.Net.HttpWebRequest]::Create("http://127.0.0.1:$port/api/summary?range=today")
        $req.Proxy = $null
        $req.Timeout = 3000
        $req.ReadWriteTimeout = 3000
        $resp = $req.GetResponse()
        $reader = New-Object IO.StreamReader($resp.GetResponseStream())
        $body = $reader.ReadToEnd()
        $reader.Close(); $resp.Close()
        $obj = $body | ConvertFrom-Json
        if ($null -ne $obj.totals -and $null -ne $obj.totals.chars) {
            Item-Ok ("接口正常：今日 chars=" + $obj.totals.chars + " bulk=" + $obj.totals.bulk)
            $apiOk = $true
        } else {
            Item-Fail "接口返回里没有 totals.chars 字段"
        }
    } catch {
        Item-Fail ("接口请求失败：" + $_.Exception.Message)
    }
} else {
    Item-Warn "跳过接口检查（没有有效端口）"
}

# 5. 数据目录可写
$dataDir = Join-Path $env:ProgramData 'TypeStat'
$probe = Join-Path $dataDir ('.probe_' + [Guid]::NewGuid().ToString('N').Substring(0, 8))
try {
    [IO.File]::WriteAllText($probe, 'ok')
    Remove-Item -LiteralPath $probe -Force
    Item-Ok "数据目录可写 $dataDir"
} catch {
    Item-Fail ("数据目录不可写：$dataDir")
}

# 6. 签名
$signed = 0
foreach ($f in $files) {
    $p = Join-Path $InstallDir $f
    if (Test-Path -LiteralPath $p) {
        $sig = Get-AuthenticodeSignature -LiteralPath $p
        if ($sig.Status -eq 'Valid') { $signed++ }
    }
}
if ($signed -eq 0) {
    Item-Warn "文件未签名（内测可接受；发版必须签）"
} elseif ($signed -eq $files.Count) {
    Item-Ok "$($files.Count) 个文件签名有效"
} else {
    Item-Warn "只有 $signed/$($files.Count) 个文件签名有效"
}

Write-Host "----------------------------------------" -ForegroundColor DarkGray
if ($script:Fail -eq 0) {
    Write-Host ("自检通过（警告 " + $script:Warn + " 项）") -ForegroundColor Green
    exit 0
} else {
    Write-Host ("自检失败：失败 " + $script:Fail + " 项，警告 " + $script:Warn + " 项") -ForegroundColor Red
    exit 1
}
