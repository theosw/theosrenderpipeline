cmake_minimum_required(VERSION 3.21)

project(
	TheosRenderPipeline
	VERSION 0.8.2
	LANGUAGES C CXX
)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

add_compile_definitions(SKYRIM)

add_library("${PROJECT_NAME}" SHARED)
include(cmake/ReleaseMetadata.cmake)

target_compile_features("${PROJECT_NAME}" PRIVATE cxx_std_23)

set_property(GLOBAL PROPERTY USE_FOLDERS ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_DEBUG OFF)
# The renderer was created above, before the CMake default was set. Apply
# these properties to it explicitly so Release objects participate in LTCG.
set_target_properties(${PROJECT_NAME} PROPERTIES
    INTERPROCEDURAL_OPTIMIZATION ON
    INTERPROCEDURAL_OPTIMIZATION_DEBUG OFF)
set(BUILD_TESTS OFF)
set(SKSE_SUPPORT_XBYAK ON CACHE BOOL "" FORCE)

function(arp_configure_plugin_target target)
    if(CMAKE_GENERATOR MATCHES "Visual Studio")
        target_compile_options(${target} PRIVATE /MP /W4 /permissive- /Zc:__cplusplus /utf-8)
        target_link_options(${target} PRIVATE
            "$<$<CONFIG:DEBUG>:/INCREMENTAL;/OPT:NOREF;/OPT:NOICF>"
            "$<$<CONFIG:RELEASE>:/LTCG;/INCREMENTAL:NO;/OPT:REF;/OPT:ICF;/DEBUG:FULL>")
    endif()
endfunction()

include(cmake/Detours.cmake)
include(cmake/BaselineSources.cmake)
target_sources(${PROJECT_NAME} PRIVATE ${ARP_BASELINE_SOURCES})

option(TRP_ENABLE_PASCAL_RESEARCH "Enable opt-in GTX 10 NR research diagnostics (never for release packages)" OFF)
if(TRP_ENABLE_PASCAL_RESEARCH)
    target_compile_definitions(TheosRenderPipeline PRIVATE TRP_ENABLE_PASCAL_RESEARCH)
endif()
option(TRP_ENABLE_NEURAL_RENDERING "Include Neural Rendering integration and controls" ON)
set(TRP_ANR_CORE_SOURCES
    src/FrameGen/AnrSceneSignature.cpp
    src/FrameGen/AnrCompanionTransport.cpp
    src/FrameGen/AnrAsyncStats.cpp
    src/FrameGen/AnrPresenter.cpp
    src/FrameGen/AnrAsyncPresenter.cpp
)
target_sources(${PROJECT_NAME} PRIVATE ${TRP_ANR_CORE_SOURCES} src/FrameGen/AnrHost.cpp)
set_source_files_properties(${TRP_ANR_CORE_SOURCES} PROPERTIES
    SKIP_PRECOMPILE_HEADERS ON
    COMPILE_DEFINITIONS "UNICODE;_UNICODE;WIN32_LEAN_AND_MEAN;NOMINMAX")
target_link_libraries(${PROJECT_NAME} PRIVATE bcrypt)
option(TRP_ENABLE_OPTIONAL_FEATURES "Include optional Ada/Ampere/Turing MFG compatibility" ON)
set(TRP_DLSSG_PASCAL OFF)
if(TRP_ENABLE_OPTIONAL_FEATURES AND TRP_ENABLE_NEURAL_RENDERING)
    set(TRP_DLSSG_PASCAL ON)
    target_compile_definitions(TheosRenderPipeline PRIVATE TRP_DLSSG_PASCAL)
    target_sources(TheosRenderPipeline PRIVATE src/FrameGen/DlssgPascal.cpp src/FrameGen/DlssgPascalCompose.cpp
        src/FrameGen/NgxModulePathHook.cpp)
    target_link_libraries(TheosRenderPipeline PRIVATE gdi32)
endif()
option(TRP_BUILD_XEFG_TENSOR_HELPER "Build the optional XeFG helper from separately supplied dependencies" OFF)
if(TRP_BUILD_XEFG_TENSOR_HELPER)
    if(NOT TRP_ENABLE_OPTIONAL_FEATURES)
        message(FATAL_ERROR "The optional XeFG tensor helper is a Universal component; build it standalone or with Universal")
    endif()
    add_subdirectory(src/FrameGen/XeFGExtension)
endif()
# Universal only: FSR 4 on GPUs AMD does not enable it for (exact-build, in-memory admission).
if(TRP_ENABLE_OPTIONAL_FEATURES)
    target_sources(TheosRenderPipeline PRIVATE src/FrameGen/FSR4Compatibility.cpp)
    target_compile_definitions(TheosRenderPipeline PRIVATE TRP_FSR4_FORCE_UNIVERSAL)
    target_link_libraries(TheosRenderPipeline PRIVATE wintrust crypt32)
endif()
if(TRP_ENABLE_NEURAL_RENDERING)
    target_sources(TheosRenderPipeline PRIVATE ${ARP_NEURAL_SOURCES})
    if(TRP_ENABLE_OPTIONAL_FEATURES)
        target_compile_definitions(TheosRenderPipeline PRIVATE TRP_VENDOR_NEUTRAL_NR)
        target_sources(TheosRenderPipeline PRIVATE src/FrameGen/VulkanNRHost.cpp src/FrameGen/HipProbeExport.cpp)
    else()
        target_sources(TheosRenderPipeline PRIVATE src/FrameGen/VulkanNRHostDisabled.cpp)
    endif()
    if(TRP_ENABLE_OPTIONAL_FEATURES OR TRP_ENABLE_PASCAL_RESEARCH)
        if(NOT TRP_ENABLE_OPTIONAL_FEATURES)
            target_compile_definitions(TheosRenderPipeline PRIVATE TRP_STANDARD_RESEARCH)
        endif()
        target_sources(TheosRenderPipeline PRIVATE src/FrameGen/NeuralRuntimeKernels.cpp)
    else()
        target_sources(TheosRenderPipeline PRIVATE src/FrameGen/NeuralRuntimeKernelsNative.cpp)
    endif()
    target_sources(TheosRenderPipeline PRIVATE src/FrameGen/NeuralRuntimeKernelPlan.cpp)
    include(cmake/NeuralShaders.cmake)
    trp_target_neural_shaders(TheosRenderPipeline)
else()
    target_compile_definitions(TheosRenderPipeline PRIVATE TRP_NO_NEURAL_RENDERING)
    target_sources(TheosRenderPipeline PRIVATE src/FrameGen/SourceDLSSGNeuralDisabled.cpp)
endif()
if(TRP_ENABLE_OPTIONAL_FEATURES)
    set(TRP_EDITION "Universal")
    # Runtime unlocks live in Universal; Standard ships the vendor runtimes unmodified.
    target_sources(TheosRenderPipeline PRIVATE src/FrameGen/SourceDLSSGMFG.cpp src/FrameGen/XeFGUnlock.cpp)
else()
    target_sources(TheosRenderPipeline PRIVATE src/FrameGen/SourceDLSSGMFGNative.cpp src/FrameGen/XeFGUnlockNative.cpp)
    set(TRP_EDITION "Standard")
endif()

# A source archive nested inside another checkout must not report its parent's revision.
execute_process(COMMAND git rev-parse --show-toplevel WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    OUTPUT_VARIABLE TRP_GIT_ROOT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
set(TRP_SOURCE_REVISION "source-archive")
if(TRP_GIT_ROOT STREQUAL PROJECT_SOURCE_DIR)
    execute_process(COMMAND git rev-parse --short=12 HEAD WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        OUTPUT_VARIABLE TRP_SOURCE_REVISION OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    execute_process(COMMAND git diff --quiet HEAD WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        RESULT_VARIABLE TRP_SOURCE_DIRTY ERROR_QUIET)
    if(TRP_SOURCE_DIRTY)
        string(APPEND TRP_SOURCE_REVISION "-modified")
    endif()
endif()

configure_file(
	${CMAKE_CURRENT_SOURCE_DIR}/cmake/Plugin.h.in
	${CMAKE_CURRENT_BINARY_DIR}/cmake/Plugin.h
	@ONLY
)

configure_file(
	${CMAKE_CURRENT_SOURCE_DIR}/cmake/Version.rc.in
	${CMAKE_CURRENT_BINARY_DIR}/cmake/Version.rc
	@ONLY
)

# The packaged defaults, embedded for legacy migration and saved-setting differences.
set(TRP_PACKAGED_DEFAULTS_FILE "${CMAKE_CURRENT_SOURCE_DIR}/package/SKSE/Plugins/TheosRenderPipeline.ini")
file(READ "${TRP_PACKAGED_DEFAULTS_FILE}" TRP_PACKAGED_DEFAULTS_INI)
if(TRP_PACKAGED_DEFAULTS_INI MATCHES "[)]TRPDEFAULTS")
	message(FATAL_ERROR "Packaged INI contains the raw-string delimiter")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${TRP_PACKAGED_DEFAULTS_FILE}")
configure_file(
	${CMAKE_CURRENT_SOURCE_DIR}/cmake/PackagedDefaults.h.in
	${CMAKE_CURRENT_BINARY_DIR}/cmake/PackagedDefaults.h
	@ONLY
)

set(TRP_OVERLAY_FONT "${CMAKE_CURRENT_SOURCE_DIR}/extern/Roboto/Roboto-Medium.ttf")
configure_file(
	${CMAKE_CURRENT_SOURCE_DIR}/cmake/Resources.rc.in
	${CMAKE_CURRENT_BINARY_DIR}/cmake/Resources.rc
	@ONLY
)
set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/cmake/Resources.rc PROPERTIES OBJECT_DEPENDS "${TRP_OVERLAY_FONT}")

target_sources(
	"${PROJECT_NAME}"
	PRIVATE
	${CMAKE_CURRENT_BINARY_DIR}/cmake/Plugin.h
	${CMAKE_CURRENT_BINARY_DIR}/cmake/Version.rc
	${CMAKE_CURRENT_BINARY_DIR}/cmake/Resources.rc
)

target_precompile_headers("${PROJECT_NAME}" PRIVATE include/PCH.h)

# Keep the adapter's Windows macro environment independent of the renderer PCH.
set_source_files_properties(compatibility/ImGuiCompat/ImGuiIntegration.cpp PROPERTIES
    SKIP_PRECOMPILE_HEADERS ON
    COMPILE_DEFINITIONS "UNICODE;_UNICODE;WIN32_LEAN_AND_MEAN;NOMINMAX")

if(CMAKE_GENERATOR MATCHES "Visual Studio")
	add_compile_definitions(_UNICODE)
	target_compile_definitions(${PROJECT_NAME} PRIVATE "$<$<CONFIG:DEBUG>:DEBUG>")

	arp_configure_plugin_target("${PROJECT_NAME}")
	target_compile_options("${PROJECT_NAME}" PRIVATE /arch:AVX)

endif()

# Dependency paths can be supplied directly or placed under .dependencies/.
set(
	TRP_COMMONLIBSSE_NG_DIR
	"${CMAKE_CURRENT_SOURCE_DIR}/.dependencies/CommonLibSSE-NG"
	CACHE PATH
	"Path to a CommonLibSSE-NG checkout"
)

if(NOT EXISTS "${TRP_COMMONLIBSSE_NG_DIR}/CMakeLists.txt")
	message(
		FATAL_ERROR
		"CommonLibSSE-NG was not found at '${TRP_COMMONLIBSSE_NG_DIR}'. "
		"See README.md or set TRP_COMMONLIBSSE_NG_DIR."
	)
endif()

add_subdirectory("${TRP_COMMONLIBSSE_NG_DIR}" CommonLibSSE EXCLUDE_FROM_ALL)
include(cmake/D3D11EntryObservers.cmake)
get_directory_property(TRP_COMMONLIB_VERSION DIRECTORY "${TRP_COMMONLIBSSE_NG_DIR}" DEFINITION PROJECT_VERSION)
if(NOT TRP_COMMONLIB_VERSION VERSION_EQUAL "8.1.0")
    message(FATAL_ERROR "This runtime port requires CommonLibSSE-NG 8.1.0; see README.md for the pinned revision.")
endif()

if(ENABLE_SKYRIM_VR OR NOT ENABLE_SKYRIM_SE OR NOT ENABLE_SKYRIM_AE)
    message(FATAL_ERROR "Enable both Skyrim SE and AE, with VR disabled, for the universal 1.5.97/1.6.640/1.6.1170/1.7.104 build.")
endif()

find_package(spdlog CONFIG REQUIRED)
find_package(imgui CONFIG REQUIRED)

set(
	TRP_NGX_SDK_DIR
	"${CMAKE_CURRENT_SOURCE_DIR}/.dependencies/Streamline/external/ngx-sdk"
	CACHE PATH
	"Path to the NVIDIA NGX SDK root containing include/nvsdk_ngx.h"
)

if(NOT EXISTS "${TRP_NGX_SDK_DIR}/include/nvsdk_ngx.h")
	message(
		FATAL_ERROR
		"NGX SDK headers were not found under '${TRP_NGX_SDK_DIR}/include'. "
		"Install the NGX SDK or configure with -D TRP_NGX_SDK_DIR=<path>."
	)
endif()

if(TRP_ENABLE_OPTIONAL_FEATURES)
    # Canonical in theosw/dlssg-turing and vendored with git subtree; change it
    # there, then pull. tools/check_dlssg_turing.py verifies the vendored tree.
    set(DLSSG_TURING_BUILD_TESTS "${TRP_BUILD_COMPATIBILITY_TESTS}")
    add_subdirectory(extern/dlssg-turing)
    target_link_libraries(TheosRenderPipeline PRIVATE dlssg_turing::compat)
endif()

set(TRP_DEFAULT_NGX_LIB_DIR "${TRP_NGX_SDK_DIR}/lib/Windows_x86_64")
if(NOT EXISTS "${TRP_DEFAULT_NGX_LIB_DIR}/nvsdk_ngx_d.lib")
	set(TRP_DEFAULT_NGX_LIB_DIR "${TRP_NGX_SDK_DIR}/lib/x64")
endif()

set(
	TRP_NGX_LIB
	"${TRP_DEFAULT_NGX_LIB_DIR}/nvsdk_ngx_d.lib"
	CACHE FILEPATH
	"Path to the NGX dynamic import library, usually nvsdk_ngx_d.lib for /MD builds"
)

if(NOT EXISTS "${TRP_NGX_LIB}")
	message(
		FATAL_ERROR
		"NGX import library was not found at '${TRP_NGX_LIB}'. "
		"Configure with -D TRP_NGX_LIB=<path-to-nvsdk_ngx_d.lib>."
	)
endif()

set(TRP_STREAMLINE_INCLUDE_DIR "${TRP_NGX_SDK_DIR}/../../include" CACHE PATH
	"Path to Streamline 2.11.1 public headers")
if(NOT EXISTS "${TRP_STREAMLINE_INCLUDE_DIR}/sl_core_api.h")
	message(FATAL_ERROR "Set TRP_STREAMLINE_INCLUDE_DIR to the Streamline 2.11.1 include directory")
endif()

target_include_directories(${PROJECT_NAME} PRIVATE "${TRP_STREAMLINE_INCLUDE_DIR}")
set(TRP_XEFG_SDK_DIR "${PROJECT_SOURCE_DIR}/.dependencies/xess" CACHE PATH "Intel XeFG 1.3 / XeLL 1.3 SDK")
if(NOT EXISTS "${TRP_XEFG_SDK_DIR}/inc/xess_fg/xefg_swapchain_d3d12.h" OR
   NOT EXISTS "${TRP_XEFG_SDK_DIR}/inc/xess/xess_d3d12.h")
    message(FATAL_ERROR "Set TRP_XEFG_SDK_DIR to the pinned Intel XeSS SDK with SR, XeFG 1.3 and XeLL 1.3 headers")
endif()
target_include_directories(${PROJECT_NAME} PRIVATE "${TRP_XEFG_SDK_DIR}/inc")
set_source_files_properties(src/FrameGen/XeFGPresenter.cpp src/FrameGen/XeFGTensorRuntime.cpp src/FrameGen/XeFGUnlock.cpp src/FrameGen/XeFGUnlockNative.cpp src/FrameGen/XeSSUpscaler.cpp src/FrameGen/FSRUpscaler.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON COMPILE_DEFINITIONS "UNICODE;_UNICODE;WIN32_LEAN_AND_MEAN;NOMINMAX")
set_source_files_properties(src/FrameGen/NeuralRuntimeKernels.cpp src/FrameGen/NeuralRuntimeKernelPlan.cpp src/FrameGen/NeuralRuntimeKernelsNative.cpp
    PROPERTIES SKIP_PRECOMPILE_HEADERS ON COMPILE_DEFINITIONS "UNICODE;_UNICODE;WIN32_LEAN_AND_MEAN;NOMINMAX")
find_path(TRP_SIMPLEINI_INCLUDE_DIR SimpleIni.h REQUIRED)

target_include_directories(
	${PROJECT_NAME}
	PUBLIC
	${CMAKE_CURRENT_SOURCE_DIR}/include
	PRIVATE
	${CMAKE_CURRENT_BINARY_DIR}/cmake
	${CMAKE_CURRENT_SOURCE_DIR}/src
	"${TRP_NGX_SDK_DIR}/include"
	"${TRP_SIMPLEINI_INCLUDE_DIR}"
)

target_link_libraries(
	${PROJECT_NAME}
	PUBLIC
	CommonLibSSE::CommonLibSSE
	PRIVATE
	ARPDetours
	imgui::imgui
	d3d11.lib
	d3d12.lib
	d3dcompiler.lib
	dxgi.lib
	dxguid.lib
	version.lib
	bcrypt.lib
	gdi32.lib
	windowscodecs.lib
	"${TRP_NGX_LIB}"
)

find_package(xbyak CONFIG REQUIRED)

# Build the plugin without packaging, deployment or game launch.
add_custom_target(ARPBaseline DEPENDS TheosRenderPipeline)

option(TRP_BUILD_COMPATIBILITY_TESTS "Build offline runtime and frame contract checks" OFF)
if(TRP_BUILD_COMPATIBILITY_TESTS)
    enable_testing()
    add_executable(TRPHipDevicePinTests tests/HipDevicePinTests.cpp)
    target_compile_features(TRPHipDevicePinTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPHipDevicePinTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
    target_include_directories(TRPHipDevicePinTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_dependencies(TRPHipDevicePinTests TheosRenderPipeline)
    # Runs the real probe: rundll32 on the built renderer DLL (the export is Universal only).
    add_test(NAME HipDevicePin COMMAND TRPHipDevicePinTests $<TARGET_FILE:TheosRenderPipeline>)
    add_executable(TRPAmdAdapterSelectionTests tests/AmdAdapterSelectionTests.cpp)
    target_compile_features(TRPAmdAdapterSelectionTests PRIVATE cxx_std_17)
    target_include_directories(TRPAmdAdapterSelectionTests PRIVATE src)
    add_test(NAME AMDAdapterSelection COMMAND TRPAmdAdapterSelectionTests)
    add_executable(TRPRuntimeStateDiagnosticsTests tests/RuntimeStateDiagnosticsTests.cpp)
    target_compile_features(TRPRuntimeStateDiagnosticsTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPRuntimeStateDiagnosticsTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPRuntimeStateDiagnosticsTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME RuntimeStateDiagnostics COMMAND TRPRuntimeStateDiagnosticsTests)
    add_executable(TRPAMDCompositionDiagnosticsTests tests/AMDCompositionDiagnosticsTests.cpp)
    target_compile_features(TRPAMDCompositionDiagnosticsTests PRIVATE cxx_std_17)
    add_test(NAME AMDCompositionDiagnostics COMMAND TRPAMDCompositionDiagnosticsTests)
    add_executable(TRPAmdNeuralPassTests tests/AmdNeuralPassTests.cpp src/FrameGen/AmdNeuralPass.cpp)
    target_compile_features(TRPAmdNeuralPassTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPAmdNeuralPassTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN TRP_AMD_NR_TESTING)
    target_include_directories(TRPAmdNeuralPassTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPAmdNeuralPassTests PRIVATE d3d12 dxgi bcrypt gdi32)
    add_test(NAME AMDNeuralHostContract COMMAND TRPAmdNeuralPassTests)
    set_tests_properties(AMDNeuralHostContract PROPERTIES TIMEOUT 30)
    add_executable(TRPSourceHostLifecycleTests tests/SourceHostLifecycleTests.cpp)
    target_compile_features(TRPSourceHostLifecycleTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPSourceHostLifecycleTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPSourceHostLifecycleTests PRIVATE src "${TRP_SIMPLEINI_INCLUDE_DIR}" "${TRP_STREAMLINE_INCLUDE_DIR}")
    add_test(NAME SourceHostLifecycle COMMAND TRPSourceHostLifecycleTests)
    add_executable(TRPAnrUnitTests tests/AnrUnitTests.cpp
        src/FrameGen/AnrSceneSignature.cpp
        src/FrameGen/AnrCompanionTransport.cpp
        src/FrameGen/AnrAsyncStats.cpp
        src/FrameGen/AnrPresenter.cpp
        src/FrameGen/AnrAsyncPresenter.cpp)
    target_compile_features(TRPAnrUnitTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPAnrUnitTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPAnrUnitTests PRIVATE src "${TRP_NGX_SDK_DIR}/include" "${TRP_STREAMLINE_INCLUDE_DIR}")
    target_link_libraries(TRPAnrUnitTests PRIVATE d3d12 dxgi d3dcompiler bcrypt)
    add_test(NAME AnrUnitTests COMMAND TRPAnrUnitTests)
    set_tests_properties(AnrUnitTests PROPERTIES TIMEOUT 30)
    add_executable(TRPReflex2LatewarpTests tests/Reflex2LatewarpTests.cpp
        src/FrameGen/Reflex2LatewarpPass.cpp src/FrameGen/Reflex2PresentHook.cpp)
    target_compile_features(TRPReflex2LatewarpTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPReflex2LatewarpTests PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN TRP_REFLEX2_NO_NGX TRP_REFLEX2_STANDALONE)
    target_include_directories(TRPReflex2LatewarpTests PRIVATE src "${TRP_SIMPLEINI_INCLUDE_DIR}" "${TRP_NGX_SDK_DIR}/include" "${TRP_STREAMLINE_INCLUDE_DIR}")
    target_link_libraries(TRPReflex2LatewarpTests PRIVATE d3d12 dxgi d3dcompiler bcrypt user32 spdlog::spdlog)
    add_test(NAME Reflex2LatewarpTests COMMAND TRPReflex2LatewarpTests)
    set_tests_properties(Reflex2LatewarpTests PROPERTIES TIMEOUT 30)
    add_executable(TRPStartupHintsTests tests/StartupHintsTests.cpp)
    target_compile_features(TRPStartupHintsTests PRIVATE cxx_std_23)
    target_include_directories(TRPStartupHintsTests PRIVATE src)
    add_test(NAME StartupHints COMMAND TRPStartupHintsTests)
    add_executable(TRPSessionDegradationTests tests/SessionDegradationTests.cpp)
    target_compile_features(TRPSessionDegradationTests PRIVATE cxx_std_23)
    target_include_directories(TRPSessionDegradationTests PRIVATE src)
    add_test(NAME SessionDegradation COMMAND TRPSessionDegradationTests)
    add_executable(TRPStartupDegradationTests tests/StartupDegradationTests.cpp)
    target_compile_features(TRPStartupDegradationTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPStartupDegradationTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPStartupDegradationTests PRIVATE src)
    add_test(NAME StartupDegradation COMMAND TRPStartupDegradationTests)
    add_executable(TRPSupportSummaryTests tests/SupportSummaryTests.cpp)
    target_compile_features(TRPSupportSummaryTests PRIVATE cxx_std_23)
    target_include_directories(TRPSupportSummaryTests PRIVATE src)
    add_test(NAME SupportSummary COMMAND TRPSupportSummaryTests)
    add_subdirectory(tests/ui-blend)
    add_executable(TRPWeatherAppearanceTests tests/WeatherAppearanceTests.cpp)
    target_compile_features(TRPWeatherAppearanceTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPWeatherAppearanceTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPWeatherAppearanceTests PRIVATE src include "${TRP_SIMPLEINI_INCLUDE_DIR}" "${TRP_STREAMLINE_INCLUDE_DIR}")
    add_test(NAME WeatherAppearance COMMAND TRPWeatherAppearanceTests)
    add_executable(TRPRCASParametersTests tests/RCASParametersTests.cpp)
    target_compile_features(TRPRCASParametersTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPRCASParametersTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPRCASParametersTests PRIVATE src)
    target_link_libraries(TRPRCASParametersTests PRIVATE d3d11 d3dcompiler)
    add_test(NAME RCASParameters COMMAND TRPRCASParametersTests "${CMAKE_CURRENT_SOURCE_DIR}/package/SKSE/Plugins/TheosRenderPipeline/RCAS.hlsl")
    set_tests_properties(WeatherAppearance RCASParameters PROPERTIES TIMEOUT 30)
    add_executable(TRPPerformanceTuningTests tests/PerformanceTuningTests.cpp
        tests/performance/TimingContextAlias.c src/PerformanceTuning.cpp)
    target_compile_features(TRPPerformanceTuningTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPPerformanceTuningTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPPerformanceTuningTests PRIVATE tests/performance src "${TRP_SIMPLEINI_INCLUDE_DIR}")
    target_link_libraries(TRPPerformanceTuningTests PRIVATE d3d11)
    add_test(NAME PerformanceScopesCPU COMMAND TRPPerformanceTuningTests --cpu)
    add_test(NAME PerformanceScopesWARP COMMAND TRPPerformanceTuningTests --warp)
    add_test(NAME PerformancePublicationWARP COMMAND TRPPerformanceTuningTests --publication)
    set_tests_properties(PerformanceScopesCPU PerformanceScopesWARP PerformancePublicationWARP PROPERTIES TIMEOUT 30)
    add_executable(TRPOverlayHotkeysTests tests/OverlayHotkeysTests.cpp src/OverlayHotkeys.cpp src/Localization.cpp)
    target_compile_features(TRPOverlayHotkeysTests PRIVATE cxx_std_20)
    target_include_directories(TRPOverlayHotkeysTests PRIVATE src)
    target_link_libraries(TRPOverlayHotkeysTests PRIVATE user32)
    add_test(NAME OverlayHotkeys COMMAND TRPOverlayHotkeysTests)
    set_tests_properties(OverlayHotkeys PROPERTIES TIMEOUT 15)
    add_executable(TRPOverlayLayoutTests tests/OverlayLayoutTests.cpp src/OverlayLayout.cpp src/Localization.cpp)
    target_compile_features(TRPOverlayLayoutTests PRIVATE cxx_std_20)
    target_compile_definitions(TRPOverlayLayoutTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPOverlayLayoutTests PRIVATE src "${TRP_SIMPLEINI_INCLUDE_DIR}")
    target_link_libraries(TRPOverlayLayoutTests PRIVATE imgui::imgui)
    add_test(NAME OverlayLayout COMMAND TRPOverlayLayoutTests "${CMAKE_CURRENT_SOURCE_DIR}/extern/Roboto/Roboto-Medium.ttf")
    set_tests_properties(OverlayLayout PROPERTIES TIMEOUT 15)
    add_executable(TRPOverlayTextInputTests tests/OverlayTextInputTests.cpp)
    target_compile_features(TRPOverlayTextInputTests PRIVATE cxx_std_20)
    target_compile_definitions(TRPOverlayTextInputTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPOverlayTextInputTests PRIVATE src)
    target_link_libraries(TRPOverlayTextInputTests PRIVATE imgui::imgui)
    add_test(NAME OverlayTextInput COMMAND TRPOverlayTextInputTests)
    set_tests_properties(OverlayTextInput PROPERTIES TIMEOUT 15)
    # Draws the production menu offline to PNGs, or live in a window; see tools/OverlayPreview/README.md.
    set(TRP_OVERLAY_PREVIEW_MENU_SOURCES ${ARP_OVERLAY_MENU_SOURCES})
    if(TRP_ENABLE_NEURAL_RENDERING)
        list(APPEND TRP_OVERLAY_PREVIEW_MENU_SOURCES src/OverlayNeuralPanel.cpp)
    endif()
    add_executable(TRPOverlayPreview tools/OverlayPreview/OverlayPreview.cpp tools/OverlayPreview/PreviewHost.cpp
        tools/OverlayPreview/PreviewScenarios.cpp tools/OverlayPreview/LivePreview.cpp src/ScreenshotFile.cpp ${TRP_OVERLAY_PREVIEW_MENU_SOURCES}
        ${CMAKE_CURRENT_BINARY_DIR}/cmake/Resources.rc)
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/cmake/Resources.rc TARGET_DIRECTORY TRPOverlayPreview
        PROPERTIES OBJECT_DEPENDS "${TRP_OVERLAY_FONT}")
    target_compile_features(TRPOverlayPreview PRIVATE cxx_std_23)
    target_compile_options(TRPOverlayPreview PRIVATE /MP /W4 /permissive- /Zc:__cplusplus /utf-8)
    target_precompile_headers(TRPOverlayPreview PRIVATE include/PCH.h)
    target_include_directories(TRPOverlayPreview PRIVATE include src tools/OverlayPreview
        "${CMAKE_CURRENT_BINARY_DIR}/cmake" "${TRP_STREAMLINE_INCLUDE_DIR}" "${TRP_NGX_SDK_DIR}/include"
        "${TRP_XEFG_SDK_DIR}/inc" "${TRP_SIMPLEINI_INCLUDE_DIR}")
    if(NOT TRP_ENABLE_NEURAL_RENDERING)
        target_compile_definitions(TRPOverlayPreview PRIVATE TRP_NO_NEURAL_RENDERING)
    endif()
    # The preview reads the shipped language files in place (--lang-dir overrides).
    target_compile_definitions(TRPOverlayPreview PRIVATE
        TRP_PREVIEW_LANG_DIR="${CMAKE_CURRENT_SOURCE_DIR}/package/SKSE/Plugins/TheosRenderPipeline/Lang")
    # CommonLib and Detours only satisfy the shared PCH; nothing calls the game.
    target_link_libraries(TRPOverlayPreview PRIVATE CommonLibSSE::CommonLibSSE ARPDetours imgui::imgui d3d11 dxgi
        windowscodecs ole32)
    add_test(NAME OverlayPreview COMMAND TRPOverlayPreview --warp --out "${CMAKE_CURRENT_BINARY_DIR}/overlay-preview")
    set_tests_properties(OverlayPreview PROPERTIES TIMEOUT 120)
    add_executable(TRPStartupPreferencesTests tests/StartupPreferencesTests.cpp)
    target_compile_features(TRPStartupPreferencesTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPStartupPreferencesTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPStartupPreferencesTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${TRP_SIMPLEINI_INCLUDE_DIR}")
    add_test(NAME StartupPreferences COMMAND TRPStartupPreferencesTests "${CMAKE_CURRENT_SOURCE_DIR}/package/SKSE/Plugins/TheosRenderPipeline.ini")
    add_test(NAME CommunityShadersBaseline COMMAND "${CMAKE_COMMAND}"
        "-DCS_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/package/SKSE/Plugins/CommunityShaders"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/CommunityShadersBaselineTest.cmake")
    add_test(NAME PackageInventory COMMAND "${CMAKE_COMMAND}"
        "-DPACKAGE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}/package"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/PackageInventoryTest.cmake")
    add_executable(TRPRendererSettingsActionTests tests/RendererSettingsActionTests.cpp)
    target_compile_features(TRPRendererSettingsActionTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPRendererSettingsActionTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPRendererSettingsActionTests PRIVATE src include "${TRP_SIMPLEINI_INCLUDE_DIR}" "${TRP_STREAMLINE_INCLUDE_DIR}")
    add_test(NAME RendererSettingsActions COMMAND TRPRendererSettingsActionTests)
    add_executable(TRPRuntimeModuleDiagnosticTests tests/RuntimeModuleDiagnosticTests.cpp)
    target_compile_features(TRPRuntimeModuleDiagnosticTests PRIVATE cxx_std_23)
    target_include_directories(TRPRuntimeModuleDiagnosticTests PRIVATE src)
    add_test(NAME RuntimeModuleDiagnostics COMMAND TRPRuntimeModuleDiagnosticTests)
    add_executable(TRPGameFacingTargetsTests tests/GameFacingTargetsTests.cpp)
    add_executable(TRPPresentationVSyncTests tests/PresentationVSyncTests.cpp)
    target_compile_features(TRPPresentationVSyncTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPPresentationVSyncTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPPresentationVSyncTests PRIVATE src)
    target_link_libraries(TRPPresentationVSyncTests PRIVATE d3d12 dxgi user32)
    add_test(NAME PresentationVSync COMMAND TRPPresentationVSyncTests)
    target_compile_features(TRPGameFacingTargetsTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPGameFacingTargetsTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPGameFacingTargetsTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPGameFacingTargetsTests PRIVATE d3d11)
    add_test(NAME GameFacingTargets COMMAND TRPGameFacingTargetsTests)
    set_tests_properties(GameFacingTargets PROPERTIES TIMEOUT 15)
    add_executable(TRPNativeUICopyRouteTests tests/NativeUICopyRouteTests.cpp)
    target_compile_features(TRPNativeUICopyRouteTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPNativeUICopyRouteTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPNativeUICopyRouteTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPNativeUICopyRouteTests PRIVATE d3d11)
    add_test(NAME NativeUICopyRoute COMMAND TRPNativeUICopyRouteTests)
    set_tests_properties(NativeUICopyRoute PROPERTIES TIMEOUT 15)
    add_executable(TRPDeviceContextRouteTests tests/DeviceContextRouteTests.cpp)
    target_compile_features(TRPDeviceContextRouteTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPDeviceContextRouteTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPDeviceContextRouteTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPDeviceContextRouteTests PRIVATE TRPD3D11EntryObservers d3d11)
    add_test(NAME DeviceContextRoute COMMAND TRPDeviceContextRouteTests)
    set_tests_properties(DeviceContextRoute PROPERTIES TIMEOUT 15)
    add_executable(TRPD3D11ContextSlotsTests tests/D3D11ContextSlotsTests.cpp)
    target_compile_features(TRPD3D11ContextSlotsTests PRIVATE cxx_std_23)
    target_include_directories(TRPD3D11ContextSlotsTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME D3D11ContextSlots COMMAND TRPD3D11ContextSlotsTests)
    add_executable(TRPSourceDLSSGSessionTests tests/SourceDLSSGSessionTests.cpp src/FrameGen/SourceDLSSGSession.cpp)
    target_compile_features(TRPSourceDLSSGSessionTests PRIVATE cxx_std_23)
    target_include_directories(TRPSourceDLSSGSessionTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${TRP_STREAMLINE_INCLUDE_DIR}")
    add_test(NAME SourceDLSSGSession COMMAND TRPSourceDLSSGSessionTests)
    add_executable(TRPSourceDLSSGCameraTests tests/SourceDLSSGCameraTests.cpp
        src/FrameGen/SourceDLSSGCameraMath.cpp src/FrameGen/SourceDLSSGSession.cpp)
    target_compile_features(TRPSourceDLSSGCameraTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPSourceDLSSGCameraTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPSourceDLSSGCameraTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${TRP_STREAMLINE_INCLUDE_DIR}")
    add_test(NAME SourceDLSSGCamera COMMAND TRPSourceDLSSGCameraTests)
    add_executable(TRPMenuRenderStateTests tests/MenuRenderStateTests.cpp)
    target_compile_features(TRPMenuRenderStateTests PRIVATE cxx_std_23)
    target_include_directories(TRPMenuRenderStateTests PRIVATE src)
    add_test(NAME MenuRenderState COMMAND TRPMenuRenderStateTests)
    add_executable(TRPDLSSQualityTests tests/DLSSQualityTests.cpp)
    target_compile_features(TRPDLSSQualityTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPDLSSQualityTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPDLSSQualityTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${TRP_NGX_SDK_DIR}/include" "${TRP_STREAMLINE_INCLUDE_DIR}")
    add_test(NAME DLSSQuality COMMAND TRPDLSSQualityTests)
    add_executable(TRPDlssgPascalCandidateTests tests/DlssgPascalCandidateTests.cpp)
    target_compile_features(TRPDlssgPascalCandidateTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPDlssgPascalCandidateTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPDlssgPascalCandidateTests PRIVATE src)
    target_link_libraries(TRPDlssgPascalCandidateTests PRIVATE bcrypt)
    add_test(NAME DlssgPascalCandidates COMMAND TRPDlssgPascalCandidateTests)
    add_library(TRPNgxHookOne SHARED tests/NgxHookProvider.cpp)
    add_library(TRPNgxHookTwo SHARED tests/NgxHookProvider.cpp)
    set_target_properties(TRPNgxHookOne PROPERTIES OUTPUT_NAME NgxHookOne)
    set_target_properties(TRPNgxHookTwo PROPERTIES OUTPUT_NAME NgxHookTwo)
    add_executable(TRPDlssgPascalTests tests/DlssgPascalTests.cpp src/FrameGen/NgxModulePathHook.cpp)
    target_compile_features(TRPDlssgPascalTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPDlssgPascalTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPDlssgPascalTests PRIVATE src "${TRP_NGX_SDK_DIR}/include")
    add_dependencies(TRPDlssgPascalTests TRPNgxHookOne TRPNgxHookTwo)
    add_test(NAME DlssgPascalContracts COMMAND TRPDlssgPascalTests $<TARGET_FILE:TRPNgxHookOne> $<TARGET_FILE:TRPNgxHookTwo>)
    add_executable(TRPDlssgPascalPacingTests tests/DlssgPascalPacingTests.cpp)
    target_compile_features(TRPDlssgPascalPacingTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPDlssgPascalPacingTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPDlssgPascalPacingTests PRIVATE src)
    add_test(NAME DlssgPascalPacing COMMAND TRPDlssgPascalPacingTests)
    if(TRP_DLSSG_PASCAL)
        add_executable(TRPDlssgPascalComposeTests tests/DlssgPascalComposeTests.cpp src/FrameGen/DlssgPascalCompose.cpp)
        target_compile_features(TRPDlssgPascalComposeTests PRIVATE cxx_std_23)
        target_compile_definitions(TRPDlssgPascalComposeTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_include_directories(TRPDlssgPascalComposeTests PRIVATE src)
        target_link_libraries(TRPDlssgPascalComposeTests PRIVATE d3d12 dxgi d3dcompiler)
        add_test(NAME DlssgPascalCompose COMMAND TRPDlssgPascalComposeTests)
        set_tests_properties(DlssgPascalCompose PROPERTIES TIMEOUT 60)
    endif()


    add_executable(TRPNeuralObjectCaptureTests tests/NeuralObjectCaptureTests.cpp src/FrameGen/NeuralObjectCapture.cpp)
    target_compile_features(TRPNeuralObjectCaptureTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPNeuralObjectCaptureTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPNeuralObjectCaptureTests PRIVATE src)
    target_link_libraries(TRPNeuralObjectCaptureTests PRIVATE TRPD3D11EntryObservers d3d11 d3d12 dxgi d3dcompiler)
    add_test(NAME NeuralObjectCapture COMMAND TRPNeuralObjectCaptureTests)

    add_executable(TRPNeuralObjectBlendTests tests/NeuralObjectBlendTests.cpp src/FrameGen/NeuralObjectBlend.cpp src/FrameGen/NeuralObjectControl.cpp)
    target_compile_features(TRPNeuralObjectBlendTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPNeuralObjectBlendTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPNeuralObjectBlendTests PRIVATE src)
    target_link_libraries(TRPNeuralObjectBlendTests PRIVATE d3d11 d3d12 dxgi d3dcompiler)
    add_test(NAME NeuralObjectBlend COMMAND TRPNeuralObjectBlendTests)

    add_subdirectory(tests/fsr)

    add_executable(TRPSourceUpscalerTransitionTests tests/SourceUpscalerTransitionTests.cpp)
    target_compile_features(TRPSourceUpscalerTransitionTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPSourceUpscalerTransitionTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPSourceUpscalerTransitionTests PRIVATE src "${TRP_NGX_SDK_DIR}/include")
    add_test(NAME SourceUpscalerTransition COMMAND TRPSourceUpscalerTransitionTests)
    add_executable(TRPSourceRetirementPolicyTests tests/SourceRetirementPolicyTests.cpp)
    target_compile_features(TRPSourceRetirementPolicyTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPSourceRetirementPolicyTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPSourceRetirementPolicyTests PRIVATE src "${TRP_NGX_SDK_DIR}/include")
    add_test(NAME SourceRetirementPolicy COMMAND TRPSourceRetirementPolicyTests)
    add_executable(TRPDLSSFeatureReleaseTests tests/DLSSFeatureReleaseTests.cpp)
    target_compile_features(TRPDLSSFeatureReleaseTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPDLSSFeatureReleaseTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPDLSSFeatureReleaseTests PRIVATE src "${TRP_NGX_SDK_DIR}/include")
    add_test(NAME DLSSFeatureRelease COMMAND TRPDLSSFeatureReleaseTests)
    add_executable(TRPNRRenderSizeTests tests/NRRenderSizeTests.cpp)
    target_compile_features(TRPNRRenderSizeTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPNRRenderSizeTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPNRRenderSizeTests PRIVATE src)
    add_test(NAME NRRenderSize COMMAND TRPNRRenderSizeTests
        "${PROJECT_SOURCE_DIR}/tests/data/NRInternalSizeVectors.csv"
        "${PROJECT_SOURCE_DIR}/tests/data/NRRenderSizeCases.csv")

    add_executable(TRPUpscalerInputResolutionTests tests/UpscalerInputResolutionTests.cpp)
    target_compile_features(TRPUpscalerInputResolutionTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPUpscalerInputResolutionTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPUpscalerInputResolutionTests PRIVATE src "${TRP_NGX_SDK_DIR}/include")
    add_test(NAME UpscalerInputResolution COMMAND TRPUpscalerInputResolutionTests)

    # The XeFG x3-x6 unlock is Universal-only; each edition links its own variant.
    if(TRP_ENABLE_OPTIONAL_FEATURES)
        add_executable(TRPXeFGUnlockEditionTests tests/XeFGUnlockEditionTests.cpp src/FrameGen/XeFGUnlock.cpp)
        target_link_libraries(TRPXeFGUnlockEditionTests PRIVATE bcrypt)
        set(TRP_XEFG_UNLOCK_EDITION universal)
    else()
        add_executable(TRPXeFGUnlockEditionTests tests/XeFGUnlockEditionTests.cpp src/FrameGen/XeFGUnlockNative.cpp)
        set(TRP_XEFG_UNLOCK_EDITION standard)
    endif()
    target_compile_features(TRPXeFGUnlockEditionTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPXeFGUnlockEditionTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
    target_include_directories(TRPXeFGUnlockEditionTests PRIVATE src)
    add_test(NAME XeFGUnlockEdition COMMAND TRPXeFGUnlockEditionTests ${TRP_XEFG_UNLOCK_EDITION})
    add_executable(TRPUserSettingsTests tests/UserSettingsTests.cpp)
    target_compile_features(TRPUserSettingsTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPUserSettingsTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPUserSettingsTests PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}/cmake" "${TRP_SIMPLEINI_INCLUDE_DIR}")
    add_test(NAME UserSettings COMMAND TRPUserSettingsTests "${TRP_PACKAGED_DEFAULTS_FILE}")
    add_executable(TRPLocalizationTests tests/LocalizationTests.cpp src/Localization.cpp)
    target_compile_features(TRPLocalizationTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPLocalizationTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(TRPLocalizationTests PRIVATE /utf-8)
    target_include_directories(TRPLocalizationTests PRIVATE src)
    add_test(NAME Localization COMMAND TRPLocalizationTests
        "${CMAKE_CURRENT_SOURCE_DIR}/package/SKSE/Plugins/TheosRenderPipeline/Lang/zh-CN.ini")
    add_executable(TRPPipelineCacheTests tests/PipelineCacheTests.cpp src/FrameGen/PipelineCache.cpp)
    target_compile_features(TRPPipelineCacheTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPPipelineCacheTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
    target_include_directories(TRPPipelineCacheTests PRIVATE src)
    target_link_libraries(TRPPipelineCacheTests PRIVATE d3d12 dxgi d3dcompiler shell32 ole32)
    add_test(NAME PipelineCache COMMAND TRPPipelineCacheTests)
    add_executable(TRPReShadeIntegrationTests tests/ReShadeIntegrationTests.cpp src/ReShadeIntegration.cpp)
    target_compile_features(TRPReShadeIntegrationTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPReShadeIntegrationTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPReShadeIntegrationTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(TRPReShadeIntegrationTests PRIVATE TRPD3D11EntryObservers d3d11 d3d12 d3dcompiler dxgi windowscodecs ole32)
    add_test(NAME ReShadeAbsent COMMAND TRPReShadeIntegrationTests)
    add_subdirectory(tests/reshade-lifecycle)
    # Optional: the integration fixture beside the supplied ReShade, including
    # the game-device route, and with ReGrade+ when it is supplied too.
    set(TRP_RESHADE_TEST_REGRADE_ADDON "" CACHE FILEPATH "Supplied MartysMods_ReGradePlus.addon64")
    set(TRP_RESHADE_TEST_REGRADE_SHADERS "" CACHE PATH "Folder holding MartysMods_REGRADE+.fx")
    if(TRP_RESHADE_TEST_RUNTIME)
        find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
        set(regrade)
        if(TRP_RESHADE_TEST_REGRADE_ADDON)
            set(regrade --regrade-addon "${TRP_RESHADE_TEST_REGRADE_ADDON}" --regrade-shaders "${TRP_RESHADE_TEST_REGRADE_SHADERS}")
        endif()
        add_test(NAME ReShadeIntegrationRuntime COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/reshade-integration/run.py"
            --exe "$<TARGET_FILE:TRPReShadeIntegrationTests>" --runtime "${TRP_RESHADE_TEST_RUNTIME}" ${regrade}
            --output "${CMAKE_CURRENT_BINARY_DIR}/reshade-integration/$<CONFIG>")
        set_tests_properties(ReShadeIntegrationRuntime PROPERTIES TIMEOUT 900 RUN_SERIAL TRUE LABELS "ReShade;runtime")
    endif()
    add_executable(TRPSourceDLSSGInteropFenceTests tests/SourceDLSSGInteropFenceTests.cpp
        src/FrameGen/SourceDLSSGInterop.cpp src/FrameGen/D3D12StageTimer.cpp)
    target_compile_features(TRPSourceDLSSGInteropFenceTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPSourceDLSSGInteropFenceTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPSourceDLSSGInteropFenceTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPSourceDLSSGInteropFenceTests PRIVATE d3d11 d3d12 dxgi d3dcompiler)
    add_test(NAME SourceDLSSGInteropFence COMMAND TRPSourceDLSSGInteropFenceTests)
    set_tests_properties(SourceDLSSGInteropFence PROPERTIES TIMEOUT 30)
    add_executable(TRPFenceWatchdogTests tests/FenceWatchdogTests.cpp)
    target_compile_features(TRPFenceWatchdogTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPFenceWatchdogTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPFenceWatchdogTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPFenceWatchdogTests PRIVATE d3d12 dxgi)
    add_test(NAME FenceWatchdog COMMAND TRPFenceWatchdogTests)
    set_tests_properties(FenceWatchdog PROPERTIES TIMEOUT 30)
    add_executable(TRPD3D12StageTimerTests tests/D3D12StageTimerTests.cpp
        src/FrameGen/SourceDLSSGInterop.cpp src/FrameGen/D3D12StageTimer.cpp)
    target_compile_features(TRPD3D12StageTimerTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPD3D12StageTimerTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPD3D12StageTimerTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPD3D12StageTimerTests PRIVATE d3d11 d3d12 dxgi)
    add_test(NAME D3D12StageTimer COMMAND TRPD3D12StageTimerTests)
    set_tests_properties(D3D12StageTimer PROPERTIES TIMEOUT 60)

    add_executable(TRPDeviceLossDiagnosticsTests tests/DeviceLossDiagnosticsTests.cpp
        src/FrameGen/SourceDLSSGDeviceLoss.cpp src/FrameGen/SourceDLSSGInterop.cpp src/FrameGen/D3D12StageTimer.cpp)
    target_compile_features(TRPDeviceLossDiagnosticsTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPDeviceLossDiagnosticsTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPDeviceLossDiagnosticsTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${TRP_SIMPLEINI_INCLUDE_DIR}")
    target_link_libraries(TRPDeviceLossDiagnosticsTests PRIVATE d3d11 d3d12 dxgi d3dcompiler spdlog::spdlog)
    foreach(mode contracts routing warp dred)
        add_test(NAME DeviceLossDiagnostics-${mode} COMMAND TRPDeviceLossDiagnosticsTests ${mode})
        set_tests_properties(DeviceLossDiagnostics-${mode} PROPERTIES TIMEOUT 30)
    endforeach()
    add_executable(TRPFinalFrameCaptureTests tests/FinalFrameCaptureTests.cpp src/ScreenshotFile.cpp)
    target_compile_features(TRPFinalFrameCaptureTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPFinalFrameCaptureTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPFinalFrameCaptureTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPFinalFrameCaptureTests PRIVATE d3d12 dxgi windowscodecs ole32)
    add_test(NAME FinalFrameCapture COMMAND TRPFinalFrameCaptureTests)
    set_tests_properties(FinalFrameCapture PROPERTIES TIMEOUT 60)
    add_executable(TRPPhotoFileMatchTests tests/PhotoFileMatchTests.cpp src/PhotoFileMatch.cpp src/ScreenshotFile.cpp)
    target_compile_features(TRPPhotoFileMatchTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPPhotoFileMatchTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
        WINVER=0x0601 _WIN32_WINNT=0x0601 NTDDI_VERSION=0x06010000)
    target_include_directories(TRPPhotoFileMatchTests PRIVATE src)
    target_link_libraries(TRPPhotoFileMatchTests PRIVATE windowscodecs ole32)
    add_test(NAME PhotoFileMatch COMMAND TRPPhotoFileMatchTests)
    set_tests_properties(PhotoFileMatch PROPERTIES TIMEOUT 20)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME LocalizationCoverage COMMAND "${Python3_EXECUTABLE}" -I tools/lang/audit.py --check)
        add_test(NAME LocalizationAuditTests COMMAND "${Python3_EXECUTABLE}" -I -m unittest discover -s tools/lang -p test_audit.py)
        set_tests_properties(LocalizationCoverage LocalizationAuditTests PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
    foreach(module IN ITEMS 1 2)
        add_library(TRPModuleIdentityFixture${module} SHARED tests/ModuleIdentityFixture.cpp)
        target_compile_definitions(TRPModuleIdentityFixture${module} PRIVATE TRP_TEST_MODULE_ID=${module})
        set_target_properties(TRPModuleIdentityFixture${module} PROPERTIES
            OUTPUT_NAME "TRPModuleIdentityFixture"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/module-fixtures/${module}"
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/module-fixtures/${module}")
    endforeach()
    add_executable(TRPAdapterInventoryTests tests/AdapterInventoryTests.cpp)
    target_compile_features(TRPAdapterInventoryTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPAdapterInventoryTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPAdapterInventoryTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPAdapterInventoryTests PRIVATE dxgi)
    add_test(NAME AdapterInventory COMMAND TRPAdapterInventoryTests)
    add_executable(TRPPluginPathsTests tests/PluginPathsTests.cpp)
    target_compile_features(TRPPluginPathsTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPPluginPathsTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPPluginPathsTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPPluginPathsTests PRIVATE ARPDetours)
    add_dependencies(TRPPluginPathsTests TRPModuleIdentityFixture1 TRPModuleIdentityFixture2)
    add_subdirectory(tests/ampere-loader)
    foreach(order IN ITEMS a-first b-first)
        add_test(NAME PluginPaths-${order} COMMAND TRPPluginPathsTests
            $<TARGET_FILE:TRPModuleIdentityFixture1> $<TARGET_FILE:TRPModuleIdentityFixture2> ${order} direct)
        add_test(NAME PluginPaths-virtual-${order} COMMAND TRPPluginPathsTests
            $<TARGET_FILE:TRPModuleIdentityFixture1> $<TARGET_FILE:TRPModuleIdentityFixture2> ${order} virtual)
    endforeach()
    add_executable(TRPD3D11FrameCopyTests tests/D3D11FrameCopyTests.cpp)
    target_compile_features(TRPD3D11FrameCopyTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPD3D11FrameCopyTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPD3D11FrameCopyTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPD3D11FrameCopyTests PRIVATE d3d11 d3dcompiler dxgi)
    add_test(NAME D3D11FrameCopy COMMAND TRPD3D11FrameCopyTests)
    add_executable(TRPD3D11FrameEndTests tests/D3D11FrameEndTests.cpp)
    target_compile_features(TRPD3D11FrameEndTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPD3D11FrameEndTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPD3D11FrameEndTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPD3D11FrameEndTests PRIVATE d3d11 dxgi)
    add_test(NAME D3D11FrameEnd COMMAND TRPD3D11FrameEndTests)
    add_executable(TRPFGMotionRepairTests tests/FGMotionRepairTests.cpp src/FrameGen/FGMotionRepair.cpp)
    target_compile_features(TRPFGMotionRepairTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPFGMotionRepairTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPFGMotionRepairTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPFGMotionRepairTests PRIVATE d3d11 d3dcompiler)
    add_test(NAME FGMotionRepair COMMAND TRPFGMotionRepairTests)
    add_executable(TRPWorldAttachedUITests
        tests/WorldAttachedUITests.cpp
        src/FrameGen/NativeUIComposition.cpp
        src/FrameGen/WorldUIComposePass.cpp
        src/FrameGen/SourceDLSSGInterop.cpp
        src/FrameGen/D3D12StageTimer.cpp
    )
    target_compile_features(TRPWorldAttachedUITests PRIVATE cxx_std_23)
    target_compile_definitions(TRPWorldAttachedUITests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPWorldAttachedUITests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPWorldAttachedUITests PRIVATE d3d11 d3d12 dxgi d3dcompiler spdlog::spdlog)
    add_test(NAME WorldAttachedUI COMMAND TRPWorldAttachedUITests)
    add_executable(TRPXeFGLayerSelectionTests tests/XeFGLayerSelectionTests.cpp)
    target_compile_features(TRPXeFGLayerSelectionTests PRIVATE cxx_std_23)
    target_include_directories(TRPXeFGLayerSelectionTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME XeFGLayerSelection COMMAND TRPXeFGLayerSelectionTests)
    add_executable(TRPDlssgOverrideTests tests/DlssgOverrideTests.cpp)
    target_compile_features(TRPDlssgOverrideTests PRIVATE cxx_std_23)
    target_include_directories(TRPDlssgOverrideTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME DlssgOverride COMMAND TRPDlssgOverrideTests)
    add_executable(TRPNvidiaAppProfileTests tests/NvidiaAppProfileTests.cpp src/NvidiaAppProfile.cpp)
    target_compile_features(TRPNvidiaAppProfileTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPNvidiaAppProfileTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(TRPNvidiaAppProfileTests PRIVATE psapi)
    target_include_directories(TRPNvidiaAppProfileTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME NvidiaAppProfile COMMAND TRPNvidiaAppProfileTests)
    add_executable(TRPNeuralRatioColorTests tests/NeuralRatioColorTests.cpp)
    target_compile_features(TRPNeuralRatioColorTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPNeuralRatioColorTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPNeuralRatioColorTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPNeuralRatioColorTests PRIVATE d3d11 d3dcompiler)
    add_test(NAME NeuralRatioColor COMMAND TRPNeuralRatioColorTests)
    add_executable(TRPNeuralSubrectTests tests/NeuralSubrectTests.cpp)
    target_compile_features(TRPNeuralSubrectTests PRIVATE cxx_std_23)
    target_include_directories(TRPNeuralSubrectTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME NeuralSubrect COMMAND TRPNeuralSubrectTests)
    add_subdirectory(tests/nr-peripheral)
    add_subdirectory(tests/nr-ada)
    add_executable(TRPCommunityShaderFrameTests tests/CommunityShaderFrameTests.cpp)
    target_compile_features(TRPCommunityShaderFrameTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPCommunityShaderFrameTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPCommunityShaderFrameTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPCommunityShaderFrameTests PRIVATE d3d11 d3dcompiler)
    add_test(NAME CommunityShaderFrame COMMAND TRPCommunityShaderFrameTests)
    add_executable(TRPLoadingFadeTests tests/LoadingFadeTests.cpp src/FrameGen/PresentationFade.cpp)
    target_compile_features(TRPLoadingFadeTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPLoadingFadeTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPLoadingFadeTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPLoadingFadeTests PRIVATE d3d11 d3dcompiler dxgi)
    add_test(NAME LoadingFade COMMAND TRPLoadingFadeTests)
    add_executable(TRPCommunityShaderLensTests tests/CommunityShaderLensTests.cpp)
    target_compile_features(TRPCommunityShaderLensTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPCommunityShaderLensTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPCommunityShaderLensTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPCommunityShaderLensTests PRIVATE TRPD3D11EntryObservers d3d11 d3dcompiler)
    add_test(NAME CommunityShaderLens COMMAND TRPCommunityShaderLensTests)
    add_executable(TRPCommunityShaderHDRTests tests/CommunityShaderHDRTests.cpp)
    target_compile_features(TRPCommunityShaderHDRTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPCommunityShaderHDRTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPCommunityShaderHDRTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPCommunityShaderHDRTests PRIVATE TRPD3D11EntryObservers d3d11 d3dcompiler)
    add_test(NAME CommunityShaderHDR COMMAND TRPCommunityShaderHDRTests)
    add_executable(TRPHDROutputTests tests/HDROutputTests.cpp)
    target_compile_features(TRPHDROutputTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPHDROutputTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPHDROutputTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${TRP_SIMPLEINI_INCLUDE_DIR}")
    add_test(NAME HDROutput COMMAND TRPHDROutputTests)
    add_executable(TRPPresenterFactoryTests tests/PresenterFactoryTests.cpp)
    target_compile_features(TRPPresenterFactoryTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPPresenterFactoryTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPPresenterFactoryTests PRIVATE src)
    target_link_libraries(TRPPresenterFactoryTests PRIVATE TRPD3D11EntryObservers d3d12 dxgi user32)
    add_test(NAME PresenterFactory COMMAND TRPPresenterFactoryTests)
    add_executable(TRPPresenterReplacementTests tests/PresenterReplacementTests.cpp)
    target_compile_features(TRPPresenterReplacementTests PRIVATE cxx_std_23)
    target_include_directories(TRPPresenterReplacementTests PRIVATE src)
    add_test(NAME PresenterReplacement COMMAND TRPPresenterReplacementTests)
    add_executable(TRPHDROutputPassTests tests/HDROutputPassTests.cpp src/FrameGen/SourceDLSSGHDROutput.cpp src/FrameGen/SourceDLSSGHDR.cpp)
    target_compile_features(TRPHDROutputPassTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPHDROutputPassTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPHDROutputPassTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPHDROutputPassTests PRIVATE d3d12 dxgi d3dcompiler)
    add_test(NAME HDROutputPass COMMAND TRPHDROutputPassTests)
    set_tests_properties(HDROutputPass PROPERTIES TIMEOUT 60)
    add_executable(TRPD3D11EntryObserverTests tests/D3D11EntryObserverTests.cpp)
    target_compile_features(TRPD3D11EntryObserverTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPD3D11EntryObserverTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPD3D11EntryObserverTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPD3D11EntryObserverTests PRIVATE TRPD3D11EntryObservers d3d11 d3dcompiler)
    add_test(NAME D3D11EntryObserver COMMAND TRPD3D11EntryObserverTests)
    add_executable(TRPNeuralWorldContractTests tests/NeuralWorldContractTests.cpp)
    target_compile_features(TRPNeuralWorldContractTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPNeuralWorldContractTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPNeuralWorldContractTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/include" "${TRP_STREAMLINE_INCLUDE_DIR}")
    add_test(NAME NeuralWorldContract COMMAND TRPNeuralWorldContractTests)
    add_executable(TRPNeuralWorldStageTests tests/NeuralWorldStageTests.cpp)
    target_compile_features(TRPNeuralWorldStageTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPNeuralWorldStageTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPNeuralWorldStageTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME NeuralWorldStage COMMAND TRPNeuralWorldStageTests)
    add_executable(TRPSaveThumbnailTAATests tests/SaveThumbnailTAATests.cpp)
    target_compile_features(TRPSaveThumbnailTAATests PRIVATE cxx_std_23)
    target_include_directories(TRPSaveThumbnailTAATests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME SaveThumbnailTAA COMMAND TRPSaveThumbnailTAATests)
    add_executable(TRPSteadyPacingTests tests/SteadyPacingTests.cpp)
    target_compile_features(TRPSteadyPacingTests PRIVATE cxx_std_23)
    target_include_directories(TRPSteadyPacingTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME SteadyPacing COMMAND TRPSteadyPacingTests)
    add_executable(TRPXeFGModelBeatTests tests/XeFGModelBeatTests.cpp)
    target_compile_features(TRPXeFGModelBeatTests PRIVATE cxx_std_23)
    target_include_directories(TRPXeFGModelBeatTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME XeFGModelBeat COMMAND TRPXeFGModelBeatTests)

    # CPU/WARP cross-API ownership check: a pending input copy must block the
    # producer on the GPU timeline without blocking its CPU submission thread.
    add_executable(TRPXeFGInputReuseTests tests/xefg/XeFGInputReuseTests.cpp
        src/FrameGen/SourceDLSSGInterop.cpp src/FrameGen/D3D12StageTimer.cpp)
    target_compile_features(TRPXeFGInputReuseTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPXeFGInputReuseTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPXeFGInputReuseTests PRIVATE src)
    target_link_libraries(TRPXeFGInputReuseTests PRIVATE d3d11 d3d12 dxgi)
    add_test(NAME XeFGInputReuse COMMAND TRPXeFGInputReuseTests --warp)
    set_tests_properties(XeFGInputReuse PROPERTIES TIMEOUT 30)
    add_executable(TRPNeuralModelRateTests tests/NeuralModelRateTests.cpp)
    target_compile_features(TRPNeuralModelRateTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPNeuralModelRateTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPNeuralModelRateTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME NeuralModelRate COMMAND TRPNeuralModelRateTests)
    add_executable(TRPRenderDrawDataScanTests tests/RenderDrawDataScanTests.cpp)
    target_compile_features(TRPRenderDrawDataScanTests PRIVATE cxx_std_23)
    target_include_directories(TRPRenderDrawDataScanTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/compatibility/ImGuiCompat")
    add_test(NAME RenderDrawDataScan COMMAND TRPRenderDrawDataScanTests)
    add_test(NAME PascalPackagingInventory COMMAND ${Python3_EXECUTABLE} -I "${PROJECT_SOURCE_DIR}/tools/nr-runtime/test_pascal_inventory.py")
    add_test(NAME DlssgPascalPackaging COMMAND ${Python3_EXECUTABLE} -I "${PROJECT_SOURCE_DIR}/tools/dlssg-pascal/test_stage_pack.py")
    add_executable(TRPNeuralRuntimeSelectionTests tests/NeuralRuntimeSelectionTests.cpp)
    target_compile_features(TRPNeuralRuntimeSelectionTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPNeuralRuntimeSelectionTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPNeuralRuntimeSelectionTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME NeuralRuntimeSelection COMMAND TRPNeuralRuntimeSelectionTests)
    add_executable(TRPSourceCameraSelectionTests tests/SourceCameraSelectionTests.cpp)
    target_compile_features(TRPSourceCameraSelectionTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPSourceCameraSelectionTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPSourceCameraSelectionTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME SourceCameraSelection COMMAND TRPSourceCameraSelectionTests)
    add_executable(TRPSourceNvidiaFrameEvaluatorTests tests/SourceNvidiaFrameEvaluatorTests.cpp)
    target_compile_features(TRPSourceNvidiaFrameEvaluatorTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPSourceNvidiaFrameEvaluatorTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPSourceNvidiaFrameEvaluatorTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPSourceNvidiaFrameEvaluatorTests PRIVATE d3d11)
    add_test(NAME SourceNvidiaFrameEvaluation COMMAND TRPSourceNvidiaFrameEvaluatorTests)
    add_executable(TRPNativeWorldGuidesTests tests/NativeWorldGuidesTests.cpp src/UpscalerTextureHook.cpp)
    target_compile_features(TRPNativeWorldGuidesTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPNativeWorldGuidesTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPNativeWorldGuidesTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPNativeWorldGuidesTests PRIVATE d3d11 d3dcompiler dxguid)
    add_test(NAME NativeWorldGuides COMMAND TRPNativeWorldGuidesTests)
    set_tests_properties(NativeWorldGuides PROPERTIES TIMEOUT 30)
    add_executable(TRPRuntimeProfileTests tests/RuntimeProfileTests.cpp)
    add_executable(TRPHookSafetyTests tests/HookSafetyTests.cpp)
    target_compile_features(TRPHookSafetyTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPHookSafetyTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPHookSafetyTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPHookSafetyTests PRIVATE user32)
    add_test(NAME HookSafety COMMAND TRPHookSafetyTests)
    add_executable(TRPHookChainTests tests/HookChainTests.cpp)
    target_compile_features(TRPHookChainTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPHookChainTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPHookChainTests PRIVATE src)
    target_link_libraries(TRPHookChainTests PRIVATE ARPDetours TRPD3D11EntryObservers CommonLibSSE::CommonLibSSE)
    add_test(NAME HookChains COMMAND TRPHookChainTests)
    set_tests_properties(HookChains PROPERTIES TIMEOUT 15)
    target_compile_features(TRPRuntimeProfileTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPRuntimeProfileTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPRuntimeProfileTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPRuntimeProfileTests PRIVATE CommonLibSSE::CommonLibSSE)
    add_test(NAME RuntimeProfiles COMMAND TRPRuntimeProfileTests)
    add_executable(TRPRuntimeLayoutTests tests/RuntimeLayoutTests.cpp)
    target_compile_features(TRPRuntimeLayoutTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPRuntimeLayoutTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN ENABLE_COMMONLIBSSE_TESTING=1)
    target_include_directories(TRPRuntimeLayoutTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(TRPRuntimeLayoutTests PRIVATE CommonLibSSE::CommonLibSSE)
    foreach(runtime IN ITEMS 1.5.97 1.6.640 1.6.1170 1.6.1179 1.7.104)
        add_test(NAME RuntimeLayout-${runtime} COMMAND TRPRuntimeLayoutTests ${runtime})
    endforeach()

endif()

if(TRP_BUILD_COMPATIBILITY_TESTS)
    add_executable(TRPRenderLifecycleTests tests/RenderLifecycleTests.cpp)
    target_compile_features(TRPRenderLifecycleTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPRenderLifecycleTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_include_directories(TRPRenderLifecycleTests PRIVATE src)
    add_test(NAME RenderLifecycle COMMAND TRPRenderLifecycleTests)

    add_executable(TRPVulkanNRScheduleTests tests/VulkanNRScheduleTests.cpp)
    target_compile_features(TRPVulkanNRScheduleTests PRIVATE cxx_std_23)
    target_include_directories(TRPVulkanNRScheduleTests PRIVATE src)
    add_test(NAME VulkanNRSchedule COMMAND TRPVulkanNRScheduleTests)

    add_executable(TRPAMDReleaseAdmissionTests tests/AMDReleaseAdmissionTests.cpp src/FrameGen/AmdNeuralPass.cpp)
    target_compile_features(TRPAMDReleaseAdmissionTests PRIVATE cxx_std_23)
    target_compile_definitions(TRPAMDReleaseAdmissionTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    if(TRP_ENABLE_OPTIONAL_FEATURES)
        target_compile_definitions(TRPAMDReleaseAdmissionTests PRIVATE TRP_VENDOR_NEUTRAL_NR)
    endif()
    target_include_directories(TRPAMDReleaseAdmissionTests PRIVATE src)
    target_link_libraries(TRPAMDReleaseAdmissionTests PRIVATE d3d12 dxgi bcrypt gdi32)
    add_test(NAME AMDReleaseAdmission COMMAND TRPAMDReleaseAdmissionTests)
endif()

# Universal vendor-neutral NR engine and standalone checks.
if(TRP_ENABLE_NEURAL_RENDERING AND TRP_ENABLE_OPTIONAL_FEATURES)
    add_subdirectory(third_party/vknr)
    add_dependencies(ARPBaseline TRPVulkanNR)
    if(TRP_BUILD_COMPATIBILITY_TESTS)
        # Opt-in manual test: requires the user's model DLL, never bundled here.
        add_executable(TRPVulkanNRHostSmoke tests/VulkanNRHostSmoke.cpp src/FrameGen/VulkanNRHost.cpp src/FrameGen/FSRUpscaler.cpp
            src/FrameGen/SourceDLSSGInterop.cpp src/FrameGen/D3D12StageTimer.cpp
            src/FrameGen/NeuralRenderingFeatureSession.cpp src/FrameGen/NeuralRenderingModulePathHook.cpp
            src/FrameGen/NeuralAdmission.cpp src/FrameGen/NeuralRenderingRuntimeIdentity.cpp
            src/FrameGen/NeuralLaunchHook.cpp src/FrameGen/NeuralRuntimeKernelsNative.cpp src/FrameGen/NeuralRuntimeKernelPlan.cpp)
        target_compile_features(TRPVulkanNRHostSmoke PRIVATE cxx_std_23)
        target_compile_definitions(TRPVulkanNRHostSmoke PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN TRP_NR_VENDOR_BENCHMARK TRP_VENDOR_NEUTRAL_NR)
        target_include_directories(TRPVulkanNRHostSmoke PRIVATE tests/nr-peripheral src "${TRP_NGX_SDK_DIR}/include")
        target_link_libraries(TRPVulkanNRHostSmoke PRIVATE d3d11 d3d12 dxgi d3dcompiler bcrypt version "${TRP_NGX_LIB}")
        trp_target_neural_shaders(TRPVulkanNRHostSmoke)
        add_dependencies(TRPVulkanNRHostSmoke TRPVulkanNR)
        add_test(NAME VulkanNRUnchecked COMMAND TRPVulkanNRHostSmoke --unchecked)
        add_test(NAME VulkanNRHIPOwned COMMAND TRPVulkanNRHostSmoke --hip-owned)
        add_test(NAME VulkanNRProbeCache COMMAND TRPVulkanNRHostSmoke --probe-cache)
        add_executable(TRPVulkanNRBackgroundSmoke tests/VulkanNRBackgroundSmoke.cpp src/FrameGen/AmdNeuralPass.cpp
            src/FrameGen/SourceDLSSGNeuralRendering.cpp src/FrameGen/SourceDLSSGNeuralResolve.cpp
            src/FrameGen/NeuralObjectBlend.cpp src/FrameGen/NeuralObjectControl.cpp
            src/FrameGen/SourceDLSSGInterop.cpp src/FrameGen/D3D12StageTimer.cpp src/FrameGen/NeuralLaunchHook.cpp
            src/FrameGen/VulkanNRHost.cpp src/FrameGen/NeuralRenderingFeatureSession.cpp
            src/FrameGen/NeuralRenderingModulePathHook.cpp src/FrameGen/NeuralAdmission.cpp
            src/FrameGen/NeuralRenderingRuntimeIdentity.cpp src/FrameGen/NeuralRuntimeKernelsNative.cpp src/FrameGen/NeuralRuntimeKernelPlan.cpp)
        target_compile_features(TRPVulkanNRBackgroundSmoke PRIVATE cxx_std_23)
        target_compile_definitions(TRPVulkanNRBackgroundSmoke PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN TRP_NR_VENDOR_BENCHMARK TRP_VENDOR_NEUTRAL_NR)
        target_include_directories(TRPVulkanNRBackgroundSmoke PRIVATE tests/nr-peripheral src "${TRP_NGX_SDK_DIR}/include")
        target_link_libraries(TRPVulkanNRBackgroundSmoke PRIVATE d3d11 d3d12 dxgi d3dcompiler bcrypt gdi32 version "${TRP_NGX_LIB}")
        trp_target_neural_shaders(TRPVulkanNRBackgroundSmoke)
        add_dependencies(TRPVulkanNRBackgroundSmoke TRPVulkanNR)
    endif()
endif()
