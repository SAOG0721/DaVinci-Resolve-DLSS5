param(
    [Parameter(Mandatory)][string]$Source,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [Parameter(Mandatory)][string]$FxcPath
)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null

$entries = @(
    'EncodeHostToProxy',
    'DownsampleColorVertical',
    'DownsampleColorHorizontal',
    'DownsampleGuidance',
    'PrepareResidual',
    'UpsampleResidualHorizontal',
    'CompositeToHostVertical',
    'ApplyOutputView',
    'HashBufferReduce',
    'PackProxyToLinearRgba8',
    'DensifyNvofToMotion',
    'PrepareTemporalInput',
    'CopyMotionTexToBuffer'
)

foreach ($entry in $entries) {
    $header = Join-Path $OutputDirectory ("Neural_" + $entry + ".h")
    $symbol = "kNeural_" + $entry + "_Bytecode"
    & $FxcPath /nologo /T cs_5_1 /E $entry /O3 /Ges /Fh $header /Vn $symbol $Source
    if ($LASTEXITCODE -ne 0) {
        throw "Neural shader compilation failed for entry point: $entry"
    }
}
