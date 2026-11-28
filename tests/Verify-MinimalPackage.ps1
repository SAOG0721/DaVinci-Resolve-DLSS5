[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$PackageRoot,
    [string]$RuntimeDll='',
    [string]$Receipt=''
)
$ErrorActionPreference='Stop'
$PackageRoot=[IO.Path]::GetFullPath($PackageRoot)
$installGuideName=[string]([char]0x5B89)+[char]0x88C5+[char]0x8BF4+[char]0x660E+'.txt'
$expected=@('Install.cmd','Uninstall.cmd',$installGuideName,'installer','ResolveDlss5.ofx.bundle') | Sort-Object
$roots=@(Get-ChildItem -LiteralPath $PackageRoot | Select-Object -ExpandProperty Name | Sort-Object)
if(($roots -join '|') -ne ($expected -join '|')){throw ('Unexpected top-level package content: '+($roots -join ', '))}
$manageScript=Join-Path $PackageRoot 'installer\Manage-Install.ps1'
$restoreScript=Join-Path $PackageRoot 'installer\Restore.ps1'
if(!(Test-Path -LiteralPath $manageScript -PathType Leaf) -or !(Test-Path -LiteralPath $restoreScript -PathType Leaf)){
    throw 'Missing installer scripts under installer/'
}
$metadataRelative='ResolveDlss5.ofx.bundle\Contents\package.json'
$metadataPath=Join-Path $PackageRoot $metadataRelative
$metadata=Get-Content -LiteralPath $metadataPath -Raw | ConvertFrom-Json
if($metadata.InstallerFormat -ne 1 -or $metadata.ValidationAllowed -ne $true){throw 'Unexpected installation gates'}
if($metadata.RuntimeIncluded -ne $true -or $metadata.PSObject.Properties.Match('RequiredRuntimeSHA256').Count -ne 0){throw 'Unexpected runtime package metadata'}
$target='C:\Program Files\Common Files\OFX\Plugins\ResolveDlss5.ofx.bundle'
function Snapshot {
    $plugin=Join-Path $target 'Contents\Win64\ResolveDlss5.ofx'
    $runtime=Join-Path $target 'Contents\Win64\runtime\nvngx_dlssnr.dll'
    $backup=Join-Path $env:LOCALAPPDATA 'ResolveDlss5\Backups'
    [ordered]@{
        Plugin=if(Test-Path -LiteralPath $plugin){(Get-FileHash -LiteralPath $plugin).Hash}else{''};
        Runtime=if(Test-Path -LiteralPath $runtime){(Get-FileHash -LiteralPath $runtime).Hash}else{''};
        BackupCount=if(Test-Path -LiteralPath $backup){@(Get-ChildItem -LiteralPath $backup -Directory).Count}else{0}
    } | ConvertTo-Json -Compress
}
$before=Snapshot
$bundledRuntime=Join-Path $PackageRoot 'ResolveDlss5.ofx.bundle\Contents\Win64\runtime\nvngx_dlssnr.dll'
$defaultPreview=(& $manageScript -Mode Install -PackageRoot $PackageRoot -NonInteractive | Out-String) | ConvertFrom-Json
if($defaultPreview.RuntimeSource -ne $bundledRuntime -or $defaultPreview.RuntimeSHA256 -ne (Get-FileHash -LiteralPath $bundledRuntime).Hash){throw 'Bundled runtime was not selected by default'}
if($defaultPreview.WritesPerformed -ne $false -or $defaultPreview.PluginSHA256 -ne $metadata.PluginSHA256){throw 'Installation preview differs'}
$uninstallPreview=(& $manageScript -Mode Uninstall -PackageRoot $PackageRoot -NonInteractive | Out-String) | ConvertFrom-Json
if($uninstallPreview.WritesPerformed -ne $false -or $uninstallPreview.Action -ne 'Uninstall'){throw 'Uninstall preview differs'}

if(!$RuntimeDll){$RuntimeDll=$bundledRuntime}
$temporaryRoot=Join-Path ([IO.Path]::GetTempPath()) ('ResolveDlss5-package-check-'+[guid]::NewGuid().ToString('N'))
try {
    New-Item -ItemType Directory -Path (Join-Path $temporaryRoot 'installer') -Force | Out-Null
    Copy-Item -LiteralPath $manageScript -Destination (Join-Path $temporaryRoot 'installer\Manage-Install.ps1')
    Copy-Item -LiteralPath (Join-Path $PackageRoot 'ResolveDlss5.ofx.bundle') -Destination $temporaryRoot -Recurse
    $tempManage=Join-Path $temporaryRoot 'installer\Manage-Install.ps1'

    $alternateRuntime=Join-Path $temporaryRoot 'alternate-runtime.dll'
    Copy-Item -LiteralPath $RuntimeDll -Destination $alternateRuntime
    # An unused PE overlay changes identity without loading or executing the DLL.
    $alternateStream=[IO.File]::Open($alternateRuntime,[IO.FileMode]::Append,[IO.FileAccess]::Write)
    try {$marker=[Text.Encoding]::UTF8.GetBytes('ResolveDlss5 runtime selection preview');$alternateStream.Write($marker,0,$marker.Length)}
    finally {$alternateStream.Dispose()}
    $alternateHash=(Get-FileHash -LiteralPath $alternateRuntime).Hash
    if($alternateHash -eq (Get-FileHash -LiteralPath $RuntimeDll).Hash){throw 'Runtime selection test did not change identity'}
    $alternatePreview=(& $tempManage -Mode Install -PackageRoot $temporaryRoot -RuntimeDll $alternateRuntime -NonInteractive | Out-String) | ConvertFrom-Json
    if($alternatePreview.RuntimeSHA256 -ne $alternateHash -or $alternatePreview.WritesPerformed -ne $false){throw 'Alternate runtime was not accepted'}

    $legacyMetadata=Get-Content -LiteralPath $metadataPath -Raw | ConvertFrom-Json
    $legacyMetadata | Add-Member -NotePropertyName RequiredRuntimeSHA256 -NotePropertyValue ('0'*64)
    $legacyMetadata | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $temporaryRoot $metadataRelative) -Encoding utf8
    $legacyPreview=(& $tempManage -Mode Install -PackageRoot $temporaryRoot -RuntimeDll $alternateRuntime -NonInteractive | Out-String) | ConvertFrom-Json
    if($legacyPreview.RuntimeSHA256 -ne $alternateHash){throw 'Legacy manifest restricted runtime selection'}

    $missingRuntimeRejected=$false
    try {& $tempManage -Mode Install -PackageRoot $temporaryRoot -RuntimeDll (Join-Path $temporaryRoot 'missing.dll') -NonInteractive | Out-Null}
    catch {if($_.Exception.Message -ne 'Runtime DLL file was not found'){throw};$missingRuntimeRejected=$true}
    if(!$missingRuntimeRejected){throw 'Missing runtime was accepted'}

    $cases=@(
        @{Name='Failed test';Error='Compact package requires';Change={param($m) $m.ValidationSummary.Tests[0].Passed=$false}},
        @{Name='Missing test';Error='Invalid compact validation summary';Change={param($m) $m.ValidationSummary.Tests=@($m.ValidationSummary.Tests | Select-Object -Skip 1)}},
        @{Name='Duplicate test';Error='Compact package requires';Change={param($m) $m.ValidationSummary.Tests[1].Name=$m.ValidationSummary.Tests[0].Name}},
        @{Name='Wrong binary evidence';Error='Invalid compact validation summary';Change={param($m) $m.ValidationSummary.PluginSHA256=('0'*64)}},
        @{Name='Invalid report hash';Error='Invalid compact validation summary';Change={param($m) $m.ValidationSummary.ContractReportSHA256='invalid'}}
    )
    $rejected=@()
    foreach($case in $cases){
        $copy=Get-Content -LiteralPath $metadataPath -Raw | ConvertFrom-Json
        & $case.Change $copy
        $copy | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $temporaryRoot $metadataRelative) -Encoding utf8
        $caught=$false
        try { & $tempManage -Mode Install -PackageRoot $temporaryRoot -RuntimeDll $RuntimeDll -NonInteractive | Out-Null }
        catch {
            if($_.Exception.Message -notlike ($case.Error+'*')){throw}
            $caught=$true
        }
        if(!$caught){throw ('Invalid compact proof accepted: '+$case.Name)}
        $rejected+=$case.Name
    }
} finally {
    if(Test-Path -LiteralPath $temporaryRoot){Remove-Item -LiteralPath $temporaryRoot -Recurse -Force -ErrorAction SilentlyContinue}
}

$restorePreviewPassed=$false
if($Receipt){
    $restore=(& $restoreScript -Receipt $Receipt | Out-String) | ConvertFrom-Json
    if($restore.WritesPerformed -ne $false -or !$restore.HadOriginal){throw 'Rollback preview differs'}
    $restorePreviewPassed=$true
}
$after=Snapshot
if($before -ne $after){throw 'Installed files or backup count changed during previews'}
[ordered]@{
    PowerShell=$PSVersionTable.PSVersion.ToString();TopLevelEntries=$roots;
    InstallationPreviewPassed=$true;UninstallPreviewPassed=$true;RollbackPreviewPassed=$restorePreviewPassed;
    InvalidSummariesRejected=$rejected;InstalledAndBackupsUnchanged=$true;
    BundledRuntimeSelectedByDefault=$true;DifferentRuntimeSHA256Accepted=$true;
    LegacyRequiredRuntimeSHA256Ignored=$true;MissingRuntimeRejected=$missingRuntimeRejected;
    PluginSHA256=$metadata.PluginSHA256
} | ConvertTo-Json -Depth 4
