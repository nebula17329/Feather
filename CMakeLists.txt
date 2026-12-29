cmake_minimum_required(VERSION 3.29)

# Set the Apple toolchain before CMake tests the compilers and creates the mod.
if(GEODE_TARGET_PLATFORM STREQUAL "Android64" OR GEODE_TARGET_PLATFORM STREQUAL "Android32")
    set(feather_android ON)
elseif(GEODE_TARGET_PLATFORM STREQUAL "iOS" OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(GEODE_TARGET_PLATFORM iOS)
    set(CMAKE_SYSTEM_NAME iOS)
    set(CMAKE_OSX_ARCHITECTURES arm64)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0")
elseif(GEODE_TARGET_PLATFORM STREQUAL "MacOS" OR CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
    set(GEODE_TARGET_PLATFORM MacOS)
    if(NOT CMAKE_OSX_ARCHITECTURES)
        set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64")
    endif()
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0")
endif()

project(GDOpti VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

if(WIN32)
    if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
        message(FATAL_ERROR "GD Opti targets Windows x64")
    endif()
    enable_language(ASM)
elseif(GEODE_TARGET_PLATFORM STREQUAL "iOS")
    set(apple_probe src/ios/IosHardwareProbe.mm)
    set(metal_sdk iphoneos)
    set(metal_standard ios-metal2.3)
    set(metal_output ios-resources)
elseif(GEODE_TARGET_PLATFORM STREQUAL "MacOS")
    set(apple_probe src/macos/MacHardwareProbe.mm)
    set(metal_sdk macosx)
    set(metal_standard macos-metal2.3)
    set(metal_output macos-resources)
elseif(feather_android)
    if(NOT ANDROID OR
       (GEODE_TARGET_PLATFORM STREQUAL "Android64" AND NOT ANDROID_ABI STREQUAL "arm64-v8a") OR
       (GEODE_TARGET_PLATFORM STREQUAL "Android32" AND NOT ANDROID_ABI STREQUAL "armeabi-v7a"))
        message(FATAL_ERROR "Select the matching Android ARM ABI and NDK toolchain")
    endif()
else()
    message(FATAL_ERROR "GD Opti supports Windows x64, iOS, macOS and Android")
endif()

if(NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "Set GEODE_SDK to the Geode v6.0.0 SDK checkout")
endif()

find_package(Git REQUIRED)
execute_process(
    COMMAND "${GIT_EXECUTABLE}" -C "$ENV{GEODE_SDK}" rev-parse HEAD
    OUTPUT_VARIABLE geode_revision
    OUTPUT_STRIP_TRAILING_WHITESPACE
    COMMAND_ERROR_IS_FATAL ANY
)
if(NOT geode_revision STREQUAL "fcbf84c15a18924df29c01636d46450f935c220c")
    message(FATAL_ERROR "GD Opti requires the Geode v6.0.0 SDK checkout")
endif()

if(NOT GEODE_BINDINGS_REPO_PATH AND DEFINED ENV{GEODE_BINDINGS_REPO_PATH})
    set(GEODE_BINDINGS_REPO_PATH "$ENV{GEODE_BINDINGS_REPO_PATH}")
endif()
if(NOT GEODE_BINDINGS_REPO_PATH)
    message(FATAL_ERROR "Set GEODE_BINDINGS_REPO_PATH to bindings commit 42c3eed; see README.md")
endif()
execute_process(
    COMMAND "${GIT_EXECUTABLE}" -C "${GEODE_BINDINGS_REPO_PATH}" rev-parse HEAD
    OUTPUT_VARIABLE bindings_revision
    OUTPUT_STRIP_TRAILING_WHITESPACE
    COMMAND_ERROR_IS_FATAL ANY
)
if(NOT bindings_revision STREQUAL "42c3eed43010fa531e9bc5d0aca6f3c3c4f49608")
    message(FATAL_ERROR "GD Opti requires bindings commit 42c3eed")
endif()

add_library(GDOpti SHARED)
if(WIN32)
    # Preserve the original link order, including Geode hook registration.
    target_sources(GDOpti PRIVATE
        src/AreaOptimization.cpp
        src/AreaTintOptimization.cpp
        src/Benchmark.cpp
        src/EditorLevelCodec.cpp
        src/EditorProfile.cpp
        src/EditorSerialization.cpp
        src/EditorViewport.cpp
        src/EndLevelBadge.cpp
        src/FrameExtrapolation.cpp
        src/GraphicsSettings.cpp
        src/HitboxOptimization.cpp
        src/LevelLoadOptimization.cpp
        src/LevelLoadHooks.S
        src/LevelQoL.cpp
        src/LifecycleProfile.cpp
        src/LoadProfile.cpp
        src/MiniStatsHud.cpp
        src/MovementOptimization.cpp
        src/Profiler.cpp
        src/RotationOptimization.cpp
        src/RotationTransform.S
        src/SavePipeline.cpp
        src/ScaleOptimization.cpp
        src/ScaleTransform.S
        src/TriggerOverrides.cpp
        src/VisibilityOptimization.cpp
        src/VisibilityOptimization.S
        src/VisualCheck.cpp
        src/gpu/AutoTuning.cpp
        src/gpu/AutoCalibration.cpp
        src/gpu/ParticleSimOptimization.cpp
        src/gpu/DirtyRedraw.cpp
        src/gpu/GpuConsolidatedAdditive.cpp
        src/gpu/GpuOverdrawPass.cpp
        src/gpu/TextureAlphaAnalysis.cpp
        src/gpu/GLFunctions.cpp
        src/gpu/GL43ComputeBackend.cpp
        src/gpu/GpuFrameDraw.cpp
        src/gpu/GpuPipelineProbe.cpp
        src/gpu/GpuReplayHooks.cpp
        src/gpu/GpuShaders.cpp
        src/gpu/GpuStaticRenderer.cpp
        src/gpu/GpuStaticRendererInit.cpp
        src/gpu/GroupTransformTracker.cpp
        src/gpu/LivePixelDiff.cpp
        src/gpu/OverdrawHeatmap.cpp
        src/gpu/ParticleBatch.cpp
        src/gpu/ParticleDrawBarriers.cpp
        src/gpu/PotatoShader.cpp
        src/gpu/ClassifierStages.cpp
        src/gpu/SpriteClassifier.cpp
        src/gpu/SpriteClassifierInternal.hpp
        src/gpu/SpriteClassifierGeometry.cpp
        src/gpu/SpriteClassifierEffects.cpp
        src/gpu/SpriteClassifierEmission.cpp
        src/gpu/SpriteClassifierRetention.cpp
        src/gpu/SpritePacker.cpp
        src/gpu/TriggerGraph.cpp
        src/gpu/EffectStudio.cpp
        src/gpu/VisualFilters.cpp
    )
else()
    if(feather_android)
        target_sources(GDOpti PRIVATE
            src/android/AndroidGles.cpp
            src/android/AndroidHardwareProbe.cpp
            src/android/Gles31ComputeBackend.cpp
        )
    else()
        enable_language(OBJCXX)
        set_target_properties(GDOpti PROPERTIES OBJCXX_STANDARD 23 OBJCXX_STANDARD_REQUIRED ON OBJCXX_EXTENSIONS OFF)
        target_sources(GDOpti PRIVATE src/ios/MetalComputeBackend.mm ${apple_probe})
        set_source_files_properties(${apple_probe} src/ios/MetalComputeBackend.mm PROPERTIES
            COMPILE_OPTIONS "-fobjc-arc"
            SKIP_PRECOMPILE_HEADERS ON
        )
    endif()
    target_sources(GDOpti PRIVATE
        src/EndLevelBadge.cpp
        src/FrameExtrapolation.cpp
        src/GraphicsSettings.cpp
        src/LevelQoL.cpp
        src/MiniStatsHud.cpp
        src/SavePipeline.cpp
        src/TriggerOverrides.cpp
        src/gpu/PotatoShader.cpp
        src/gpu/EffectStudio.cpp
        src/gpu/VisualFilters.cpp
        src/gpu/AutoTuning.cpp
        src/gpu/ClassifierStages.cpp
        src/gpu/GroupTransformTracker.cpp
        src/gpu/TriggerGraph.cpp
        src/gpu/SpriteClassifier.cpp
        src/gpu/SpriteClassifierEffects.cpp
        src/gpu/SpriteClassifierEmission.cpp
        src/gpu/SpriteClassifierGeometry.cpp
        src/gpu/SpriteClassifierRetention.cpp
        src/gpu/SpritePacker.cpp
        src/gpu/GpuStaticRenderer.cpp
        src/gpu/GpuStaticRendererInit.cpp
        src/gpu/GpuFrameDraw.cpp
        src/gpu/GpuShaders.cpp
        src/gpu/GpuReplayHooks.cpp
        src/gpu/GpuPipelineProbe.cpp
        src/gpu/ParticleBatch.cpp
        src/ios/IosPlatformStubs.cpp
    )
endif()
target_sources(GDOpti PRIVATE src/UpdateChecker.cpp)
set_target_properties(GDOpti PROPERTIES CXX_SCAN_FOR_MODULES OFF)
add_subdirectory("$ENV{GEODE_SDK}" "${CMAKE_CURRENT_BINARY_DIR}/geode")
CPMAddPackage(
    NAME libdeflate
    GITHUB_REPOSITORY ebiggers/libdeflate
    GIT_TAG c8c56a20f8f621e6a966b716b31f1dedab6a41e3
    OPTIONS "LIBDEFLATE_BUILD_SHARED_LIB OFF" "LIBDEFLATE_BUILD_GZIP OFF"
)
# The CLI expands resources relative to the source tree. Stage only the current
# SDK's library, including on incremental builds after switching platforms.
set(metal_stage "${CMAKE_CURRENT_SOURCE_DIR}/build/metal-resources")
if(WIN32 OR feather_android)
    if(feather_android)
        target_link_libraries(GDOpti libdeflate::libdeflate_static EGL GLESv2 log)
    else()
        target_link_libraries(GDOpti libdeflate::libdeflate_static bcrypt)
    endif()
    add_custom_target(feather_resources
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${metal_stage}/feather.metallib" VERBATIM)
    add_dependencies(GDOpti feather_resources)
else()
    set(metal_dir "${CMAKE_CURRENT_BINARY_DIR}/${metal_output}")
    set(metal_src "${CMAKE_CURRENT_SOURCE_DIR}/src/ios/shaders/Replay.metal")
    add_custom_command(OUTPUT "${metal_dir}/feather.metallib"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${metal_dir}"
        COMMAND xcrun -sdk ${metal_sdk} metal -std=${metal_standard} -fno-fast-math -ffp-contract=off
                -c "${metal_src}" -o "${CMAKE_CURRENT_BINARY_DIR}/feather.air"
        COMMAND xcrun -sdk ${metal_sdk} metallib "${CMAKE_CURRENT_BINARY_DIR}/feather.air"
                -o "${metal_dir}/feather.metallib"
        DEPENDS "${metal_src}" VERBATIM)
    add_custom_target(feather_metallib
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${metal_stage}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${metal_dir}/feather.metallib" "${metal_stage}/feather.metallib"
        DEPENDS "${metal_dir}/feather.metallib" VERBATIM)
    add_dependencies(GDOpti feather_metallib)
    target_link_libraries(GDOpti libdeflate::libdeflate_static "-framework Metal" "-framework QuartzCore")
endif()
if(GEODE_TARGET_PLATFORM STREQUAL "MacOS")
    target_link_libraries(GDOpti "-framework CoreGraphics")
elseif(GEODE_TARGET_PLATFORM STREQUAL "iOS")
    add_custom_command(TARGET GDOpti POST_BUILD
        COMMAND codesign -s - --force "$<TARGET_FILE:GDOpti>"
        COMMENT "Ad-hoc signing $<TARGET_FILE_NAME:GDOpti> for iOS"
    )
endif()
setup_geode_mod(GDOpti DONT_INSTALL EXTERNALS "geode.node-ids:1.25.1")
