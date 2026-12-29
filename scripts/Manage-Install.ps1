# SPDX-License-Identifier: GPL-3.0-only
[CmdletBinding()]
param(
    [ValidateSet('Install', 'Uninstall')][string]$Mode = 'Install',
    [string]$PackageRoot = '',
    [string]$RuntimeDll = '',
    [string]$BackupRoot = (Join-Path $env:LOCALAPPDATA 'ResolveDlss5\Backups'),
    [switch]$Apply,
    [switch]$NonInteractive,
    [string]$TranscriptLog = ''
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$IsZh = [Globalization.CultureInfo]::CurrentUICulture.Name -like 'zh*'
function Msg([string]$Zh, [string]$En) {
    if ($IsZh) { return $Zh }
    return $En
}

function Write-Ui([string]$Text = '', [ConsoleColor]$Color = [ConsoleColor]::Gray) {
    if (-not $NonInteractive -or $TranscriptLog) {
        if ($Color -eq [ConsoleColor]::Gray) {
            Write-Host $Text
        } else {
            Write-Host $Text -ForegroundColor $Color
        }
        if ($TranscriptLog) {
            [IO.File]::AppendAllText($TranscriptLog, $Text + [Environment]::NewLine, [Text.UTF8Encoding]::new($false))
        }
    }
}

function Resolve-FullPath([string]$Path) {
    [IO.Path]::GetFullPath($Path.Trim().Trim('"'))
}

function Get-Sha256Upper([string]$Path) {
    (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToUpperInvariant()
}

function Test-IsAdministrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = [Security.Principal.WindowsPrincipal]::new($identity)
    $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Assert-NgxRuntimeDll([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw 'Runtime DLL file was not found'
    }
    $bytes = [IO.File]::ReadAllBytes($Path)
    if ($bytes.Length -lt 128 -or [BitConverter]::ToUInt16($bytes, 0) -ne 0x5A4D) {
        throw "Runtime is not a PE DLL: $Path"
    }
    $pe = [BitConverter]::ToInt32($bytes, 0x3C)
    if ($pe -lt 0 -or $pe + 264 -gt $bytes.Length -or [BitConverter]::ToUInt32($bytes, $pe) -ne 0x4550) {
        throw 'Invalid runtime PE header'
    }
    if ([BitConverter]::ToUInt16($bytes, $pe + 4) -ne 0x8664 -or [BitConverter]::ToUInt16($bytes, $pe + 24) -ne 0x20B) {
        throw 'Runtime must be x64'
    }
    if (([BitConverter]::ToUInt16($bytes, $pe + 22) -band 0x2000) -eq 0) {
        throw 'Runtime PE image must be a DLL'
    }
    $count = [BitConverter]::ToUInt16($bytes, $pe + 6)
    $sectionStart = $pe + 24 + [BitConverter]::ToUInt16($bytes, $pe + 20)
    if ($sectionStart + $count * 40 -gt $bytes.Length) {
        throw 'Runtime section table is truncated'
    }
    $sections = @()
    for ($i = 0; $i -lt $count; $i++) {
        $o = $sectionStart + $i * 40
        $sections += ,[pscustomobject]@{
            VA     = [uint64][BitConverter]::ToUInt32($bytes, $o + 12)
            Size   = [uint64][BitConverter]::ToUInt32($bytes, $o + 16)
            Offset = [uint64][BitConverter]::ToUInt32($bytes, $o + 20)
        }
    }
    function Convert-Rva([uint32]$Rva, [uint32]$Length = 1) {
        foreach ($section in $sections) {
            if ($Rva -ge $section.VA -and [uint64]$Rva + $Length -le $section.VA + $section.Size) {
                $offset = [uint64]$Rva - $section.VA + $section.Offset
                if ($offset + $Length -gt $bytes.Length) { throw 'Runtime export range is truncated' }
                return [int]$offset
            }
        }
        throw 'Runtime export RVA is outside file-backed sections'
    }
    $export = Convert-Rva ([BitConverter]::ToUInt32($bytes, $pe + 24 + 112)) 40
    $namesCount = [BitConverter]::ToUInt32($bytes, $export + 24)
    if ($namesCount -gt 65536) { throw 'Runtime export table exceeds bounds' }
    $names = Convert-Rva ([BitConverter]::ToUInt32($bytes, $export + 32)) ($namesCount * 4)
    $exports = @{}
    for ($i = 0; $i -lt $namesCount; $i++) {
        $offset = Convert-Rva ([BitConverter]::ToUInt32($bytes, $names + $i * 4))
        $end = $offset
        while ($end -lt $bytes.Length -and $end - $offset -lt 256 -and $bytes[$end] -ne 0) { $end++ }
        if ($end -ge $bytes.Length -or $end - $offset -ge 256) { throw 'Runtime export name is unterminated' }
        $exports[[Text.Encoding]::ASCII.GetString($bytes, $offset, $end - $offset)] = $true
    }
    foreach ($name in @(
        'NVSDK_NGX_D3D12_Init_Ext',
        'NVSDK_NGX_D3D12_CreateFeature',
        'NVSDK_NGX_D3D12_EvaluateFeature',
        'NVSDK_NGX_D3D12_ReleaseFeature',
        'NVSDK_NGX_D3D12_Shutdown1')) {
        if (-not $exports.ContainsKey($name)) { throw "Runtime capability is missing: $name" }
    }
}

function Invoke-ElevatedChild(
    [string]$ResolvedPackageRoot,
    [string]$ResolvedRuntimeDll,
    [string]$ResolvedBackupBase
) {
    $logFile = Join-Path $env:TEMP ('resolve-dlss5-install-' + [Guid]::NewGuid().ToString('N') + '.log')
    $argTokens = @(
        '-NoProfile',
        '-ExecutionPolicy', 'Bypass',
        '-File', ('"' + $PSCommandPath + '"'),
        '-Mode', $Mode,
        '-PackageRoot', ('"' + $ResolvedPackageRoot + '"'),
        '-BackupRoot', ('"' + $ResolvedBackupBase + '"'),
        '-Apply',
        '-NonInteractive',
        '-TranscriptLog', ('"' + $logFile + '"')
    )
    if ($ResolvedRuntimeDll) {
        $argTokens += @('-RuntimeDll', ('"' + $ResolvedRuntimeDll + '"'))
    }

    Write-Ui (Msg '写入 C:\Program Files\Common Files\OFX\Plugins 需要管理员权限，请在弹出的 UAC 窗口中确认继续...' 'Administrator privileges are required for C:\Program Files\Common Files\OFX\Plugins. Please approve the UAC prompt...') Cyan
    $proc = Start-Process -FilePath (Join-Path $PSHOME 'powershell.exe') -ArgumentList ($argTokens -join ' ') -Verb RunAs -Wait -PassThru
    if (Test-Path -LiteralPath $logFile -PathType Leaf) {
        $lines = Get-Content -LiteralPath $logFile -Encoding UTF8 -ErrorAction SilentlyContinue
        foreach ($line in $lines) { Write-Host $line }
        Remove-Item -LiteralPath $logFile -Force -ErrorAction SilentlyContinue
    }
    if ($proc.ExitCode -ne 0) {
        throw (Msg "管理员权限操作失败（退出码 $($proc.ExitCode)）。" "Elevated operation failed with exit code $($proc.ExitCode).")
    }
}

try {
    $targetRoot = 'C:\Program Files\Common Files\OFX\Plugins\ResolveDlss5.ofx.bundle'
    if ([IO.Path]::GetFullPath($targetRoot) -ne 'C:\Program Files\Common Files\OFX\Plugins\ResolveDlss5.ofx.bundle') {
        throw 'Unexpected install target'
    }

    if (-not $PackageRoot) {
        $folderName = [IO.Path]::GetFileName($PSScriptRoot.TrimEnd('\', '/'))
        if ($folderName -ieq 'installer') {
            $PackageRoot = [IO.Path]::GetDirectoryName($PSScriptRoot.TrimEnd('\', '/'))
        } elseif ((Test-Path -LiteralPath (Join-Path $PSScriptRoot 'manifest.json')) -or
                  (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'ResolveDlss5.ofx.bundle\Contents\package.json'))) {
            $PackageRoot = $PSScriptRoot
        } else {
            $PackageRoot = Join-Path $PSScriptRoot '..\dist\0.6.0'
        }
    }
    $resolvedPackage = Resolve-FullPath $PackageRoot
    $resolvedBackupBase = Resolve-FullPath $BackupRoot

    if (-not $NonInteractive) {
        $banner = if ($Mode -eq 'Install') {
            Msg '=== Resolve DLSS5 Neural Filter 安装向导 ===' '=== Resolve DLSS5 Neural Filter Installer ==='
        } else {
            Msg '=== Resolve DLSS5 Neural Filter 卸载向导 ===' '=== Resolve DLSS5 Neural Filter Uninstaller ==='
        }
        Write-Ui $banner Cyan
    }

    if ($Mode -eq 'Uninstall') {
        $exists = Test-Path -LiteralPath $targetRoot -PathType Container
        if (-not $Apply) {
            [ordered]@{
                Mode            = 'PreviewOnly'
                Action          = 'Uninstall'
                Target          = $targetRoot
                Installed       = [bool]$exists
                ResolveRunning  = [bool](Get-Process Resolve -ErrorAction SilentlyContinue)
                WritesPerformed = $false
            } | ConvertTo-Json -Depth 4
            return
        }

        if (-not $exists) {
            Write-Ui ''
            Write-Ui (Msg "未检测到已安装的 Resolve DLSS5 插件（$targetRoot 不存在），无需卸载。" "Resolve DLSS5 is not installed at $targetRoot.") Yellow
            return
        }

        if ($NonInteractive) {
            if (Get-Process Resolve -ErrorAction SilentlyContinue) {
                throw 'Close DaVinci Resolve before uninstalling ResolveDlss5.ofx.bundle'
            }
        } else {
            while (Get-Process Resolve -ErrorAction SilentlyContinue) {
                Write-Ui ''
                Write-Ui (Msg '检测到 DaVinci Resolve 正在运行，请先完全关闭 Resolve 后按 Enter 继续（输入 Q 取消）。' 'DaVinci Resolve is currently running. Close Resolve completely and press Enter to continue (or Q to cancel).') Yellow
                $ans = Read-Host
                if ($ans -match '^[Qq]$') {
                    Write-Ui (Msg '已取消。' 'Cancelled.') Yellow
                    exit 0
                }
            }
            if (-not (Test-IsAdministrator)) {
                Invoke-ElevatedChild -ResolvedPackageRoot $resolvedPackage -ResolvedRuntimeDll '' -ResolvedBackupBase $resolvedBackupBase
                exit 0
            }
        }

        if (-not (Test-IsAdministrator)) {
            throw 'Administrator privileges are required to remove C:\Program Files\Common Files\OFX\Plugins\ResolveDlss5.ofx.bundle'
        }
        Remove-Item -LiteralPath $targetRoot -Recurse -Force
        Write-Ui ''
        Write-Ui (Msg '卸载完成！' 'Uninstall complete!') Green
        Write-Ui (Msg "  已移除插件目录: $targetRoot" "  Removed bundle: $targetRoot")
        Write-Ui (Msg 'DaVinci Resolve 本身及其他 OFX 插件未受影响。' 'DaVinci Resolve and all other OFX plugins were left untouched.') Cyan
        return
    }

    # --- Install Mode ---
    if ([IO.Path]::GetPathRoot($resolvedBackupBase) -ne [IO.Path]::GetPathRoot($targetRoot)) {
        throw 'Atomic bundle replacement requires a backup directory on the target volume'
    }

    $manifestPath = Join-Path $resolvedPackage 'manifest.json'
    if (-not (Test-Path -LiteralPath $manifestPath -PathType Leaf)) {
        $manifestPath = Join-Path $resolvedPackage 'ResolveDlss5.ofx.bundle\Contents\package.json'
    }
    if (-not (Test-Path -LiteralPath $manifestPath -PathType Leaf)) {
        throw (Msg "未找到安装包清单: $manifestPath" "Package manifest not found: $manifestPath")
    }
    $manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
    $sourceBundle = Join-Path $resolvedPackage 'ResolveDlss5.ofx.bundle'
    $sourcePlugin = Join-Path $sourceBundle 'Contents\Win64\ResolveDlss5.ofx'
    if (-not (Test-Path -LiteralPath $sourcePlugin -PathType Leaf)) {
        throw (Msg "安装包缺少核心插件: $sourcePlugin" "Package is missing plugin binary: $sourcePlugin")
    }
    if ((Get-Sha256Upper $sourcePlugin) -ne ([string]$manifest.PluginSHA256).ToUpperInvariant()) {
        throw 'Candidate plugin hash mismatch'
    }
    if ($manifest.Version -notin @('0.6.0', '0.5.0', '0.4.1', '0.4.0')) {
        throw 'Unsupported package manifest version'
    }

    $compactPackage = ($manifest.PSObject.Properties.Name -contains 'InstallerFormat' -and $manifest.InstallerFormat -eq 1)
    if ($compactPackage) {
        $summary = $manifest.ValidationSummary
        $requiredTests = @(
            'ResolveDlss5.Feature18RuntimeSmoke',
            'ResolveDlss5.Core',
            'ResolveDlss5.TimelineRuntimeSmoke',
            'ResolveDlss5.GpuContracts'
        )
        if ([int]$manifest.PackageRevision -ge 4) { $requiredTests += 'ResolveDlss5.OpticalFlow' }
        if ([int]$manifest.PackageRevision -ge 7) { $requiredTests += @('ResolveDlss5.AntiFlicker', 'ResolveDlss5.AntiFlickerGpu', 'ResolveDlss5.OfxHarness') }
        if ([int]$manifest.PackageRevision -ge 8) { $requiredTests += 'ResolveDlss5.FusionContracts' }
        if (-not $summary -or
            ([string]$summary.PluginSHA256).ToUpperInvariant() -ne ([string]$manifest.PluginSHA256).ToUpperInvariant() -or
            [string]$summary.ContractReportSHA256 -notmatch '^[A-Fa-f0-9]{64}$' -or
            [int]$manifest.TestsPassed -ne $requiredTests.Count -or
            @($summary.Tests).Count -ne $requiredTests.Count) {
            throw 'Invalid compact validation summary'
        }
        foreach ($name in $requiredTests) {
            if (@($summary.Tests | Where-Object { $_.Name -eq $name -and $_.Passed -eq $true }).Count -ne 1) {
                throw ('Compact package requires a passed test: ' + $name)
            }
        }
    }

    $selectedRuntime = ''
    if ($RuntimeDll) {
        $selectedRuntime = Resolve-FullPath $RuntimeDll
    } elseif ($manifest.RuntimeIncluded) {
        $selectedRuntime = Join-Path $sourceBundle 'Contents\Win64\runtime\nvngx_dlssnr.dll'
    } else {
        $selectedRuntime = Join-Path $targetRoot 'Contents\Win64\runtime\nvngx_dlssnr.dll'
    }
    Assert-NgxRuntimeDll $selectedRuntime
    $runtimeHash = Get-Sha256Upper $selectedRuntime

    if (-not $Apply) {
        [ordered]@{
            Mode              = 'PreviewOnly'
            Action            = 'Install'
            Version           = $manifest.Version
            Target            = $targetRoot
            BackupRoot        = $resolvedBackupBase
            PluginSHA256      = ([string]$manifest.PluginSHA256).ToUpperInvariant()
            RuntimeSource     = $selectedRuntime
            RuntimeSHA256     = $runtimeHash
            ResolveRunning    = [bool](Get-Process Resolve -ErrorAction SilentlyContinue)
            WritesPerformed   = $false
        } | ConvertTo-Json -Depth 4
        return
    }

    if ($NonInteractive) {
        if (Get-Process Resolve -ErrorAction SilentlyContinue) {
            throw 'Close DaVinci Resolve before installing ResolveDlss5.ofx.bundle'
        }
    } else {
        while (Get-Process Resolve -ErrorAction SilentlyContinue) {
            Write-Ui ''
            Write-Ui (Msg '检测到 DaVinci Resolve 正在运行，请先完全关闭 Resolve 后按 Enter 继续（输入 Q 取消）。' 'DaVinci Resolve is currently running. Close Resolve completely and press Enter to continue (or Q to cancel).') Yellow
            $ans = Read-Host
            if ($ans -match '^[Qq]$') {
                Write-Ui (Msg '已取消。' 'Cancelled.') Yellow
                exit 0
            }
        }
        if (-not (Test-IsAdministrator)) {
            Invoke-ElevatedChild -ResolvedPackageRoot $resolvedPackage -ResolvedRuntimeDll $selectedRuntime -ResolvedBackupBase $resolvedBackupBase
            exit 0
        }
    }

    if (-not (Test-IsAdministrator)) {
        throw 'Administrator privileges are required to write to C:\Program Files\Common Files\OFX\Plugins'
    }

    $pluginsParent = Split-Path -Parent $targetRoot
    if (-not (Test-Path -LiteralPath $pluginsParent -PathType Container)) {
        New-Item -ItemType Directory -Path $pluginsParent -Force | Out-Null
    }

    $stamp = (Get-Date -Format 'yyyyMMdd-HHmmss') + '-' + [Guid]::NewGuid().ToString('N').Substring(0, 8)
    $transactionRoot = Join-Path $resolvedBackupBase $stamp
    $stage = Join-Path $transactionRoot 'staged\ResolveDlss5.ofx.bundle'
    $backup = Join-Path $transactionRoot 'original\ResolveDlss5.ofx.bundle'
    $receipt = Join-Path $transactionRoot 'receipt.json'
    New-Item -ItemType Directory -Path (Split-Path -Parent $stage), (Split-Path -Parent $backup) -Force | Out-Null
    Copy-Item -LiteralPath $sourceBundle -Destination $stage -Recurse -Force
    $stageRuntime = Join-Path $stage 'Contents\Win64\runtime'
    New-Item -ItemType Directory -Path $stageRuntime -Force | Out-Null
    Copy-Item -LiteralPath $selectedRuntime -Destination (Join-Path $stageRuntime 'nvngx_dlssnr.dll') -Force

    if ((Get-Sha256Upper (Join-Path $stage 'Contents\Win64\ResolveDlss5.ofx')) -ne ([string]$manifest.PluginSHA256).ToUpperInvariant()) {
        throw 'Staged plugin verification failed'
    }
    if ((Get-Sha256Upper (Join-Path $stageRuntime 'nvngx_dlssnr.dll')) -ne $runtimeHash) {
        throw 'Staged runtime verification failed'
    }

    $hadOriginal = Test-Path -LiteralPath $targetRoot
    $originalMoved = $false
    $installedMoved = $false
    try {
        if ($hadOriginal) {
            Move-Item -LiteralPath $targetRoot -Destination $backup
            $originalMoved = $true
        }
        Move-Item -LiteralPath $stage -Destination $targetRoot
        $installedMoved = $true
        if ((Get-Sha256Upper (Join-Path $targetRoot 'Contents\Win64\ResolveDlss5.ofx')) -ne ([string]$manifest.PluginSHA256).ToUpperInvariant()) {
            throw 'Installed plugin verification failed'
        }
        if ((Get-Sha256Upper (Join-Path $targetRoot 'Contents\Win64\runtime\nvngx_dlssnr.dll')) -ne $runtimeHash) {
            throw 'Installed runtime verification failed'
        }
        [ordered]@{
            Version       = $manifest.Version
            Target        = $targetRoot
            Backup        = $backup
            HadOriginal   = $hadOriginal
            PluginSHA256  = ([string]$manifest.PluginSHA256).ToUpperInvariant()
            RuntimeSHA256 = $runtimeHash
            InstalledAt   = (Get-Date).ToString('o')
        } | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $receipt -Encoding UTF8
    } catch {
        if ($installedMoved -and (Test-Path -LiteralPath $targetRoot)) {
            Move-Item -LiteralPath $targetRoot -Destination (Join-Path $transactionRoot 'failed-install.bundle')
        }
        if ($originalMoved) {
            Move-Item -LiteralPath $backup -Destination $targetRoot
        }
        throw
    }

    Write-Ui ''
    Write-Ui (Msg '安装成功！' 'Installation succeeded!') Green
    Write-Ui (Msg "  插件版本: $($manifest.Version)" "  Version: $($manifest.Version)")
    Write-Ui (Msg "  安装目录: $targetRoot" "  Installed to: $targetRoot")
    Write-Ui (Msg "  运行库:   $selectedRuntime" "  Runtime DLL: $selectedRuntime")
    Write-Ui (Msg "  备份收据: $receipt" "  Restore receipt: $receipt")
    Write-Ui (Msg '现在可以启动 DaVinci Resolve，在效果库「OpenFX → DLSS Experimental」中添加「DLSS Neural Video Experimental」。' 'You can now launch DaVinci Resolve and add "DLSS Neural Video Experimental" under OpenFX -> DLSS Experimental.') Cyan
} catch {
    Write-Ui ''
    Write-Ui (Msg "操作失败: $($_.Exception.Message)" "Operation failed: $($_.Exception.Message)") Red
    if ($TranscriptLog) { exit 1 }
    throw
}
