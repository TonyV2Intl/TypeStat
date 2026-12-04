# 给 TypeStat 的四个二进制签名（测试证书）。
#
# 为什么要"每次重建证书"：
#   New-SelfSignedCertificate 生成的是 CNG 密钥。PowerShell 5.1 的 Set-AuthenticodeSignature
#   在**另一个进程**里打开该密钥时会报 "No provider was specified for the store or object"，
#   导出 PFX 也会同样失败。表现就是：签名能成功，但只限于生成证书的那个进程。
#   因此这里把"建证书 → 导入信任 → 签名"放在同一次执行里完成。
#   正式证书走 PFX 正常安装流程，没有这个问题。
#
# 用法：powershell -NoProfile -ExecutionPolicy Bypass -File sign.ps1
#
# 用途限制：本脚本只用于**开发期验证签名机制**（能签、签了能加载、能计数）。
#   签出来的产物仅供本机验证，绝不能用作发布包——发布包必须保持未签名，
#   避免给用户"已签名"的错觉。deploy/package.sh 会检查 PE 证书表，
#   带签名直接拒绝打包。
$ErrorActionPreference = "Stop"

$dir = "C:\ProgramData\TypeStat"
$subject = "CN=TypeStat Test Signing, O=TypeStat, C=CN"
$files = @("TypeStatCore.dll", "TypeStatLoader.exe", "TypeStatServer.exe", "TypeStatUI.exe")
$pfx = "C:\Windows\Temp\ts_sign.pfx"
# PFX 只在本次执行内短暂存在：密码随机生成，不写进脚本、不落盘、不进仓库
$pwdPlain = [Guid]::NewGuid().ToString("N").Substring(0, 20)
$pwd = ConvertTo-SecureString -String $pwdPlain -Force -AsPlainText

# 1) 清掉旧的测试证书，避免信任库里堆一串同名证书
foreach ($store in @("CurrentUser\My", "LocalMachine\Root", "LocalMachine\TrustedPublisher")) {
    Get-ChildItem "Cert:\$store" -ErrorAction SilentlyContinue |
        Where-Object { $_.Subject -like "*CN=TypeStat Test Signing*" } |
        Remove-Item -Force -ErrorAction SilentlyContinue
}

# 2) 新建证书
$cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject `
            -CertStoreLocation Cert:\CurrentUser\My -KeyUsage DigitalSignature `
            -KeyExportPolicy Exportable -NotAfter (Get-Date).AddYears(2) -HashAlgorithm SHA256
Write-Output ("cert {0} notAfter={1:yyyy-MM-dd}" -f $cert.Thumbprint, $cert.NotAfter)

# 3) 导入本机信任根 + 受信任发布者（UAC / 资源管理器据此显示发布者名称）
Export-PfxCertificate -Cert $cert -FilePath $pfx -Password $pwd | Out-Null
foreach ($store in @("Root", "TrustedPublisher")) {
    Import-PfxCertificate -FilePath $pfx -CertStoreLocation "Cert:\LocalMachine\$store" -Password $pwd | Out-Null
}
Remove-Item $pfx -Force -ErrorAction SilentlyContinue

# 4) 签名（同一个进程，CNG 密钥可用）
$bad = 0
foreach ($f in $files) {
    $p = Join-Path $dir $f
    if (-not (Test-Path $p)) { Write-Output "skip $f (missing)"; continue }
    $r = Set-AuthenticodeSignature -FilePath $p -Certificate $cert -HashAlgorithm SHA256
    Write-Output ("sign {0} -> {1}" -f $f, $r.Status)
    if ($r.Status -ne "Valid") { $bad++ }
}

# 5) 校验
foreach ($f in $files) {
    $p = Join-Path $dir $f
    if (-not (Test-Path $p)) { continue }
    $s = Get-AuthenticodeSignature $p
    $chain = $false
    try {
        $ch = New-Object System.Security.Cryptography.X509Certificates.X509Chain
        $chain = $ch.Build($s.SignerCertificate)
    } catch { }
    Write-Output ("verify {0} status={1} chain={2} signer={3}" -f $f, $s.Status, $chain, $s.SignerCertificate.Subject)
    if ($s.Status -ne "Valid") { $bad++ }
}
if ($bad -gt 0) { Write-Output "SIGN FAILED"; exit 1 }
Write-Output "ALL SIGNED"
Write-Output ""
Write-Output "注意：以上二进制已用测试证书签名，只用于验证签名机制。"
Write-Output "     不要把它们打进发布包；让发布包恢复未签名，重跑 src/build.sh 即可。"
