cmake_minimum_required(VERSION 3.21)
project(TRPDlssgPascalProbe LANGUAGES CXX)
set(TRP_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")
add_executable(TRPDlssgPascalProbe Probe.cpp
    ${TRP_ROOT}/src/FrameGen/DlssgPascal.cpp
    ${TRP_ROOT}/src/FrameGen/DlssgPascalCompose.cpp
    ${TRP_ROOT}/extern/dlssg-turing/extern/RTX40MFG/midpoint_fix.cpp
    ${TRP_ROOT}/extern/dlssg-turing/extern/RTX40MFG/dlssg_provider_policy.cpp
    ${TRP_ROOT}/src/FrameGen/NgxModulePathHook.cpp
    ${TRP_ROOT}/src/FrameGen/NeuralAdmission.cpp
    ${TRP_ROOT}/src/FrameGen/NeuralRenderingRuntimeIdentity.cpp
    ${TRP_ROOT}/src/FrameGen/NeuralRuntimeKernelPlan.cpp
    ${TRP_ROOT}/src/FrameGen/SourceDLSSGInterop.cpp
    ${TRP_ROOT}/src/FrameGen/D3D12StageTimer.cpp)
target_compile_features(TRPDlssgPascalProbe PRIVATE cxx_std_23)
target_compile_definitions(TRPDlssgPascalProbe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN TRP_NR_VENDOR_BENCHMARK TRP_DLSSG_PASCAL_PROBE)
target_include_directories(TRPDlssgPascalProbe PRIVATE ${TRP_ROOT}/tests/nr-peripheral ${TRP_ROOT}/src
    "$ENV{TRP_DEPENDENCY_ROOT}/Streamline/include" "$ENV{TRP_DEPENDENCY_ROOT}/Streamline/external/ngx-sdk/include")
target_link_libraries(TRPDlssgPascalProbe PRIVATE d3d11 d3d12 dxgi d3dcompiler bcrypt version gdi32 advapi32)
