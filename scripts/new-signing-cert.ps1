<#
.SYNOPSIS
    生成一把长期有效的 Zeno 固定自签名代码签名证书（.pfx + .cer），用于 GitHub Actions Secrets 持久签名 MSIX。
    配置后用户只需首次安装一次 Zeno-SelfSign.cer，后续所有版本更新均可免重装证书直接覆盖升级。
.PARAMETER OutputDir
    输出目录，默认当前目录下的 cert-local（请勿提交 .pfx 到 Git 仓库！）。
.PARAMETER Years
    证书有效期（年），默认 10 年。
.PARAMETER Password
    可选：自定义 PFX 密码；留空时自动生成强随机密码。
#>
param(
    [string]$OutputDir = (Join-Path (Get-Location) 'cert-local'),
    [int]$Years = 10,
    [string]$Password = ''
)

$ErrorActionPreference = 'Stop'

if ([string]::IsNullOrWhiteSpace($Password)) {
    $rng = [System.Security.Cryptography.RandomNumberGenerator]::Create()
    $bytes = New-Object byte[] 24
    $rng.GetBytes($bytes)
    $rng.Dispose()
    $Password = [Convert]::ToBase64String($bytes)
}

New-Item -ItemType Directory -Force $OutputDir | Out-Null
$pfxOut = Join-Path $OutputDir 'Zeno-Sign.pfx'
$cerOut = Join-Path $OutputDir 'Zeno-SelfSign.cer'
$b64Out = Join-Path $OutputDir 'MSIX_CERT_PFX_BASE64.txt'

$rsa = [System.Security.Cryptography.RSA]::Create(2048)
$cert = $null
try {
    $dn = New-Object System.Security.Cryptography.X509Certificates.X500DistinguishedName('CN=Zeno')
    $req = New-Object System.Security.Cryptography.X509Certificates.CertificateRequest(
        $dn,
        $rsa,
        [System.Security.Cryptography.HashAlgorithmName]::SHA256,
        [System.Security.Cryptography.RSASignaturePadding]::Pkcs1
    )
    $req.CertificateExtensions.Add((New-Object System.Security.Cryptography.X509Certificates.X509BasicConstraintsExtension($false, $false, 0, $true)))
    $req.CertificateExtensions.Add((New-Object System.Security.Cryptography.X509Certificates.X509KeyUsageExtension([System.Security.Cryptography.X509Certificates.X509KeyUsageFlags]::DigitalSignature, $true)))
    $oids = New-Object System.Security.Cryptography.OidCollection
    [void]$oids.Add((New-Object System.Security.Cryptography.Oid('1.3.6.1.5.5.7.3.3')))
    $req.CertificateExtensions.Add((New-Object System.Security.Cryptography.X509Certificates.X509EnhancedKeyUsageExtension($oids, $false)))

    $notBefore = [DateTimeOffset]::UtcNow.AddMinutes(-5)
    $notAfter = $notBefore.AddYears($Years)
    $cert = $req.CreateSelfSigned($notBefore, $notAfter)

    $pfxBytes = $cert.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Pfx, $Password)
    $cerBytes = $cert.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert)

    [System.IO.File]::WriteAllBytes($pfxOut, $pfxBytes)
    [System.IO.File]::WriteAllBytes($cerOut, $cerBytes)
    [System.IO.File]::WriteAllText($b64Out, [Convert]::ToBase64String($pfxBytes), [System.Text.Encoding]::ASCII)

    Write-Host "已生成固定签名证书（有效期 $Years 年，指纹：$($cert.Thumbprint)）：" -ForegroundColor Green
    Write-Host "  私钥 PFX  : $pfxOut  (请妥善保管，切勿提交到 Git！)"
    Write-Host "  公钥 CER  : $cerOut"
    Write-Host "  Base64    : $b64Out"
    Write-Host "  PFX 密码  : $Password" -ForegroundColor Yellow
    Write-Host ''
    Write-Host '请在 GitHub 仓库 Settings -> Secrets and variables -> Actions 中添加两个 Secret：' -ForegroundColor Cyan
    Write-Host '  1) MSIX_CERT_PFX_BASE64 : 复制上面 MSIX_CERT_PFX_BASE64.txt 中的全部内容'
    Write-Host '  2) MSIX_CERT_PASSWORD   : 复制上面的 PFX 密码'
}
finally {
    if ($cert) { $cert.Dispose() }
    if ($rsa) { $rsa.Dispose() }
}
