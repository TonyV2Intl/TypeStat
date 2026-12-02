$ErrorActionPreference = "Continue"
$out = "C:\Windows\Temp\t_signed.out"
$L = New-Object System.Collections.Generic.List[string]
$script:L = $L
. "C:\Windows\Temp\ime_helper.ps1"
function L($s) { $script:L.Add([string]$s) }

$dir = "C:\ProgramData\TypeStat"
$files = @("TypeStatCore.dll", "TypeStatLoader.exe", "TypeStatServer.exe", "TypeStatUI.exe")
$subject = "CN=TypeStat Test Signing, O=TypeStat, C=CN"

try {
    # 0) 先停干净，否则 DLL 被占用无法签名
    Get-Process TypeStatLoader, TypeStatServer, TypeStatUI, notepad, chrome, WINWORD -ErrorAction SilentlyContinue |
        Stop-Process -Force
    Start-Sleep -Milliseconds 1200

    # 1) 测试证书（当前用户 My）
    $cert = Get-ChildItem Cert:\CurrentUser\My |
            Where-Object { $_.Subject -like "*CN=TypeStat Test Signing*" } |
            Sort-Object NotAfter -Descending | Select-Object -First 1
    if (-not $cert) {
        $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject `
                    -CertStoreLocation Cert:\CurrentUser\My -KeyUsage DigitalSignature `
                    -KeyExportPolicy Exportable -NotAfter (Get-Date).AddYears(2) -HashAlgorithm SHA256
        L "cert created"
    } else { L "cert reused" }
    L ("cert subject=" + $cert.Subject + " thumb=" + $cert.Thumbprint + " notAfter=" + $cert.NotAfter.ToString("yyyy-MM-dd"))

    # 2) 导入本机信任根 + 受信任发布者（UAC/资源管理器据此显示发布者名称）
    $pwdPlain = [Guid]::NewGuid().ToString("N").Substring(0, 20)   # 随机口令，不落仓库
    $pwd = ConvertTo-SecureString -String $pwdPlain -Force -AsPlainText
    $pfx = "C:\Windows\Temp\ts_test.pfx"
    Export-PfxCertificate -Cert $cert -FilePath $pfx -Password $pwd | Out-Null
    foreach ($store in @("Root", "TrustedPublisher")) {
        $n = @(Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object { $_.Thumbprint -eq $cert.Thumbprint }).Count
        if ($n -eq 0) {
            Import-PfxCertificate -FilePath $pfx -CertStoreLocation "Cert:\LocalMachine\$store" -Password $pwd | Out-Null
            L "imported to LocalMachine\$store"
        } else { L "already in LocalMachine\$store" }
    }
    Remove-Item $pfx -Force -ErrorAction SilentlyContinue

    # 3) 签名
    foreach ($f in $files) {
        $p = Join-Path $dir $f
        $r = Set-AuthenticodeSignature -FilePath $p -Certificate $cert -HashAlgorithm SHA256
        L ("sign $f -> " + $r.Status + " " + $r.StatusMessage)
    }

    # 4) 校验
    foreach ($f in $files) {
        $p = Join-Path $dir $f
        $s = Get-AuthenticodeSignature $p
        $chainOk = $false
        try {
            $ch = New-Object System.Security.Cryptography.X509Certificates.X509Chain
            $chainOk = $ch.Build($s.SignerCertificate)
        } catch { }
        L ("verify $f status=" + $s.Status + " chainTrusted=" + $chainOk + " signer=" + $s.SignerCertificate.Subject)
        L ("       size=" + (Get-Item $p).Length)
    }

    # 5) 签名后能否正常启动/加载
    Start-Process "$dir\TypeStatLoader.exe" | Out-Null
    Start-Sleep -Milliseconds 3000
    L ("loader running=" + [bool](Get-Process TypeStatLoader -ErrorAction SilentlyContinue) +
       " server running=" + [bool](Get-Process TypeStatServer -ErrorAction SilentlyContinue))

    & "$dir\TypeStatLoader.exe" --stats --reset 2>$null | Out-Null
    Start-Sleep -Milliseconds 600

    # 记事本
    $np = Start-Process notepad.exe -PassThru
    Start-Sleep -Milliseconds 2200
    $np.Refresh()
    $ne = [Ime4]::FindWindowExW($np.MainWindowHandle, [IntPtr]::Zero, "RichEditD2DPT", $null)
    if ($ne -ne [IntPtr]::Zero) { [Ime4]::Force($np.MainWindowHandle); [Ime4]::SetFocus($ne) | Out-Null }
    Start-Sleep -Milliseconds 400
    foreach ($k in 0x41, 0x42, 0x43, 0x44, 0x45) { [Ime4]::Key([uint16]$k) }
    Start-Sleep -Milliseconds 1200

    # Word
    $wd = Start-Process "C:\Program Files\Microsoft Office\root\Office16\WINWORD.EXE" -PassThru
    Start-Sleep -Milliseconds 9000
    $wh = [IntPtr]::Zero
    foreach ($p in (Get-Process WINWORD -ErrorAction SilentlyContinue)) { $p.Refresh(); if ($p.MainWindowHandle -ne 0) { $wh = $p.MainWindowHandle } }
    if ($wh -ne [IntPtr]::Zero) {
        [Ime4]::Force($wh)
        [Ime4]::ShowWindow($wh, 3) | Out-Null
        Start-Sleep -Milliseconds 1200
        $cr = New-Object Ime4+RECT
        [Ime4]::GetClientRect($wh, [ref]$cr) | Out-Null
        $pt = New-Object Ime4+POINT
        $pt.X = 0; $pt.Y = 0
        [Ime4]::ClientToScreen($wh, [ref]$pt) | Out-Null
        [Ime4]::Click($pt.X + [int](($cr.Right - $cr.Left) / 2), $pt.Y + [int](($cr.Bottom - $cr.Top) * 0.55))
        Start-Sleep -Milliseconds 800
        foreach ($k in 0x41, 0x42, 0x43, 0x44, 0x45) { [Ime4]::Key([uint16]$k) }
        Start-Sleep -Milliseconds 1200
    } else { L "WORD window not found" }

    # Chrome（地址栏输入，不回车）
    $chrome = "C:\Program Files\Google\Chrome\Application\chrome.exe"
    if (Test-Path $chrome) {
        $cp = Start-Process $chrome -ArgumentList @("--no-first-run", "--no-default-browser-check", "about:blank") -PassThru
        Start-Sleep -Milliseconds 5000
        $ch2 = [IntPtr]::Zero
        foreach ($p in (Get-Process chrome -ErrorAction SilentlyContinue)) { $p.Refresh(); if ($p.MainWindowHandle -ne 0) { $ch2 = $p.MainWindowHandle } }
        if ($ch2 -ne [IntPtr]::Zero) {
            [Ime4]::Force($ch2)
            Start-Sleep -Milliseconds 600
            [Ime4]::Ctrl(0x4C)          # Ctrl+L 聚焦地址栏
            Start-Sleep -Milliseconds 500
            foreach ($k in 0x51, 0x57, 0x45, 0x52, 0x54) { [Ime4]::Key([uint16]$k) }
            Start-Sleep -Milliseconds 1500
        } else { L "CHROME window not found" }
    } else { L "chrome not installed" }

    # 6) 结果：模块是否加载 + 计数
    foreach ($n in @("notepad", "chrome", "WINWORD")) {
        $n2 = $n
        $procs = Get-Process $n2 -ErrorAction SilentlyContinue
        $mods = 0
        foreach ($p in $procs) {
            try { if ($p.Modules | Where-Object { $_.ModuleName -eq "TypeStatCore.dll" }) { $mods++ } } catch { }
        }
        L ("module $n loaded_in=$mods procs=" + @($procs).Count)
    }
    $st = (& "$dir\TypeStatLoader.exe" --stats 2>$null | Out-String).Trim()
    L ("stats " + $st)
} catch {
    L ("EXCEPTION: " + $_.Exception.Message)
} finally {
    [IO.File]::WriteAllLines($out, $L, [Text.Encoding]::UTF8)
}
