#Requires -Version 5.1
<#
    TypeStat 卸载脚本
    ------------------------------------------------------------------
    用法：
      powershell -ExecutionPolicy Bypass -File uninstall.ps1
      powershell -ExecutionPolicy Bypass -File uninstall.ps1 -PurgeData
      powershell -ExecutionPolicy Bypass -File uninstall.ps1 -CertThumbprint ABCD...

    默认保留 %ProgramData%\TypeStat 下的统计数据；-PurgeData 才删除。
#>
[CmdletBinding()]
param(
    [string]$InstallDir = "",
    [switch]$PurgeData,
    [string]$CertThumbprint = ""
)

$ErrorActionPreference = 'Continue'

if (-not $InstallDir) {
    $InstallDir = Join-Path $env:LOCALAPPDATA 'Programs\TypeStat'
}
$InstallDir = [IO.Path]::GetFullPath($InstallDir).TrimEnd('\')

function Say([string]$t, [string]$c = 'Gray') { Write-Host $t -ForegroundColor $c }

Say ""
Say "TypeStat 卸载" 'White'
Say "----------------------------------------" 'DarkGray'

# 1. 停止
Say "[1] 停止进程"
$loader = Join-Path $InstallDir 'TypeStatLoader.exe'
if (Test-Path -LiteralPath $loader) {
    try { & $loader --stop *> $null } catch { }
    Start-Sleep -Milliseconds 800
}
$killed = 0
foreach ($name in @('TypeStatLoader', 'TypeStatServer', 'TypeStatUI', 'TypeStatUpdater')) {
    foreach ($p in @(Get-Process -Name $name -ErrorAction SilentlyContinue)) {
        $path = $null
        try { $path = $p.Path } catch { }
        if ($path -and $path.StartsWith($InstallDir, [StringComparison]::OrdinalIgnoreCase)) {
            try { $p.Kill(); $killed++ } catch { }
        }
    }
}
Start-Sleep -Milliseconds 400
Say ("    已停止 $killed 个进程")

# 2. 自启
Say "[2] 移除自启"
Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name 'TypeStat' -ErrorAction SilentlyContinue
cmd /c "schtasks /delete /tn TypeStat /f >nul 2>&1"
Say "    已清理 HKCU Run 与计划任务"

# 3. 证书
if ($CertThumbprint) {
    Say "[3] 移除证书 $CertThumbprint"
    $count = 0
    foreach ($scope in @('LocalMachine', 'CurrentUser')) {
        foreach ($storeName in @('Root', 'TrustedPublisher')) {
            try {
                $store = New-Object System.Security.Cryptography.X509Certificates.X509Store($storeName, $scope)
                $store.Open('ReadWrite')
                foreach ($c in @($store.Certificates)) {
                    if ($c.Thumbprint -eq $CertThumbprint) { $store.Remove($c); $count++ }
                }
                $store.Close()
            } catch { }
        }
    }
    Say "    已移除 $count 处证书"
} else {
    Say "[3] 证书：未指定 -CertThumbprint，跳过（测试证书留着通常无害）"
}

# 4. 删除目录
Say "[4] 删除程序目录"
if (Test-Path -LiteralPath $InstallDir) {
    try {
        Remove-Item -LiteralPath $InstallDir -Recurse -Force -ErrorAction Stop
        Say "    已删除 $InstallDir"
    } catch {
        Say "    删除失败：有文件正被占用（已注入的宿主还在运行）" 'Yellow'
        Say "    关闭 Chrome / Edge / Word / 记事本，或重启后再删除：" 'Yellow'
        Say "    Remove-Item -Recurse -Force `"$InstallDir`"" 'Yellow'
    }
} else {
    Say "    目录不存在，跳过"
}

# 5. 数据
Say "[5] 统计数据"
$dataDir = Join-Path $env:ProgramData 'TypeStat'
if ($PurgeData) {
    if (Test-Path -LiteralPath $dataDir) {
        try { Remove-Item -LiteralPath $dataDir -Recurse -Force -ErrorAction Stop; Say "    已删除 $dataDir" }
        catch { Say ("    删除失败：" + $_.Exception.Message) 'Yellow' }
    } else { Say "    目录不存在" }
} else {
    Say "    已保留 $dataDir（要清空加 -PurgeData）"
}

Say "----------------------------------------" 'DarkGray'
Say "卸载完成" 'Green'
Say ""
