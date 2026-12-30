cmake_minimum_required(VERSION 3.25)

project(ResolveDlss5 VERSION 0.6.0 LANGUAGES CXX RC)

if(NOT WIN32)
    message(FATAL_ERROR "ResolveDlss5 currently supports Windows only")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(
    RESOLVE_DLSS5_BUILD_SMOKE_TEST
    "Build a standalone Feature 18 create/evaluate smoke test"
    ON
)

set(_default_ofx_sdk "$ENV{RESOLVE_OFX_SDK_ROOT}")
if(_default_ofx_sdk STREQUAL "")
    set(
        _default_ofx_sdk
        "C:/ProgramData/Blackmagic Design/DaVinci Resolve/Support/Developer/OpenFX"
    )
endif()
set(
    RESOLVE_OFX_SDK_ROOT
    "${_default_ofx_sdk}"
    CACHE PATH
    "DaVinci Resolve Developer/OpenFX directory"
)

set(
    DLSS_SDK_ROOT
    "$ENV{DLSS_SDK_ROOT}"
    CACHE PATH
    "NVIDIA NGX/DLSS SDK used for the parameter ABI and static loader"
)
set(
    DLSSNR_RUNTIME_DLL
    "$ENV{DLSSNR_RUNTIME_DLL}"
    CACHE FILEPATH
    "Authorized nvngx_dlssnr.dll copied into the private OFX runtime directory"
)

set(OFX_INCLUDE_DIR "${RESOLVE_OFX_SDK_ROOT}/OpenFX-1.4/include")
set(OFX_SUPPORT_INCLUDE_DIR "${RESOLVE_OFX_SDK_ROOT}/Support/include")
set(OFX_SUPPORT_LIBRARY_DIR "${RESOLVE_OFX_SDK_ROOT}/Support/Library")

foreach(required_path IN ITEMS
        "${OFX_INCLUDE_DIR}/ofxImageEffect.h"
        "${OFX_SUPPORT_INCLUDE_DIR}/ofxsImageEffect.h"
        "${OFX_SUPPORT_LIBRARY_DIR}/ofxsCore.cpp")
    if(NOT EXISTS "${required_path}")
        message(FATAL_ERROR
            "Resolve OpenFX SDK file not found: ${required_path}\n"
            "Set RESOLVE_OFX_SDK_ROOT in the environment or CMake cache.")
    endif()
endforeach()

foreach(required_path IN ITEMS
        "${DLSS_SDK_ROOT}/include/nvsdk_ngx.h"
        "${DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib")
    if(NOT EXISTS "${required_path}")
        message(FATAL_ERROR
            "NVIDIA NGX/DLSS SDK file not found: ${required_path}\n"
            "Set DLSS_SDK_ROOT in the environment or CMake cache. "
            "The SDK is intentionally not vendored in this repository.")
    endif()
endforeach()

find_package(CUDAToolkit 12 REQUIRED)

set(FIDELITYFX_SDK_ROOT "$ENV{FIDELITYFX_SDK_ROOT}" CACHE PATH "External FidelityFX SDK v2.3.0 root")
set(NVOF_SDK_ROOT "$ENV{NVOF_SDK_ROOT}" CACHE PATH "External NVIDIA optical flow headers")
set(LAMINAR_SDK_ROOT "$ENV{LAMINAR_SDK_ROOT}" CACHE PATH "External Project Laminar v0.5.0 source root")
set(DXC_PATH "$ENV{DXC_PATH}" CACHE FILEPATH "DXC compiler for optical flow")
if(NOT DXC_PATH)
    find_program(_resolved_dxc NAMES dxc.exe dxc)
    if(_resolved_dxc)
        set(DXC_PATH "${_resolved_dxc}" CACHE FILEPATH "DXC compiler for optical flow" FORCE)
    endif()
endif()
set(FFX_ROOT "${FIDELITYFX_SDK_ROOT}/Kits/FidelityFX")
foreach(required_path IN ITEMS
        "${FFX_ROOT}/backend/dx12/ffx_dx12.cpp"
        "${FFX_ROOT}/framegeneration/fsr3/include/ffx_opticalflow.h"
        "${NVOF_SDK_ROOT}/nvOpticalFlowCuda.h"
        "${DXC_PATH}")
    if(NOT EXISTS "${required_path}" OR IS_DIRECTORY "${required_path}")
        message(FATAL_ERROR
            "Optical flow build dependency not found: ${required_path}\n"
            "Set FIDELITYFX_SDK_ROOT, NVOF_SDK_ROOT and DXC_PATH in the environment or CMake cache.")
    endif()
endforeach()

foreach(required_path IN ITEMS
        "${LAMINAR_SDK_ROOT}/include/laminar/laminar_engine.h"
        "${LAMINAR_SDK_ROOT}/src/laminar_engine.cpp"
        "${LAMINAR_SDK_ROOT}/src/laminar_shaders.cpp"
        "${LAMINAR_SDK_ROOT}/shaders/lam_common.hlsli")
    if(NOT EXISTS "${required_path}" OR IS_DIRECTORY "${required_path}")
        message(FATAL_ERROR
            "Project Laminar SDK file not found: ${required_path}\n"
            "Set LAMINAR_SDK_ROOT in the environment or CMake cache.")
    endif()
endforeach()

get_filename_component(_shader_compiler_directory "${DXC_PATH}" DIRECTORY)
set(FXC_PATH "${_shader_compiler_directory}/fxc.exe" CACHE FILEPATH "FXC compiler for precompiled shaders")
if(NOT EXISTS "${FXC_PATH}")
    message(FATAL_ERROR "Set FXC_PATH to the Windows SDK fxc.exe for shader compilation")
endif()

set(FFX_SHADERS "${CMAKE_BINARY_DIR}/FidelityFXOpticalFlow")
add_custom_target(GenerateOpticalFlowShaders
    COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/Generate-FidelityFXOpticalFlowShaders.ps1"
        -SdkDirectory "${FIDELITYFX_SDK_ROOT}" -OutputDirectory "${FFX_SHADERS}" -DxcPath "${DXC_PATH}"
    VERBATIM)

set(LAMINAR_SHADER_DIRECTORY "${CMAKE_BINARY_DIR}/LaminarShaders")
set(LAMINAR_SHADER_HEADERS
    "${LAMINAR_SHADER_DIRECTORY}/cs_prep_l0.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_downsample_aa.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_scd_accumulate.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_scd_resolve.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_flat_prop_tile.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_refine_aux_l1.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_dis_coarse_seed.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_dis_refine.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_dis_consistency_fill.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_dis_edge_median.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_cpm_coarse_seed.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_cpm_jfa_propagate.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_cpm_consistency_fill.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_cpm_median_parabolic.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_cpm_median_only.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_refine_inverse_lk.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_kopt_prep_luma_grad.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_kopt_downsample2x.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_kopt_patch_seed.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_kopt_patch_rb_prop.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_kopt_patch_kalman12.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_kopt_densify_flow.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_kopt_global_affine.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_kopt_wta.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_upsample_pack.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_global_meta_reduce.h"
    "${LAMINAR_SHADER_DIRECTORY}/cs_upsample_forward.h"
)
add_custom_command(
    OUTPUT ${LAMINAR_SHADER_HEADERS}
    COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/Compile-LaminarShaders.ps1"
        -SdkDirectory "${LAMINAR_SDK_ROOT}"
        -OutputDirectory "${LAMINAR_SHADER_DIRECTORY}"
        -FxcPath "${FXC_PATH}"
    DEPENDS
        "${LAMINAR_SDK_ROOT}/shaders/lam_common.hlsli"
        "${LAMINAR_SDK_ROOT}/shaders/lam_feature_prep.hlsl"
        "${LAMINAR_SDK_ROOT}/shaders/lam_flat_prop.hlsl"
        "${LAMINAR_SDK_ROOT}/shaders/lam_solver_dis.hlsl"
        "${LAMINAR_SDK_ROOT}/shaders/lam_solver_cpm.hlsl"
        "${LAMINAR_SDK_ROOT}/shaders/lam_refine_lk.hlsl"
        "${LAMINAR_SDK_ROOT}/shaders/lam_solver_kalman_opt.hlsl"
        "${LAMINAR_SDK_ROOT}/shaders/lam_upsample_pack.hlsl"
        scripts/Compile-LaminarShaders.ps1
    VERBATIM)
add_custom_target(CompileLaminarShaders DEPENDS ${LAMINAR_SHADER_HEADERS})
set_source_files_properties("${LAMINAR_SDK_ROOT}/src/laminar_shaders.cpp" PROPERTIES OBJECT_DEPENDS "${LAMINAR_SHADER_HEADERS}")

add_library(ResolveOpticalFlow STATIC
    src/OpticalFlow.cpp
    src/AmdFlow.cpp
    src/LaminarFlow.cpp
    src/ColorPipeline.cpp
    "${LAMINAR_SDK_ROOT}/src/laminar_engine.cpp"
    "${LAMINAR_SDK_ROOT}/src/laminar_shaders.cpp"
    "${FFX_ROOT}/api/internal/ffx_assert.cpp"
    "${FFX_ROOT}/api/internal/ffx_message.cpp"
    "${FFX_ROOT}/api/internal/ffx_object_management.cpp"
    "${FFX_ROOT}/backend/dx12/ffx_dx12.cpp"
    "${FFX_ROOT}/backend/dx12/ffx_backends_dx12.cpp"
    "${FFX_ROOT}/framegeneration/fsr3/internal/ffx_opticalflow.cpp"
    "${FFX_ROOT}/framegeneration/fsr3/internal/ffx_opticalflow_shaderblobs.cpp")
add_dependencies(ResolveOpticalFlow GenerateOpticalFlowShaders CompileLaminarShaders)
target_include_directories(ResolveOpticalFlow PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${FFX_SHADERS}"
    "${NVOF_SDK_ROOT}"
    "${LAMINAR_SDK_ROOT}/include"
    "${LAMINAR_SDK_ROOT}/src"
    "${LAMINAR_SHADER_DIRECTORY}"
    "${FFX_ROOT}/backend/dx12"
    "${FFX_ROOT}/framegeneration/fsr3/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/compat")
target_compile_definitions(ResolveOpticalFlow PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_compile_options(ResolveOpticalFlow PRIVATE /utf-8 /EHsc)
target_link_libraries(ResolveOpticalFlow PUBLIC CUDA::cuda_driver d3d12 d3d11 dxgi)
set_target_properties(ResolveOpticalFlow PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(OFX_SUPPORT_SOURCES
    "${OFX_SUPPORT_LIBRARY_DIR}/ofxsCore.cpp"
    "${OFX_SUPPORT_LIBRARY_DIR}/ofxsImageEffect.cpp"
    "${OFX_SUPPORT_LIBRARY_DIR}/ofxsInteract.cpp"
    "${OFX_SUPPORT_LIBRARY_DIR}/ofxsLog.cpp"
    "${OFX_SUPPORT_LIBRARY_DIR}/ofxsMultiThread.cpp"
    "${OFX_SUPPORT_LIBRARY_DIR}/ofxsParams.cpp"
    "${OFX_SUPPORT_LIBRARY_DIR}/ofxsProperty.cpp"
    "${OFX_SUPPORT_LIBRARY_DIR}/ofxsPropertyValidation.cpp"
)

set(TEMPORAL_SHADER_DIRECTORY "${CMAKE_BINARY_DIR}/TemporalShaders")
add_custom_command(
    OUTPUT "${TEMPORAL_SHADER_DIRECTORY}/Temporalmain.h" "${TEMPORAL_SHADER_DIRECTORY}/Temporalreduce.h"
    COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/Compile-TemporalShaders.ps1"
        -Source "${CMAKE_CURRENT_SOURCE_DIR}/src/TemporalShader.h"
        -OutputDirectory "${TEMPORAL_SHADER_DIRECTORY}"
        -FxcPath "${FXC_PATH}"
    DEPENDS src/TemporalShader.h scripts/Compile-TemporalShaders.ps1 VERBATIM)
add_custom_target(CompileTemporalShaders DEPENDS
    "${TEMPORAL_SHADER_DIRECTORY}/Temporalmain.h"
    "${TEMPORAL_SHADER_DIRECTORY}/Temporalreduce.h")

set(NEURAL_SHADER_DIRECTORY "${CMAKE_BINARY_DIR}/NeuralShaders")
set(NEURAL_SHADER_HEADERS
    "${NEURAL_SHADER_DIRECTORY}/Neural_EncodeHostToProxy.h"
    "${NEURAL_SHADER_DIRECTORY}/Neural_DownsampleColorVertical.h"
    "${NEURAL_SHADER_DIRECTORY}/Neural_DownsampleColorHorizontal.h"
    "${NEURAL_SHADER_DIRECTORY}/Neural_DownsampleGuidance.h"
    "${NEURAL_SHADER_DIRECTORY}/Neural_PrepareResidual.h"
    "${NEURAL_SHADER_DIRECTORY}/Neural_UpsampleResidualHorizontal.h"
    "${NEURAL_SHADER_DIRECTORY}/Neural_CompositeToHostVertical.h"
    "${NEURAL_SHADER_DIRECTORY}/Neural_ApplyOutputView.h"
    "${NEURAL_SHADER_DIRECTORY}/Neural_HashBufferReduce.h"
    "${NEURAL_SHADER_DIRECTORY}/Neural_PackProxyToLinearRgba8.h"
    "${NEURAL_SHADER_DIRECTORY}/Neural_DensifyNvofToMotion.h"
    "${NEURAL_SHADER_DIRECTORY}/Neural_CopyMotionTexToBuffer.h"
    "${NEURAL_SHADER_DIRECTORY}/Neural_PrepareTemporalInput.h"
)
add_custom_command(
    OUTPUT ${NEURAL_SHADER_HEADERS}
    COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/Compile-NeuralShaders.ps1"
        -Source "${CMAKE_CURRENT_SOURCE_DIR}/src/NeuralShaders.hlsl"
        -OutputDirectory "${NEURAL_SHADER_DIRECTORY}"
        -FxcPath "${FXC_PATH}"
    DEPENDS src/NeuralShaders.hlsl scripts/Compile-NeuralShaders.ps1 VERBATIM)
add_custom_target(CompileNeuralShaders DEPENDS ${NEURAL_SHADER_HEADERS})

set(RUNTIME_CORE_SOURCES
    src/ColorPipeline.cpp
    src/GpuResourcePool.cpp
    src/NeuralGpuPipeline.cpp
    src/Feature18Runtime.cpp
    src/Feature18Runtime.h
    src/Feature18Parameters.h
)

configure_file(src/ResolveDlss5Version.rc.in "${CMAKE_CURRENT_BINARY_DIR}/ResolveDlss5Version.rc" @ONLY)
add_library(ResolveDlss5 MODULE
    "${CMAKE_CURRENT_BINARY_DIR}/ResolveDlss5Version.rc"
    ${RUNTIME_CORE_SOURCES}
    src/CudaD3D12Bridge.cpp
    src/TimelineProcessor.cpp
    src/AntiFlicker.cpp
    src/FrameGuidanceCache.cpp
    src/TemporalGpu.cpp
    src/ResolveDlss5Plugin.cpp
    src/ResolveDlss5Plugin.h
    ${OFX_SUPPORT_SOURCES}
)
add_dependencies(ResolveDlss5 CompileTemporalShaders CompileNeuralShaders)
target_include_directories(ResolveDlss5 PRIVATE
    "${TEMPORAL_SHADER_DIRECTORY}"
    "${NEURAL_SHADER_DIRECTORY}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${OFX_INCLUDE_DIR}"
    "${OFX_SUPPORT_INCLUDE_DIR}"
    "${DLSS_SDK_ROOT}/include"
)
target_compile_definitions(ResolveDlss5 PRIVATE
    RESOLVE_DLSS5_VERSION="${PROJECT_VERSION}"
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS
)
if(MSVC)
    target_compile_options(ResolveDlss5 PRIVATE /W4 /permissive- /EHsc /utf-8)
endif()
target_link_libraries(ResolveDlss5 PRIVATE
    ResolveOpticalFlow
    CUDA::cuda_driver
    d3d12
    dxgi
    version
    d3dcompiler
    "${DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib"
)
set_target_properties(ResolveDlss5 PROPERTIES
    PREFIX ""
    SUFFIX ".ofx"
    OUTPUT_NAME "ResolveDlss5"
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
)

set(BUNDLE_ROOT "${CMAKE_BINARY_DIR}/bundle/ResolveDlss5.ofx.bundle")
set(BUNDLE_BINARY_DIR "${BUNDLE_ROOT}/Contents/Win64")
set(BUNDLE_RUNTIME_DIR "${BUNDLE_BINARY_DIR}/runtime")

add_custom_command(TARGET ResolveDlss5 POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${BUNDLE_BINARY_DIR}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${BUNDLE_RUNTIME_DIR}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "$<TARGET_FILE:ResolveDlss5>"
            "${BUNDLE_BINARY_DIR}/ResolveDlss5.ofx"
    VERBATIM
)

if(EXISTS "${DLSSNR_RUNTIME_DLL}")
    add_custom_command(TARGET ResolveDlss5 POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${DLSSNR_RUNTIME_DLL}"
                "${BUNDLE_RUNTIME_DIR}/nvngx_dlssnr.dll"
        COMMAND "${CMAKE_COMMAND}"
                -DPLUGIN_FILE=${BUNDLE_BINARY_DIR}/ResolveDlss5.ofx
                -DRUNTIME_DLL=${BUNDLE_RUNTIME_DIR}/nvngx_dlssnr.dll
                -DOUTPUT_FILE=${BUNDLE_BINARY_DIR}/manifest.sha256
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateManifest.cmake"
        VERBATIM
    )
else()
    message(WARNING
        "DLSSNR runtime was not found and will not be packaged. "
        "Set DLSSNR_RUNTIME_DLL only when producing an authorized local/release bundle.")
endif()

enable_testing()

# Helper to copy runtime DLL next to test executables
function(copy_runtime_for_target tgt)
    if(EXISTS "${DLSSNR_RUNTIME_DLL}")
        add_custom_command(TARGET ${tgt} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:${tgt}>/runtime"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${DLSSNR_RUNTIME_DLL}"
                    "$<TARGET_FILE_DIR:${tgt}>/runtime/nvngx_dlssnr.dll"
            VERBATIM
        )
    endif()
endfunction()

# 1. Core unit tests
add_executable(ResolveDlss5CoreTests
    tests/CoreTests.cpp
    tests/ParallelColorTests.cpp
    src/ColorPipeline.cpp
    src/FrameGuidanceCache.cpp
    src/TimelineProcessor.cpp
)
target_include_directories(ResolveDlss5CoreTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(ResolveDlss5CoreTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    target_compile_options(ResolveDlss5CoreTests PRIVATE /W4 /permissive- /utf-8)
endif()
add_test(NAME ResolveDlss5.Core COMMAND ResolveDlss5CoreTests)

# 2. Temporal anti-flicker CPU & GPU tests
add_executable(ResolveDlss5TemporalTests
    tests/TemporalTests.cpp
    src/AntiFlicker.cpp
    src/FrameGuidanceCache.cpp
    src/TemporalGpu.cpp
    src/GpuResourcePool.cpp
    src/ColorPipeline.cpp
)
add_dependencies(ResolveDlss5TemporalTests CompileTemporalShaders)
target_include_directories(ResolveDlss5TemporalTests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${TEMPORAL_SHADER_DIRECTORY}")
target_compile_definitions(ResolveDlss5TemporalTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
    target_compile_options(ResolveDlss5TemporalTests PRIVATE /W4 /permissive- /utf-8)
endif()
target_link_libraries(ResolveDlss5TemporalTests PRIVATE d3d12 dxgi d3dcompiler)
add_test(NAME ResolveDlss5.AntiFlicker COMMAND ResolveDlss5TemporalTests)
add_test(NAME ResolveDlss5.AntiFlickerGpu COMMAND ResolveDlss5TemporalTests --gpu)
set_tests_properties(ResolveDlss5.AntiFlickerGpu PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)

# 3. Feature 18 Runtime Smoke
if(RESOLVE_DLSS5_BUILD_SMOKE_TEST)
    add_executable(ResolveDlss5RuntimeSmoke tests/RuntimeSmoke.cpp ${RUNTIME_CORE_SOURCES})
    add_dependencies(ResolveDlss5RuntimeSmoke CompileNeuralShaders)
    target_include_directories(ResolveDlss5RuntimeSmoke PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${NEURAL_SHADER_DIRECTORY}"
        "${DLSS_SDK_ROOT}/include")
    target_compile_definitions(ResolveDlss5RuntimeSmoke PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    if(MSVC)
        target_compile_options(ResolveDlss5RuntimeSmoke PRIVATE /W4 /permissive- /EHsc /utf-8)
    endif()
    target_link_libraries(ResolveDlss5RuntimeSmoke PRIVATE ResolveOpticalFlow d3d12 dxgi version "${DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib")
    set_target_properties(ResolveDlss5RuntimeSmoke PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    copy_runtime_for_target(ResolveDlss5RuntimeSmoke)
    add_test(NAME ResolveDlss5.Feature18RuntimeSmoke COMMAND ResolveDlss5RuntimeSmoke)
    set_tests_properties(ResolveDlss5.Feature18RuntimeSmoke PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)
endif()

# 4. Timeline Smoke
add_executable(ResolveDlss5TimelineSmoke tests/TimelineSmoke.cpp src/FrameGuidanceCache.cpp src/TimelineProcessor.cpp ${RUNTIME_CORE_SOURCES})
add_dependencies(ResolveDlss5TimelineSmoke CompileNeuralShaders)
target_include_directories(ResolveDlss5TimelineSmoke PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${NEURAL_SHADER_DIRECTORY}"
    "${DLSS_SDK_ROOT}/include")
target_compile_definitions(ResolveDlss5TimelineSmoke PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_link_libraries(ResolveDlss5TimelineSmoke PRIVATE ResolveOpticalFlow d3d12 dxgi version "${DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib")
set_target_properties(ResolveDlss5TimelineSmoke PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
copy_runtime_for_target(ResolveDlss5TimelineSmoke)
add_test(NAME ResolveDlss5.TimelineRuntimeSmoke COMMAND ResolveDlss5TimelineSmoke)
set_tests_properties(ResolveDlss5.TimelineRuntimeSmoke PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)

# 5. GPU Contracts (includes GPU vs CPU parity, Scale, Presets, Pass Cache, CUDA-D3D12 Bridge, Laminar + GPU AF)
add_executable(ResolveDlss5GpuContracts tests/GpuContracts.cpp src/CudaD3D12Bridge.cpp src/TemporalGpu.cpp ${RUNTIME_CORE_SOURCES})
add_dependencies(ResolveDlss5GpuContracts CompileNeuralShaders CompileTemporalShaders)
target_include_directories(ResolveDlss5GpuContracts PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${NEURAL_SHADER_DIRECTORY}"
    "${TEMPORAL_SHADER_DIRECTORY}"
    "${DLSS_SDK_ROOT}/include")
target_compile_definitions(ResolveDlss5GpuContracts PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_link_libraries(ResolveDlss5GpuContracts PRIVATE ResolveOpticalFlow CUDA::cuda_driver d3d12 dxgi d3dcompiler version "${DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib")
set_target_properties(ResolveDlss5GpuContracts PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
copy_runtime_for_target(ResolveDlss5GpuContracts)
add_test(NAME ResolveDlss5.GpuContracts COMMAND ResolveDlss5GpuContracts)
set_tests_properties(ResolveDlss5.GpuContracts PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)

# 6. Optical Flow Smoke
add_executable(ResolveDlss5OpticalFlowSmoke tests/OpticalFlowSmoke.cpp src/FrameGuidanceCache.cpp src/TimelineProcessor.cpp ${RUNTIME_CORE_SOURCES})
add_dependencies(ResolveDlss5OpticalFlowSmoke CompileNeuralShaders)
target_include_directories(ResolveDlss5OpticalFlowSmoke PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${NEURAL_SHADER_DIRECTORY}"
    "${DLSS_SDK_ROOT}/include")
target_compile_definitions(ResolveDlss5OpticalFlowSmoke PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_compile_options(ResolveDlss5OpticalFlowSmoke PRIVATE /utf-8 /EHsc)
target_link_libraries(ResolveDlss5OpticalFlowSmoke PRIVATE ResolveOpticalFlow version "${DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib")
set_target_properties(ResolveDlss5OpticalFlowSmoke PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
copy_runtime_for_target(ResolveDlss5OpticalFlowSmoke)
add_test(NAME ResolveDlss5.OpticalFlow COMMAND ResolveDlss5OpticalFlowSmoke)
set_tests_properties(ResolveDlss5.OpticalFlow PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)

# 7. OFX Harness & Fusion Contracts
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(RESOLVE_DLSS5_EVIDENCE_SUBDIR "v${PROJECT_VERSION}-fusion" CACHE STRING "Local validation evidence folder")
add_test(NAME ResolveDlss5.OfxHarness COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/OfxHarness.py"
    --plugin "$<TARGET_FILE:ResolveDlss5>" --sdk "${OFX_INCLUDE_DIR}"
    --output "${CMAKE_CURRENT_SOURCE_DIR}/tests/results/${RESOLVE_DLSS5_EVIDENCE_SUBDIR}/ofx-harness.json")
set_tests_properties(ResolveDlss5.OfxHarness PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)
add_test(NAME ResolveDlss5.FusionContracts COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/FusionContracts.py"
    --plugin "$<TARGET_FILE:ResolveDlss5>" --sdk "${OFX_INCLUDE_DIR}"
    --output "${CMAKE_CURRENT_SOURCE_DIR}/tests/results/${RESOLVE_DLSS5_EVIDENCE_SUBDIR}/fusion-contracts.json")
set_tests_properties(ResolveDlss5.FusionContracts PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)

# 8. Performance Probe (diagnostic CLI, excluded from CTest)
add_executable(ResolveDlss5PerformanceProbe tests/PerformanceProbe.cpp src/CudaD3D12Bridge.cpp ${RUNTIME_CORE_SOURCES})
add_dependencies(ResolveDlss5PerformanceProbe CompileNeuralShaders)
target_include_directories(ResolveDlss5PerformanceProbe PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${NEURAL_SHADER_DIRECTORY}"
    "${DLSS_SDK_ROOT}/include")
target_compile_definitions(ResolveDlss5PerformanceProbe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_compile_options(ResolveDlss5PerformanceProbe PRIVATE /utf-8 /EHsc)
target_link_libraries(ResolveDlss5PerformanceProbe PRIVATE ResolveOpticalFlow CUDA::cuda_driver d3d12 dxgi version "${DLSS_SDK_ROOT}/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib")
set_target_properties(ResolveDlss5PerformanceProbe PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
copy_runtime_for_target(ResolveDlss5PerformanceProbe)
