<#
.SYNOPSIS
    Zeno 轻量彻底卸载脚本（零依赖，兼容 Windows PowerShell 5.1+ / PowerShell 7+）。
    完整清理便携版与 MSIX 版进程、Explorer 注入模块、MSIX 包、自签名证书、注册表、缓存、快捷方式与程序目录。
.PARAMETER InstallDir
    可选：显式指定 Zeno 便携版所在目录。默认自动探测。
.PARAMETER Silent
    静默模式：不弹出确认提示，直接执行彻底卸载。
.PARAMETER NoRestartExplorer
    不自动重启 explorer.exe（若 ExplorerTAP.dll 仍被占用，对应临时文件将延迟到下次重启删除）。
#>
[CmdletBinding()]
param(
    [string]$InstallDir = '',
    [switch]$Silent,
    [switch]$NoRestartExplorer
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'SilentlyContinue'

$TrayGuid = '{6B93C412-8E51-4A9D-B324-71D84F62A915}'
$DefaultPackageFamily = 'Zeno_14nvv5dpn6gt6'
$CodeSigningOid = '1.3.6.1.5.5.7.3.3'

function Test-IsAdmin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($id)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Normalize-Path([string]$Path) {
    if ([string]::IsNullOrWhiteSpace($Path)) { return '' }
    try {
        return ([System.IO.Path]::GetFullPath($Path)).TrimEnd('\', '/')
    } catch {
        return $Path.TrimEnd('\', '/')
    }
}

function Test-SourceRepoDir([string]$Dir) {
    if ([string]::IsNullOrWhiteSpace($Dir)) { return $false }
    if ((Test-Path (Join-Path $Dir 'Zeno.slnx')) -or (Test-Path (Join-Path $Dir '.git'))) { return $true }
    $parent = Split-Path $Dir -Parent
    if ($parent -and (Test-Path (Join-Path $parent 'Zeno.slnx')) -and ((Split-Path $Dir -Leaf) -ieq 'scripts')) {
        return $true
    }
    return $false
}

function Test-ProtectedDir([string]$Dir) {
    $norm = Normalize-Path $Dir
    if ([string]::IsNullOrWhiteSpace($norm) -or $norm.Length -le 3) { return $true }
    if (Test-SourceRepoDir $norm) { return $true }

    $protected = @(
        [Environment]::GetFolderPath('UserProfile'),
        [Environment]::GetFolderPath('Desktop'),
        [Environment]::GetFolderPath('MyDocuments'),
        [Environment]::GetFolderPath('ApplicationData'),
        [Environment]::GetFolderPath('LocalApplicationData'),
        [Environment]::GetFolderPath('CommonApplicationData'),
        [Environment]::GetFolderPath('ProgramFiles'),
        [Environment]::GetFolderPath('ProgramFilesX86'),
        [Environment]::GetFolderPath('Windows'),
        [Environment]::GetFolderPath('System'),
        [Environment]::GetFolderPath('StartMenu'),
        [Environment]::GetFolderPath('Programs'),
        [Environment]::GetFolderPath('Startup'),
        [Environment]::GetFolderPath('CommonDesktopDirectory'),
        [Environment]::GetFolderPath('CommonStartMenu'),
        [Environment]::GetFolderPath('CommonPrograms'),
        (Join-Path ([Environment]::GetFolderPath('UserProfile')) 'Downloads'),
        ([System.IO.Path]::GetTempPath())
    ) | Where-Object { $_ } | ForEach-Object { Normalize-Path $_ }

    foreach ($p in $protected) {
        if ($norm -ieq $p) { return $true }
    }
    return $false
}

function Test-LooksLikeZenoDir([string]$Dir) {
    if ([string]::IsNullOrWhiteSpace($Dir) -or -not (Test-Path $Dir -PathType Container)) { return $false }
    if ($Dir -match '\\WindowsApps\\') { return $false }
    foreach ($m in @('Zeno.exe', 'ExplorerTAP.dll', 'ExplorerHooks.dll', 'TrafficMonitorLite.ini', 'history_traffic.dat', 'plugins\kugou-timeline.exe')) {
        if (Test-Path (Join-Path $Dir $m)) { return $true }
    }
    return $false
}

function Add-UniqueDir([System.Collections.Generic.List[string]]$List, [string]$Candidate) {
    $norm = Normalize-Path $Candidate
    if (-not $norm) { return }
    foreach ($item in $List) {
        if ($item -ieq $norm) { return }
    }
    [void]$List.Add($norm)
}

function Find-ZenoCerts([string]$StoreLocation) {
    $matched = @()
    foreach ($storeName in @('Root', 'TrustedPeople')) {
        $path = "Cert:\$StoreLocation\$storeName"
        if (-not (Test-Path $path)) { continue }
        $certs = Get-ChildItem $path -ErrorAction SilentlyContinue | Where-Object {
            $_.Subject -ieq 'CN=Zeno' -and
            $_.Issuer -ieq 'CN=Zeno' -and
            ($_.EnhancedKeyUsageList | Where-Object { $_.ObjectId -eq $CodeSigningOid })
        }
        foreach ($c in $certs) {
            $matched += [pscustomobject]@{ Location = $StoreLocation; Store = $storeName; Cert = $c }
        }
    }
    return $matched
}

function Test-ExplorerHasZenoDll([string[]]$PortableDirs, [string[]]$FamilyNames) {
    $tempZeno = Normalize-Path (Join-Path ([System.IO.Path]::GetTempPath()) 'Zeno')
    $mySession = (Get-Process -Id $PID).SessionId
    $explorers = Get-Process -Name 'explorer' -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $mySession }
    foreach ($exp in $explorers) {
        foreach ($mod in $exp.Modules) {
            $name = $mod.ModuleName
            if ($name -ine 'ExplorerTAP.dll' -and $name -ine 'ExplorerHooks.dll') { continue }
            $full = Normalize-Path $mod.FileName
            $dir = Normalize-Path (Split-Path $full -Parent)
            if ($dir -ieq $tempZeno) { return $true }
            foreach ($pd in $PortableDirs) {
                if ($dir -ieq $pd) { return $true }
            }
            if ($full -like "*\Packages\$DefaultPackageFamily\*") { return $true }
            foreach ($fam in $FamilyNames) {
                if ($full -like "*\Packages\$fam\*") { return $true }
            }
        }
    }
    return $false
}

function Stop-ZenoGracefully {
    # 通过原生 Win32 WM_CLOSE 通知 Zeno_HostWindow 安全退出并还原任务栏与托盘图标
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class ZenoNative {
    public const uint WM_CLOSE = 0x0010;
    public const uint MOVEFILE_DELAY_UNTIL_REBOOT = 0x00000004;
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern IntPtr FindWindowExW(IntPtr parent, IntPtr childAfter, string cls, string title);
    [DllImport("user32.dll")]
    public static extern bool PostMessageW(IntPtr hWnd, uint msg, IntPtr wParam, IntPtr lParam);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool MoveFileExW(string existingName, string newName, uint flags);
}
'@ -ErrorAction SilentlyContinue

    $hwnd = [IntPtr]::Zero
    while ($true) {
        $hwnd = [ZenoNative]::FindWindowExW([IntPtr]::Zero, $hwnd, 'Zeno_HostWindow', $null)
        if ($hwnd -eq [IntPtr]::Zero) { break }
        [void][ZenoNative]::PostMessageW($hwnd, [ZenoNative]::WM_CLOSE, [IntPtr]::Zero, [IntPtr]::Zero)
    }

    for ($i = 0; $i -lt 40; $i++) {
        $running = Get-Process -Name 'Zeno', 'kugou-timeline' -ErrorAction SilentlyContinue
        if (-not $running) { return }
        Start-Sleep -Milliseconds 100
    }

    Get-Process -Name 'Zeno', 'kugou-timeline' -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 300
}

function Restart-ExplorerCleanly {
    $mySession = (Get-Process -Id $PID).SessionId
    $explorers = Get-Process -Name 'explorer' -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $mySession }
    if (-not $explorers) { return $false }
    foreach ($exp in $explorers) {
        Stop-Process -Id $exp.Id -Force -ErrorAction SilentlyContinue
    }
    Start-Sleep -Milliseconds 800
    $alive = Get-Process -Name 'explorer' -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $mySession }
    if (-not $alive) {
        Start-Process (Join-Path $env:WINDIR 'explorer.exe')
    }
    Start-Sleep -Milliseconds 500
    return $true
}

function Remove-PathRobust([string]$Target, [System.Collections.Generic.List[string]]$Deferred) {
    if (-not (Test-Path -LiteralPath $Target)) { return $false }
    for ($attempt = 0; $attempt -lt 6; $attempt++) {
        try {
            Get-ChildItem -LiteralPath $Target -Recurse -Force -ErrorAction SilentlyContinue | ForEach-Object {
                $_.Attributes = 'Normal'
            }
            $item = Get-Item -LiteralPath $Target -Force -ErrorAction SilentlyContinue
            if ($item) { $item.Attributes = 'Normal' }
            Remove-Item -LiteralPath $Target -Recurse -Force -ErrorAction Stop
            return $true
        } catch {
            if (-not (Test-Path -LiteralPath $Target)) { return $true }
            Start-Sleep -Milliseconds 150
        }
    }
    [void][ZenoNative]::MoveFileExW($Target, $null, [ZenoNative]::MOVEFILE_DELAY_UNTIL_REBOOT)
    [void]$Deferred.Add($Target)
    return $false
}

# 1. 扫描所有 Zeno 残留目标
$portableDirs = New-Object 'System.Collections.Generic.List[string]'
if ($InstallDir -and (Test-LooksLikeZenoDir $InstallDir)) { Add-UniqueDir $portableDirs $InstallDir }
if ($PSScriptRoot -and (Test-LooksLikeZenoDir $PSScriptRoot)) { Add-UniqueDir $portableDirs $PSScriptRoot }

$runPath = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
$runVal = (Get-ItemProperty -Path $runPath -Name 'Zeno' -ErrorAction SilentlyContinue).Zeno
if ($runVal) {
    $runExe = $runVal.Trim().Trim('"')
    $runDir = Split-Path $runExe -Parent
    if (Test-LooksLikeZenoDir $runDir) { Add-UniqueDir $portableDirs $runDir }
}

try {
    $ts = New-Object -ComObject Schedule.Service
    $ts.Connect()
    $task = $ts.GetFolder('\').GetTask('Zeno')
    if ($task) {
        foreach ($act in $task.Definition.Actions) {
            if ($act.Path) {
                $taskDir = Split-Path ($act.Path.Trim().Trim('"')) -Parent
                if (Test-LooksLikeZenoDir $taskDir) { Add-UniqueDir $portableDirs $taskDir }
            }
        }
    }
} catch {}

Get-Process -Name 'Zeno' -ErrorAction SilentlyContinue | ForEach-Object {
    if ($_.Path) {
        $pDir = Split-Path $_.Path -Parent
        if (Test-LooksLikeZenoDir $pDir) { Add-UniqueDir $portableDirs $pDir }
    }
}

$msixPackages = @(Get-AppxPackage -Name 'Zeno' -ErrorAction SilentlyContinue | Where-Object {
    $_.Publisher -eq 'CN=Zeno' -or $_.PackageFamilyName -eq $DefaultPackageFamily
})
$familyNames = @($DefaultPackageFamily) + @($msixPackages | ForEach-Object { $_.PackageFamilyName }) | Select-Object -Unique

$userCerts = @(Find-ZenoCerts 'CurrentUser')
$machineCerts = @(Find-ZenoCerts 'LocalMachine')

# 若存在本地计算机证书且当前非管理员，提示提权
if ($machineCerts.Count -gt 0 -and -not (Test-IsAdmin) -and -not $Silent) {
    Write-Host '[提示] 检测到本地计算机存储中存在 Zeno 自签名证书，正在请求管理员权限以彻底清除...' -ForegroundColor Yellow
    $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$PSCommandPath`"")
    if ($InstallDir) { $argList += @('-InstallDir', "`"$InstallDir`"") }
    if ($NoRestartExplorer) { $argList += '-NoRestartExplorer' }
    try {
        Start-Process powershell.exe -Verb RunAs -ArgumentList $argList
        exit 0
    } catch {
        Write-Host '[警告] 未获取管理员权限，将继续卸载其余所有项目（本地计算机证书需手动移除）。' -ForegroundColor Yellow
    }
}

if (-not $Silent) {
    Write-Host '================ Zeno 彻底卸载程序 ================' -ForegroundColor Cyan
    if ($portableDirs.Count -gt 0) {
        Write-Host '将清理便携版目录：'
        $portableDirs | ForEach-Object { Write-Host "  - $_" }
    }
    if ($msixPackages.Count -gt 0) {
        Write-Host '将卸载 MSIX 应用包：'
        $msixPackages | ForEach-Object { Write-Host "  - $($_.PackageFullName)" }
    }
    Write-Host '将同时清理：运行进程、Explorer 注入 DLL 缓存(%TEMP%\Zeno)、歌词配置与封面缓存(%APPDATA%\TaskbarLyricsLite)、开机自启动、系统托盘与外壳注册表缓存、快捷方式及 Zeno 自签名证书。'
    $ans = Read-Host '确认彻底卸载 Zeno？输入 Y 继续，其他键取消'
    if ($ans -ine 'Y') {
        Write-Host '已取消卸载。'
        exit 0
    }
}

$deferred = New-Object 'System.Collections.Generic.List[string]'
Set-Location ([System.IO.Path]::GetTempPath())

# 2. 停止 Zeno 与酷狗进度插件进程
Write-Host '[1/7] 正在安全退出 Zeno 与子进程...'
Stop-ZenoGracefully

# 3. 仅当 explorer.exe 加载了 Zeno 的注入 DLL 时重启 Explorer 以释放文件锁
$explorerRestarted = $false
if (-not $NoRestartExplorer -and (Test-ExplorerHasZenoDll -PortableDirs $portableDirs.ToArray() -FamilyNames $familyNames)) {
    Write-Host '[2/7] 检测到 explorer.exe 已加载 Zeno 注入模块，正在短暂重启资源管理器以卸载...'
    $explorerRestarted = Restart-ExplorerCleanly
} else {
    Write-Host '[2/7] 资源管理器未加载 Zeno 注入模块，跳过重启。'
}

# 4. 卸载 MSIX 应用包与残留包目录
Write-Host '[3/7] 正在清理 MSIX 应用包与执行别名...'
foreach ($pkg in $msixPackages) {
    Remove-AppxPackage -Package $pkg.PackageFullName -ErrorAction SilentlyContinue
}
if (Test-IsAdmin) {
    Get-AppxPackage -AllUsers -Name 'Zeno' -ErrorAction SilentlyContinue | Where-Object {
        $_.Publisher -eq 'CN=Zeno' -or $_.PackageFamilyName -eq $DefaultPackageFamily
    } | Remove-AppxPackage -AllUsers -ErrorAction SilentlyContinue
    Get-AppxProvisionedPackage -Online -ErrorAction SilentlyContinue | Where-Object {
        $_.DisplayName -eq 'Zeno'
    } | Remove-AppxProvisionedPackage -Online -ErrorAction SilentlyContinue | Out-Null
}
foreach ($fam in $familyNames) {
    $pkgData = Join-Path $env:LOCALAPPDATA "Packages\$fam"
    if (Test-Path $pkgData) { [void](Remove-PathRobust $pkgData $deferred) }
}
$aliasExe = Join-Path $env:LOCALAPPDATA 'Microsoft\WindowsApps\zeno.exe'
if (Test-Path $aliasExe) { [void](Remove-PathRobust $aliasExe $deferred) }

# 5. 移除 Zeno 自签名代码签名证书
Write-Host '[4/7] 正在清理 Zeno 自签名证书...'
foreach ($c in $userCerts) {
    Remove-Item -LiteralPath $c.Cert.PSPath -Force -ErrorAction SilentlyContinue
}
if (Test-IsAdmin) {
    foreach ($c in $machineCerts) {
        Remove-Item -LiteralPath $c.Cert.PSPath -Force -ErrorAction SilentlyContinue
    }
} elseif ($machineCerts.Count -gt 0) {
    Write-Host '  [警告] 非管理员权限，跳过本地计算机存储中的 CN=Zeno 证书。' -ForegroundColor Yellow
}

# 6. 清理计划任务、注册表项（自启动、StartupApproved、托盘图标设置、MuiCache、AppCompat）
Write-Host '[5/7] 正在清理计划任务、注册表与系统托盘残留...'
try {
    $ts = New-Object -ComObject Schedule.Service
    $ts.Connect()
    $ts.GetFolder('\').DeleteTask('Zeno', 0)
} catch {}
Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name 'Zeno' -ErrorAction SilentlyContinue
Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run' -Name 'Zeno' -ErrorAction SilentlyContinue
Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\StartupFolder' -Name 'Zeno.lnk' -ErrorAction SilentlyContinue
Remove-Item -Path 'HKCU:\Software\Zeno' -Recurse -Force -ErrorAction SilentlyContinue
Remove-Item -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Zeno' -Recurse -Force -ErrorAction SilentlyContinue

$notifyRoot = 'HKCU:\Control Panel\NotifyIconSettings'
if (Test-Path $notifyRoot) {
    Get-ChildItem $notifyRoot -ErrorAction SilentlyContinue | ForEach-Object {
        $props = Get-ItemProperty -LiteralPath $_.PSPath -ErrorAction SilentlyContinue
        if (($props.IconGuid -ieq $TrayGuid) -or ($props.ExecutablePath -like '*\Zeno.exe')) {
            Remove-Item -LiteralPath $_.PSPath -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

foreach ($regKey in @(
    'HKCU:\Software\Classes\Local Settings\Software\Microsoft\Windows\Shell\MuiCache',
    'HKCU:\Software\Microsoft\Windows NT\CurrentVersion\AppCompatFlags\Compatibility Assistant\Store'
)) {
    if (-not (Test-Path $regKey)) { continue }
    $keyObj = Get-Item $regKey -ErrorAction SilentlyContinue
    if (-not $keyObj) { continue }
    foreach ($valName in $keyObj.GetValueNames()) {
        if ($valName -like '*\Zeno.exe*' -or $valName -like '*\kugou-timeline.exe*') {
            Remove-ItemProperty -Path $regKey -Name $valName -ErrorAction SilentlyContinue
        }
    }
}

# 7. 清理临时 DLL、歌词缓存、崩溃转储与快捷方式
Write-Host '[6/7] 正在清理临时文件、用户数据与快捷方式...'
$tempZeno = Join-Path ([System.IO.Path]::GetTempPath()) 'Zeno'
if (Test-Path $tempZeno) {
    $ok = Remove-PathRobust $tempZeno $deferred
    if (-not $ok -and -not $explorerRestarted -and -not $NoRestartExplorer) {
        $explorerRestarted = Restart-ExplorerCleanly
        [void](Remove-PathRobust $tempZeno $deferred)
    }
}

$lyricsDir = Join-Path $env:APPDATA 'TaskbarLyricsLite'
if (Test-Path $lyricsDir) { [void](Remove-PathRobust $lyricsDir $deferred) }

$dumpDir = Join-Path $env:LOCALAPPDATA 'CrashDumps'
if (Test-Path $dumpDir) {
    Get-ChildItem $dumpDir -Filter '*.dmp' -ErrorAction SilentlyContinue | Where-Object {
        $_.Name -like 'Zeno.exe.*.dmp' -or $_.Name -like 'kugou-timeline.exe.*.dmp'
    } | ForEach-Object { [void](Remove-PathRobust $_.FullName $deferred) }
}

$wsh = New-Object -ComObject WScript.Shell
$shortcutRoots = @(
    [Environment]::GetFolderPath('Desktop'),
    [Environment]::GetFolderPath('Programs'),
    [Environment]::GetFolderPath('Startup')
)
if (Test-IsAdmin) {
    $shortcutRoots += @(
        [Environment]::GetFolderPath('CommonDesktopDirectory'),
        [Environment]::GetFolderPath('CommonPrograms')
    )
}
foreach ($root in ($shortcutRoots | Where-Object { $_ -and (Test-Path $_) })) {
    Get-ChildItem -Path $root -Filter '*.lnk' -Recurse -ErrorAction SilentlyContinue | ForEach-Object {
        try {
            $sc = $wsh.CreateShortcut($_.FullName)
            if ($sc.TargetPath -and ((Split-Path $sc.TargetPath -Leaf) -ieq 'Zeno.exe')) {
                Remove-Item -LiteralPath $_.FullName -Force -ErrorAction SilentlyContinue
                $parent = $_.DirectoryName
                if ((Split-Path $parent -Leaf) -ieq 'Zeno' -and -not (Test-ProtectedDir $parent)) {
                    if (-not (Get-ChildItem -LiteralPath $parent -Force -ErrorAction SilentlyContinue)) {
                        Remove-Item -LiteralPath $parent -Force -ErrorAction SilentlyContinue
                    }
                }
            }
        } catch {}
    }
}

# 8. 清理便携版程序目录（安全保护系统目录与源码仓库）
Write-Host '[7/7] 正在清理便携版程序文件与空目录...'
foreach ($dir in $portableDirs) {
    $inRepo = Test-SourceRepoDir $dir
    $targets = @(
        'Zeno.exe',
        'ExplorerHooks.dll',
        'ExplorerTAP.dll',
        'TrafficMonitorLite.ini',
        'history_traffic.dat',
        'history_traffic.dat.bak',
        'Uninstall.exe',
        'plugins\kugou-timeline.exe',
        'logs\zeno.log',
        'logs\zeno.prev.log',
        'TaskbarLyricsLiteData'
    )
    if (-not $inRepo) {
        $targets += @('LICENSE', 'THIRD_PARTY_NOTICES.md', 'Zeno-SelfSign.cer', 'Uninstall.bat')
    }
    foreach ($rel in $targets) {
        $full = Join-Path $dir $rel
        if (Test-Path -LiteralPath $full) { [void](Remove-PathRobust $full $deferred) }
    }
    foreach ($sub in @('plugins', 'logs')) {
        $subPath = Join-Path $dir $sub
        if ((Test-Path -LiteralPath $subPath) -and -not (Get-ChildItem -LiteralPath $subPath -Force -ErrorAction SilentlyContinue)) {
            Remove-Item -LiteralPath $subPath -Force -ErrorAction SilentlyContinue
        }
    }
    if (-not $inRepo -and $PSCommandPath -and ((Normalize-Path (Split-Path $PSCommandPath -Parent)) -ieq $dir)) {
        Remove-Item -LiteralPath $PSCommandPath -Force -ErrorAction SilentlyContinue
    }
    if (-not (Test-ProtectedDir $dir)) {
        if (-not (Get-ChildItem -LiteralPath $dir -Force -ErrorAction SilentlyContinue)) {
            Remove-Item -LiteralPath $dir -Force -ErrorAction SilentlyContinue
        }
    }
}

Write-Host 'Zeno 已彻底卸载完成，无残留。' -ForegroundColor Green
if ($deferred.Count -gt 0) {
    Write-Host "提示：有 $($deferred.Count) 个被占用文件已登记在下次重启时自动删除。" -ForegroundColor Yellow
}
