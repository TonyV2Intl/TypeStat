#Requires -Version 5.1
<#
    TypeStat 安装脚本（内测版）
    ------------------------------------------------------------------
    用法：
      powershell -ExecutionPolicy Bypass -File install.ps1
      powershell -ExecutionPolicy Bypass -File install.ps1 -AutoStart
      powershell -ExecutionPolicy Bypass -File install.ps1 -CertFile .\TypeStatTest.cer
      powershell -ExecutionPolicy Bypass -File install.ps1 -InstallDir "D:\Apps\TypeStat"

    参数：
      -InstallDir <路径>   安装目录，默认 %LOCALAPPDATA%\Programs\TypeStat
      -AutoStart           开机自启（当前用户，普通权限，写 HKCU Run）
      -AutoStartElevated   开机自启（最高权限，计划任务，需要管理员）
      -NoAutoStart         关闭已有的自启项
      -CertFile <cer>      把证书导入"受信任的根"和"受信任的发布者"
      -NoStart             只安装，不启动
      -Force               覆盖正在被占用的文件（通常无效，仅在文件未被加载时有用）

    说明：
      * 五个文件必须放在同一目录：Loader / Server / UI / Core.dll / Updater.exe
      * 数据目录固定 %ProgramData%\TypeStat，卸载默认保留
      * 安装/升级前会先停掉旧实例；若 DLL 被 Chrome/Word 等宿主加载，
        会提示先关闭这些应用（DLL 驻留到宿主退出，这是设计约束）
#>
[CmdletBinding()]
param(
    [string]$InstallDir = "",
    [switch]$AutoStart,
    [switch]$AutoStartElevated,
    [switch]$NoAutoStart,
    [string]$CertFile = "",
    [switch]$NoStart,
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
$script:StepNo = 0

function Write-Step([string]$Text) {
    $script:StepNo++
    Write-Host ""
    Write-Host ("[{0}] {1}" -f $script:StepNo, $Text) -ForegroundColor Cyan
}
function Write-Ok([string]$Text)   { Write-Host ("    OK   " + $Text) -ForegroundColor Green }
function Write-Warn2([string]$Text){ Write-Host ("    WARN " + $Text) -ForegroundColor Yellow }
function Write-Err2([string]$Text) { Write-Host ("    FAIL " + $Text) -ForegroundColor Red }

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    $p  = New-Object Security.Principal.WindowsPrincipal($id)
    return $p.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Test-FileLocked([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) { return $false }
    try {
        $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
        $fs.Close()
        return $false
    } catch {
        return $true
    }
}

function Get-OurProcesses([string]$Dir) {
    $result = @()
    foreach ($name in @('TypeStatLoader', 'TypeStatServer', 'TypeStatUI', 'TypeStatUpdater')) {
        foreach ($p in @(Get-Process -Name $name -ErrorAction SilentlyContinue)) {
            $path = $null
            try { $path = $p.Path } catch { }
            if ($path -and $path.StartsWith($Dir, [StringComparison]::OrdinalIgnoreCase)) {
                $result += $p
            }
        }
    }
    return $result
}

function Stop-Existing([string]$Dir) {
    $loader = Join-Path $Dir 'TypeStatLoader.exe'
    if (Test-Path -LiteralPath $loader) {
        try { & $loader --stop *> $null } catch { }
        Start-Sleep -Milliseconds 700
    }
    for ($i = 0; $i -lt 16; $i++) {
        $left = @(Get-OurProcesses $Dir)
        if ($left.Count -eq 0) { return $true }
        if ($i -eq 8) {
            foreach ($p in $left) { try { $p.Kill() } catch { } }
        }
        Start-Sleep -Milliseconds 250
    }
    return (@(Get-OurProcesses $Dir).Count -eq 0)
}

# ---------------------------------------------------------------- 主流程
Write-Host ""
Write-Host "TypeStat 安装程序" -ForegroundColor White
Write-Host "----------------------------------------" -ForegroundColor DarkGray

$isAdmin = Test-Admin

# 1. 解析安装目录
Write-Step "检查安装位置"
if (-not $InstallDir) {
    $InstallDir = Join-Path $env:LOCALAPPDATA 'Programs\TypeStat'
}
$InstallDir = [IO.Path]::GetFullPath($InstallDir).TrimEnd('\')

$pf   = $env:ProgramFiles
$pf86 = ${env:ProgramFiles(x86)}
$inProgramFiles = $InstallDir.StartsWith($pf, [StringComparison]::OrdinalIgnoreCase)
if ($pf86) {
    $inProgramFiles = $inProgramFiles -or $InstallDir.StartsWith($pf86, [StringComparison]::OrdinalIgnoreCase)
}
if ($inProgramFiles -and -not $isAdmin) {
    Write-Err2 "装到 Program Files 需要管理员权限；建议用默认目录（当前用户目录，免管理员）"
    exit 1
}
Write-Ok "安装目录 $InstallDir"
if (-not $isAdmin) { Write-Host "    当前为普通权限安装（管理员运行的程序不会被统计）" -ForegroundColor DarkGray }

# 2. 定位安装包内容
Write-Step "检查安装包"
$src = Join-Path $PSScriptRoot 'payload'
if (-not (Test-Path -LiteralPath $src)) { $src = $PSScriptRoot }   # 直接放在脚本旁边也支持
$payload = @('TypeStatLoader.exe', 'TypeStatServer.exe', 'TypeStatUI.exe', 'TypeStatCore.dll', 'TypeStatUpdater.exe')
foreach ($f in $payload) {
    if (-not (Test-Path -LiteralPath (Join-Path $src $f))) {
        Write-Err2 "安装包缺少 $f（期望在 $src）"
        exit 1
    }
}
Write-Ok "安装包完整（5 个二进制）"

# 3. 停止旧实例
Write-Step "停止正在运行的旧实例"
if (Test-Path -LiteralPath $InstallDir) {
    $stopped = Stop-Existing $InstallDir
    if (-not $stopped) {
        Write-Err2 "旧进程没有退出，请手动结束 TypeStatLoader / TypeStatServer 后重试"
        exit 1
    }
    Write-Ok "已停止"
} else {
    Write-Ok "没有旧安装"
}

# 4. 检查文件占用（DLL 驻留在宿主里，这一步最容易卡住升级）
Write-Step "检查目标文件是否被占用"
New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
$locked = @()
foreach ($f in $payload) {
    $dst = Join-Path $InstallDir $f
    if (Test-FileLocked $dst) { $locked += $f }
}
if ($locked.Count -gt 0) {
    Write-Err2 ("以下文件仍被占用：" + ($locked -join ', '))
    Write-Host "    正常 --stop 会让 DLL 从宿主卸载；出现占用通常是加载器被强杀过。" -ForegroundColor Yellow
    Write-Host "    请关闭上述应用后重新运行安装，或重启电脑后立刻安装。" -ForegroundColor Yellow
    if (-not $Force) { exit 1 }
    Write-Warn2 "已指定 -Force，继续尝试覆盖（可能失败）"
} else {
    Write-Ok "没有占用"
}

# 5. 复制文件
Write-Step "复制程序文件"
foreach ($f in $payload) {
    Copy-Item -LiteralPath (Join-Path $src $f) -Destination (Join-Path $InstallDir $f) -Force
}
$cfgDst = Join-Path $InstallDir 'config.ini'
if (-not (Test-Path -LiteralPath $cfgDst)) {
    $cfgSrc = Join-Path $src 'config.ini'
    if (Test-Path -LiteralPath $cfgSrc) {
        Copy-Item -LiteralPath $cfgSrc -Destination $cfgDst -Force
        Write-Ok "写入默认白名单 config.ini"
    }
} else {
    Write-Ok "保留已有 config.ini（白名单不覆盖）"
}
Get-ChildItem -LiteralPath $InstallDir -File | Unblock-File -ErrorAction SilentlyContinue
Write-Ok ("已复制 " + $payload.Count + " 个文件")

# 6. 证书
if ($CertFile) {
    Write-Step "导入签名证书"
    if (-not (Test-Path -LiteralPath $CertFile)) {
        Write-Err2 "找不到证书文件 $CertFile"
        exit 1
    }
    try {
        $cert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2((Resolve-Path -LiteralPath $CertFile).Path)
        $scope = if ($isAdmin) { 'LocalMachine' } else { 'CurrentUser' }
        foreach ($storeName in @('Root', 'TrustedPublisher')) {
            $store = New-Object System.Security.Cryptography.X509Certificates.X509Store($storeName, $scope)
            $store.Open('ReadWrite')
            $store.Add($cert)
            $store.Close()
        }
        Write-Ok ("已导入 {0} 的 Root + TrustedPublisher（{1}）" -f $cert.Subject, $scope)
        if (-not $isAdmin) { Write-Warn2 "只对当前用户生效；其他用户登录后仍会提示未知发布者" }
    } catch {
        Write-Err2 ("导入证书失败：" + $_.Exception.Message)
        exit 1
    }
}

# 7. 数据目录权限
Write-Step "准备数据目录"
$dataDir = Join-Path $env:ProgramData 'TypeStat'
if (-not (Test-Path -LiteralPath $dataDir)) {
    New-Item -ItemType Directory -Path $dataDir -Force | Out-Null
    Write-Ok "已创建 $dataDir"
} else {
    Write-Ok "已存在 $dataDir（数据保留）"
}
try {
    # Users 需要写 events.dat / stats.db / server.json
    cmd /c ('icacls "' + $dataDir + '" /grant *S-1-5-32-545:(OI)(CI)M /T /C >nul 2>&1')
    if ($LASTEXITCODE -eq 0) { Write-Ok "已授予 Users 修改权限（多用户可写）" }
    else { Write-Warn2 "设置目录权限返回 $LASTEXITCODE（单用户使用不受影响）" }
} catch {
    Write-Warn2 "设置目录权限失败（单用户使用不受影响）"
}

# 8. 自启
Write-Step "配置开机自启"
$loaderPath = Join-Path $InstallDir 'TypeStatLoader.exe'
$runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
if ($AutoStart -and $AutoStartElevated) {
    Write-Err2 "-AutoStart 与 -AutoStartElevated 只能选一个"
    exit 1
}
$autoFlags = @($AutoStart, $AutoStartElevated, $NoAutoStart) | Where-Object { $_ }
if ($autoFlags.Count -gt 1) {
    Write-Err2 "-AutoStart / -AutoStartElevated / -NoAutoStart 只能选一个"
    exit 1
}
if ($AutoStart) {
    Set-ItemProperty -Path $runKey -Name 'TypeStat' -Value ('"' + $loaderPath + '"') -Type String
    cmd /c "schtasks /delete /tn TypeStat /f >nul 2>&1"
    Write-Ok "已注册 HKCU Run（登录后以普通权限启动）"
} elseif ($AutoStartElevated) {
    if (-not $isAdmin) {
        Write-Err2 "-AutoStartElevated 需要管理员权限"
        exit 1
    }
    Remove-ItemProperty -Path $runKey -Name 'TypeStat' -ErrorAction SilentlyContinue
    $out = & schtasks /create /tn 'TypeStat' /tr ('"' + $loaderPath + '"') /sc onlogon /rl highest /f 2>&1
    if ($LASTEXITCODE -eq 0) {
        # 计划任务启动时工作目录是 system32，这里显式设成安装目录
        cmd /c ('schtasks /change /tn TypeStat /tr "cmd /c cd /d ""' + $InstallDir + '"" && ""' + $loaderPath + '""" >nul 2>&1')
        Write-Ok "已创建计划任务 TypeStat（最高权限）"
    } else {
        Write-Err2 ("创建计划任务失败：" + ($out | Out-String).Trim())
        exit 1
    }
} elseif ($NoAutoStart) {
    Remove-ItemProperty -Path $runKey -Name 'TypeStat' -ErrorAction SilentlyContinue
    cmd /c "schtasks /delete /tn TypeStat /f >nul 2>&1"
    Write-Ok "已关闭自启"
} else {
    # 升级时不动现有设置，避免忘了带参数把自启清掉
    $curRun = (Get-ItemProperty -Path $runKey -Name 'TypeStat' -ErrorAction SilentlyContinue).TypeStat
    $curTask = $null
    cmd /c "schtasks /query /tn TypeStat >nul 2>&1"
    if ($LASTEXITCODE -eq 0) { $curTask = $true }
    if ($curRun) {
        Write-Ok "保持现有自启（HKCU Run，指向 $curRun）"
    } elseif ($curTask) {
        Write-Ok "保持现有自启（计划任务 TypeStat）"
    } else {
        Write-Host "    未启用自启（需要时加 -AutoStart）" -ForegroundColor DarkGray
    }
}

# 9. 启动
Write-Step "启动 TypeStat"
if ($NoStart) {
    Write-Host "    已指定 -NoStart，跳过" -ForegroundColor DarkGray
} else {
    Start-Process -FilePath $loaderPath -WorkingDirectory $InstallDir -WindowStyle Hidden
    Start-Sleep -Seconds 2
    $procs = @(Get-OurProcesses $InstallDir)
    if ($procs.Count -eq 0) {
        Write-Err2 "启动失败，请查看 $InstallDir\loader.log"
        exit 1
    }
    Write-Ok ("已启动（进程 " + (($procs | ForEach-Object { $_.ProcessName }) -join ', ') + "）")
}

# 10. 自检
Write-Step "安装后自检"
$verify = Join-Path $PSScriptRoot 'verify.ps1'
if ((Test-Path -LiteralPath $verify) -and -not $NoStart) {
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $verify -InstallDir $InstallDir
    $code = $LASTEXITCODE
    if ($code -ne 0) {
        Write-Warn2 "自检未全部通过（退出码 $code），详见上面的输出"
    }
} else {
    Write-Host "    跳过" -ForegroundColor DarkGray
}

Write-Host ""
Write-Host "----------------------------------------" -ForegroundColor DarkGray
Write-Host "安装完成" -ForegroundColor Green
Write-Host "  程序目录：$InstallDir"
Write-Host "  数据目录：$dataDir"
Write-Host "  统计界面：托盘图标右键 -> 查看统计"
Write-Host "  卸载：powershell -ExecutionPolicy Bypass -File uninstall.ps1"
Write-Host ""
