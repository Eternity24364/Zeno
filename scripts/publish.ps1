<#
.SYNOPSIS
    Build and package Zeno (portable x64 zip + optional MSIX) for release.
#>
param(
    [string]$Configuration = 'Release',
    [string]$Platform = 'x64',
    [string]$OutputDir = (Join-Path $PSScriptRoot '..\dist'),
    [switch]$SkipBuild,
    [switch]$IncludeMsix,
    [switch]$SelfSign,
    [string]$SignCertPfx = '',
    [string]$SignCertPassword = ''
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$version = '1.0.1.0'
$portableFiles = @(
    'Zeno.exe',
    'ExplorerHooks.dll',
    'ExplorerTAP.dll'
)

function Find-MSBuild {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path $vswhere) {
        $found = & $vswhere -latest -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe' 2>$null | Select-Object -First 1
        if ($found -and (Test-Path $found)) { return $found }
    }
    $candidates = @(
        'D:\Program Files\VisualStudio\MSBuild\Current\Bin\MSBuild.exe',
        'C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe',
        'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\MSBuild\Current\Bin\MSBuild.exe'
    )
    foreach ($candidate in $candidates) {
        if (Test-Path $candidate) { return $candidate }
    }
    throw 'MSBuild.exe not found.'
}

function Find-SdkTool([string]$toolName) {
    $kitRoot = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin'
    if (Test-Path $kitRoot) {
        $found = Get-ChildItem -Path $kitRoot -Directory | Sort-Object Name -Descending | ForEach-Object {
            $p = Join-Path $_.FullName "x64\$toolName"
            if (Test-Path $p) { $p }
        } | Select-Object -First 1
        if ($found) { return $found }
    }
    $cmd = Get-Command $toolName -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    throw "$toolName not found in Windows 10/11 SDK."
}

if (-not $SkipBuild) {
    $msbuild = Find-MSBuild
    $env:SolutionDir = "$($root.TrimEnd('\'))\"
    Write-Host "Building Zeno ($Configuration|$Platform)..."
    $project = Join-Path $root 'Zeno\Zeno.vcxproj'
    & $msbuild $project /m /t:Build /p:Configuration=$Configuration /p:Platform=$Platform /v:m /nologo
    if ($LASTEXITCODE -ne 0) { throw "Build failed with exit code $LASTEXITCODE" }

    $uninstallerProj = Join-Path $root 'ZenoUninstaller\ZenoUninstaller.vcxproj'
    if (Test-Path $uninstallerProj) {
        Write-Host "Building ZenoUninstaller ($Configuration|$Platform)..."
        & $msbuild $uninstallerProj /m /t:Build /p:Configuration=$Configuration /p:Platform=$Platform /v:m /nologo
        if ($LASTEXITCODE -ne 0) { throw "Uninstaller build failed with exit code $LASTEXITCODE" }
    }
}

$outDir = if ([System.IO.Path]::IsPathRooted($OutputDir)) {
    [System.IO.Path]::GetFullPath($OutputDir)
} else {
    [System.IO.Path]::GetFullPath((Join-Path $root $OutputDir))
}
New-Item -ItemType Directory -Force $outDir | Out-Null

$binDir = Join-Path $root "$Platform\$Configuration"

# 1. Portable ZIP
$staging = Join-Path ([System.IO.Path]::GetTempPath()) ("zeno-portable-" + [guid]::NewGuid())
New-Item -ItemType Directory -Force $staging | Out-Null
try {
    foreach ($file in $portableFiles) {
        $src = Join-Path $binDir $file
        if (-not (Test-Path $src)) { throw "Missing build output: $src" }
        Copy-Item $src (Join-Path $staging $file) -Force
    }
    $uninstallerExe = Join-Path $binDir 'Uninstall.exe'
    if (Test-Path $uninstallerExe) {
        Copy-Item $uninstallerExe (Join-Path $staging 'Uninstall.exe') -Force
    }
    $kugouPlugin = Join-Path $binDir 'plugins\kugou-timeline.exe'
    if (Test-Path $kugouPlugin) {
        New-Item -ItemType Directory -Force (Join-Path $staging 'plugins') | Out-Null
        Copy-Item $kugouPlugin (Join-Path $staging 'plugins\kugou-timeline.exe') -Force
    }
    foreach ($doc in @('LICENSE', 'THIRD_PARTY_NOTICES.md')) {
        $docPath = Join-Path $root $doc
        if (Test-Path $docPath) {
            Copy-Item $docPath (Join-Path $staging $doc) -Force
        }
    }

    $zipOut = Join-Path $outDir "Zeno-$version-portable-$Platform.zip"
    if (Test-Path $zipOut) { Remove-Item $zipOut -Force }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    [System.IO.Compression.ZipFile]::CreateFromDirectory($staging, $zipOut, [System.IO.Compression.CompressionLevel]::Optimal, $false)
}
finally {
    Remove-Item $staging -Recurse -Force -ErrorAction SilentlyContinue
}

# 2. Optional MSIX package
if ($IncludeMsix) {
    $makeappx = Find-SdkTool 'makeappx.exe'
    $makepri  = Find-SdkTool 'makepri.exe'
    $msixArch = $Platform.ToLowerInvariant()
    $msixStage = Join-Path ([System.IO.Path]::GetTempPath()) ("zeno-msix-" + [guid]::NewGuid())
    $priConfig = Join-Path ([System.IO.Path]::GetTempPath()) ("zeno-priconfig-" + [guid]::NewGuid() + ".xml")
    New-Item -ItemType Directory -Force $msixStage | Out-Null

    try {
        foreach ($file in $portableFiles) {
            $src = Join-Path $binDir $file
            if (-not (Test-Path $src)) { throw "Missing build output: $src" }
            Copy-Item $src (Join-Path $msixStage $file) -Force
        }
        $uninstallerExe = Join-Path $binDir 'Uninstall.exe'
        if (-not (Test-Path $uninstallerExe)) { throw "Missing build output: $uninstallerExe" }
        Copy-Item $uninstallerExe (Join-Path $msixStage 'Uninstall.exe') -Force
        $kugouPlugin = Join-Path $binDir 'plugins\kugou-timeline.exe'
        if (Test-Path $kugouPlugin) {
            New-Item -ItemType Directory -Force (Join-Path $msixStage 'plugins') | Out-Null
            Copy-Item $kugouPlugin (Join-Path $msixStage 'plugins\kugou-timeline.exe') -Force
        }
        foreach ($doc in @('LICENSE', 'THIRD_PARTY_NOTICES.md')) {
            $docPath = Join-Path $root $doc
            if (Test-Path $docPath) {
                Copy-Item $docPath (Join-Path $msixStage $doc) -Force
            }
        }

        Copy-Item (Join-Path $root 'AppPackage\Assets') (Join-Path $msixStage 'Assets') -Recurse -Force
        Copy-Item (Join-Path $root 'AppPackage\Strings') (Join-Path $msixStage 'Strings') -Recurse -Force

        # Build resolved AppxManifest.xml for target architecture & VCLibs dependency
        [xml]$manifest = Get-Content (Join-Path $root 'AppPackage\Package.appxmanifest') -Raw -Encoding UTF8
        $ns = 'http://schemas.microsoft.com/appx/manifest/foundation/windows10'
        $manifest.Package.Identity.SetAttribute('ProcessorArchitecture', $msixArch)

        $vclibs = $manifest.CreateElement('PackageDependency', $ns)
        $vclibs.SetAttribute('Name', 'Microsoft.VCLibs.140.00')
        $vclibs.SetAttribute('MinVersion', '14.0.30035.0')
        $vclibs.SetAttribute('Publisher', 'CN=Microsoft Corporation, O=Microsoft Corporation, L=Redmond, S=Washington, C=US')
        $manifest.Package.Dependencies.AppendChild($vclibs) | Out-Null

        $resNode = $manifest.Package.Resources
        $resNode.RemoveAll()
        foreach ($lang in @('en-US', 'zh-CN')) {
            $r = $manifest.CreateElement('Resource', $ns)
            $r.SetAttribute('Language', $lang)
            $resNode.AppendChild($r) | Out-Null
        }

        $manifestPath = Join-Path $msixStage 'AppxManifest.xml'
        $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
        $sw = New-Object System.IO.StreamWriter($manifestPath, $false, $utf8NoBom)
        $manifest.Save($sw)
        $sw.Close()

        # Generate single unified resources.pri (disable bundle resource splitting for standalone .msix)
        & $makepri createconfig /cf $priConfig /dq en-US /pv 10.0.0 /o | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "makepri createconfig failed ($LASTEXITCODE)" }
        [xml]$priXml = Get-Content $priConfig -Raw -Encoding UTF8
        $pkgNode = $priXml.SelectSingleNode('//packaging')
        if ($pkgNode) { $pkgNode.ParentNode.RemoveChild($pkgNode) | Out-Null }
        $priXml.Save($priConfig)
        & $makepri new /pr $msixStage /cf $priConfig /mn $manifestPath /of (Join-Path $msixStage 'resources.pri') /o | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "makepri new failed ($LASTEXITCODE)" }

        # Remove source .resw directory after compiling into resources.pri
        Remove-Item (Join-Path $msixStage 'Strings') -Recurse -Force

        $msixOut = Join-Path $outDir "Zeno-$version-$msixArch.msix"
        if (Test-Path $msixOut) { Remove-Item $msixOut -Force }
        & $makeappx pack /d $msixStage /p $msixOut /o | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "makeappx pack failed ($LASTEXITCODE)" }

        if ($SignCertPfx -and (Test-Path $SignCertPfx)) {
            $signtool = Find-SdkTool 'signtool.exe'
            $signArgs = @('sign', '/fd', 'SHA256', '/f', $SignCertPfx)
            if ($SignCertPassword) { $signArgs += @('/p', $SignCertPassword) }
            $signArgs += $msixOut
            & $signtool @signArgs
            if ($LASTEXITCODE -ne 0) { throw "signtool failed ($LASTEXITCODE)" }

            # Also export the matching public certificate so first-time MSIX users can trust it
            $cerOut = Join-Path $outDir 'Zeno-SelfSign.cer'
            $pubCert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2(
                $SignCertPfx,
                $SignCertPassword,
                [System.Security.Cryptography.X509Certificates.X509KeyStorageFlags]::EphemeralKeySet
            )
            try {
                [System.IO.File]::WriteAllBytes($cerOut, $pubCert.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert))
            }
            finally {
                $pubCert.Dispose()
            }
        }
        elseif ($SelfSign) {
            $signtool = Find-SdkTool 'signtool.exe'
            $publisher = $manifest.Package.Identity.Publisher
            $tmpPfx = Join-Path ([System.IO.Path]::GetTempPath()) ("zeno-sign-" + [guid]::NewGuid() + ".pfx")
            $cerOut = Join-Path $outDir 'Zeno-SelfSign.cer'
            $pwdPlain = [guid]::NewGuid().ToString('N')
            $rsa = $null
            $cert = $null
            try {
                # Generate ephemeral SHA-256 RSA-2048 Code Signing cert purely in-memory (no CertStore pollution)
                $rsa = [System.Security.Cryptography.RSA]::Create(2048)
                $dn = New-Object System.Security.Cryptography.X509Certificates.X500DistinguishedName($publisher)
                $req = New-Object System.Security.Cryptography.X509Certificates.CertificateRequest($dn, $rsa, [System.Security.Cryptography.HashAlgorithmName]::SHA256, [System.Security.Cryptography.RSASignaturePadding]::Pkcs1)
                $req.CertificateExtensions.Add((New-Object System.Security.Cryptography.X509Certificates.X509BasicConstraintsExtension($false, $false, 0, $true)))
                $req.CertificateExtensions.Add((New-Object System.Security.Cryptography.X509Certificates.X509KeyUsageExtension([System.Security.Cryptography.X509Certificates.X509KeyUsageFlags]::DigitalSignature, $true)))
                $oids = New-Object System.Security.Cryptography.OidCollection
                $oids.Add((New-Object System.Security.Cryptography.Oid('1.3.6.1.5.5.7.3.3'))) | Out-Null
                $req.CertificateExtensions.Add((New-Object System.Security.Cryptography.X509Certificates.X509EnhancedKeyUsageExtension($oids, $false)))
                $notBefore = [DateTimeOffset]::UtcNow.AddMinutes(-5)
                $notAfter = $notBefore.AddYears(5)
                $cert = $req.CreateSelfSigned($notBefore, $notAfter)

                [System.IO.File]::WriteAllBytes($tmpPfx, $cert.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Pfx, $pwdPlain))
                [System.IO.File]::WriteAllBytes($cerOut, $cert.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert))

                & $signtool sign /fd SHA256 /f $tmpPfx /p $pwdPlain $msixOut
                if ($LASTEXITCODE -ne 0) { throw "signtool self-sign failed ($LASTEXITCODE)" }
            }
            finally {
                if ($cert) { $cert.Dispose() }
                if ($rsa) { $rsa.Dispose() }
                Remove-Item $tmpPfx -Force -ErrorAction SilentlyContinue
            }
        }
    }
    finally {
        Remove-Item $msixStage -Recurse -Force -ErrorAction SilentlyContinue
        Remove-Item $priConfig -Force -ErrorAction SilentlyContinue
    }
}

$hashFile = Join-Path $outDir 'SHA256SUMS.txt'
Remove-Item $hashFile -Force -ErrorAction SilentlyContinue
Get-ChildItem $outDir -File | Where-Object Name -ne 'SHA256SUMS.txt' | Sort-Object Name | ForEach-Object {
    $hash = (Get-FileHash $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    "$hash  $($_.Name)"
} | Set-Content $hashFile -Encoding ASCII

Write-Host "Release artifacts in ${outDir}:"
Get-ChildItem $outDir | Sort-Object Name | Select-Object Name, Length | Format-Table -AutoSize
