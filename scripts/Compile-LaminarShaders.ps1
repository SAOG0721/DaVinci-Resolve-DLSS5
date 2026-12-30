param(
    [Parameter(Mandatory)][string]$SdkDirectory,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [Parameter(Mandatory)][string]$FxcPath
)

$ErrorActionPreference = 'Stop'

$shaderRoot = Join-Path $SdkDirectory 'shaders'
$commonHeader = Join-Path $shaderRoot 'lam_common.hlsli'
if (-not (Test-Path -LiteralPath $commonHeader -PathType Leaf)) {
    throw "Laminar common shader header not found: $commonHeader"
}
if (-not (Test-Path -LiteralPath $FxcPath -PathType Leaf)) {
    throw "FXC compiler not found: $FxcPath"
}

New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null

# Exact 27 cs_5_0 compute shader entry points matching upstream Laminar CMakeLists.txt
$shaders = @(
    # Shared Stage 1: Feature Pyramid & 1-Frame SCD
    @{ File = 'lam_feature_prep.hlsl';  Entry = 'CS_PrepL0';                Header = 'cs_prep_l0.h';              Var = 'g_cs_prep_l0' },
    @{ File = 'lam_feature_prep.hlsl';  Entry = 'CS_DownsampleAntialiased'; Header = 'cs_downsample_aa.h';        Var = 'g_cs_downsample_aa' },
    @{ File = 'lam_feature_prep.hlsl';  Entry = 'CS_ScdAccumulate';         Header = 'cs_scd_accumulate.h';       Var = 'g_cs_scd_accumulate' },
    @{ File = 'lam_feature_prep.hlsl';  Entry = 'CS_ScdResolve';            Header = 'cs_scd_resolve.h';          Var = 'g_cs_scd_resolve' },

    # Shared v0.2 Stage 4B/5B: Edge-Stopping Flat Propagation & Quality L1 Aux Sync
    @{ File = 'lam_flat_prop.hlsl';     Entry = 'CS_FlatPropTile';          Header = 'cs_flat_prop_tile.h';       Var = 'g_cs_flat_prop_tile' },
    @{ File = 'lam_flat_prop.hlsl';     Entry = 'CS_RefineAuxL1';           Header = 'cs_refine_aux_l1.h';        Var = 'g_cs_refine_aux_l1' },

    # Variant A: Laminar-DIS++
    @{ File = 'lam_solver_dis.hlsl';    Entry = 'CS_DisCoarseSeed';         Header = 'cs_dis_coarse_seed.h';      Var = 'g_cs_dis_coarse_seed' },
    @{ File = 'lam_solver_dis.hlsl';    Entry = 'CS_DisRefine';             Header = 'cs_dis_refine.h';           Var = 'g_cs_dis_refine' },
    @{ File = 'lam_solver_dis.hlsl';    Entry = 'CS_DisConsistencyFill';    Header = 'cs_dis_consistency_fill.h'; Var = 'g_cs_dis_consistency_fill' },
    @{ File = 'lam_solver_dis.hlsl';    Entry = 'CS_DisEdgeMedian';         Header = 'cs_dis_edge_median.h';      Var = 'g_cs_dis_edge_median' },

    # Variant B: Laminar-CPM
    @{ File = 'lam_solver_cpm.hlsl';    Entry = 'CS_CpmCoarseSeed';         Header = 'cs_cpm_coarse_seed.h';      Var = 'g_cs_cpm_coarse_seed' },
    @{ File = 'lam_solver_cpm.hlsl';    Entry = 'CS_CpmJfaPropagate';       Header = 'cs_cpm_jfa_propagate.h';    Var = 'g_cs_cpm_jfa_propagate' },
    @{ File = 'lam_solver_cpm.hlsl';    Entry = 'CS_CpmConsistencyFill';    Header = 'cs_cpm_consistency_fill.h'; Var = 'g_cs_cpm_consistency_fill' },
    @{ File = 'lam_solver_cpm.hlsl';    Entry = 'CS_CpmMedianParabolic';    Header = 'cs_cpm_median_parabolic.h'; Var = 'g_cs_cpm_median_parabolic' },
    @{ File = 'lam_solver_cpm.hlsl';    Entry = 'CS_CpmMedianOnly';         Header = 'cs_cpm_median_only.h';      Var = 'g_cs_cpm_median_only' },

    # Variant A+B Fusion: Laminar-CPM-LK
    @{ File = 'lam_refine_lk.hlsl';     Entry = 'CS_RefineInverseLK';       Header = 'cs_refine_inverse_lk.h';    Var = 'g_cs_refine_inverse_lk' },

    # Variant C: GPU-Optimized Kalman-DIS++ + Winner-Takes-All
    @{ File = 'lam_solver_kalman_opt.hlsl'; Entry = 'CS_KOpt_PrepLumaGrad';        Header = 'cs_kopt_prep_luma_grad.h'; Var = 'g_cs_kopt_prep_luma_grad' },
    @{ File = 'lam_solver_kalman_opt.hlsl'; Entry = 'CS_KOpt_Downsample2x';        Header = 'cs_kopt_downsample2x.h';   Var = 'g_cs_kopt_downsample2x' },
    @{ File = 'lam_solver_kalman_opt.hlsl'; Entry = 'CS_KOpt_PatchSeed';           Header = 'cs_kopt_patch_seed.h';     Var = 'g_cs_kopt_patch_seed' },
    @{ File = 'lam_solver_kalman_opt.hlsl'; Entry = 'CS_KOpt_PatchRedBlackProp';   Header = 'cs_kopt_patch_rb_prop.h';  Var = 'g_cs_kopt_patch_rb_prop' },
    @{ File = 'lam_solver_kalman_opt.hlsl'; Entry = 'CS_KOpt_PatchKalmanUpdate12'; Header = 'cs_kopt_patch_kalman12.h'; Var = 'g_cs_kopt_patch_kalman12' },
    @{ File = 'lam_solver_kalman_opt.hlsl'; Entry = 'CS_KOpt_DensifyFlow';         Header = 'cs_kopt_densify_flow.h';   Var = 'g_cs_kopt_densify_flow' },
    @{ File = 'lam_solver_kalman_opt.hlsl'; Entry = 'CS_KOpt_GlobalAffineIRLS';    Header = 'cs_kopt_global_affine.h';  Var = 'g_cs_kopt_global_affine' },
    @{ File = 'lam_solver_kalman_opt.hlsl'; Entry = 'CS_KOpt_WinnerTakesAll';      Header = 'cs_kopt_wta.h';            Var = 'g_cs_kopt_wta' },

    # Shared Stage 6: Full-Res Self-Guided Convex Upsample, Static UI Persistence & Meta
    @{ File = 'lam_upsample_pack.hlsl'; Entry = 'CS_UpsamplePack';          Header = 'cs_upsample_pack.h';        Var = 'g_cs_upsample_pack' },
    @{ File = 'lam_upsample_pack.hlsl'; Entry = 'CS_GlobalMetaReduce';      Header = 'cs_global_meta_reduce.h';   Var = 'g_cs_global_meta_reduce' },
    @{ File = 'lam_upsample_pack.hlsl'; Entry = 'CS_UpsampleForward';       Header = 'cs_upsample_forward.h';     Var = 'g_cs_upsample_forward' }
)

foreach ($shader in $shaders) {
    $srcPath = Join-Path $shaderRoot $shader.File
    if (-not (Test-Path -LiteralPath $srcPath -PathType Leaf)) {
        throw "Laminar shader source not found: $srcPath"
    }
    $outHeader = Join-Path $OutputDirectory $shader.Header
    & $FxcPath /nologo /T cs_5_0 /E $shader.Entry /O3 /WX /I $shaderRoot /Vn $shader.Var /Fh $outHeader $srcPath
    if ($LASTEXITCODE -ne 0) {
        throw "Laminar shader compilation failed for $($shader.File) [$($shader.Entry)] (exit $LASTEXITCODE)"
    }
}
