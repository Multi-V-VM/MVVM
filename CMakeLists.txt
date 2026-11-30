cmake_minimum_required(VERSION 3.22)
project(MVVM LANGUAGES C CXX)

if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR
   CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
    message(FATAL_ERROR
        "The DWARF MVVM runtime requires GCC 16 or newer; "
        "configure with CC=gcc-16 CXX=g++-16")
endif()
# CMake 3.22 does not know the CXX26 feature level.  Pass the GCC 16
# dialect explicitly so every C++ target is nevertheless compiled as C++26.
add_compile_options(
    $<$<COMPILE_LANGUAGE:CXX>:-std=c++26>
    $<$<COMPILE_LANGUAGE:CXX>:-freflection>)

option(MVVM_BUILD_TCP_GATEWAY "Build the Linux sniffer TCP replay gateway" OFF)
if(MVVM_BUILD_TCP_GATEWAY)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "TCP replay gateway requires Linux")
    endif()
    find_path(PCAP_INCLUDE_DIR pcap/pcap.h REQUIRED)
    find_library(PCAP_LIBRARY pcap REQUIRED)
    add_executable(gateway_tcp_rr gateway/main.cpp gateway/tcp_rr.cpp)
    target_include_directories(gateway_tcp_rr PRIVATE ${PCAP_INCLUDE_DIR})
    target_link_libraries(gateway_tcp_rr PRIVATE ${PCAP_LIBRARY})
endif()
option(MVVM_BUILD_NVIDIA_CC "Build the production NVIDIA CC and tensor-wasm-jit backend" OFF)
if(MVVM_BUILD_NVIDIA_CC)
    find_package(CUDAToolkit REQUIRED)
    find_package(OpenSSL REQUIRED)
    find_library(MVVM_NVML_LIBRARY nvidia-ml HINTS "${CUDAToolkit_LIBRARY_DIR}/stubs" REQUIRED)
    add_subdirectory(gpu)
endif()
option(MVVM_BUILD_HETGPU "Build mvvm_hetgpu_runner: Wasm guests calling PTX on hetGPU's wgpu (Vulkan/Metal/DX12) backend" OFF)
set(MVVM_HETGPU_DIR "" CACHE PATH "hetGPU checkout providing hetgpu_wgpu (built with cargo)")
set(MVVM_HETGPU_LIBRARY "" CACHE FILEPATH "Prebuilt libhetgpu_wgpu.a; skips the cargo build")
include(CTest)
option(MVVM_BUILD_REFLECTION_TESTS "Build portable C++26 codec tests" ON)
if(BUILD_TESTING AND MVVM_BUILD_REFLECTION_TESTS)
    add_executable(mvvm_reflection_codec_test test/reflection_codec_test.cpp)
    target_include_directories(mvvm_reflection_codec_test PRIVATE include)
    add_test(NAME mvvm_reflection_codec COMMAND mvvm_reflection_codec_test)
endif()
option(MVVM_ENABLE_DWARF_RUNTIME
       "Build the C++26 reflection + DWARF runtime" ON)
option(MVVM_ENABLE_LEGACY_RUNTIME
       "Build the pre-DWARF WAMR-internal checkpoint implementation" OFF)

if(MVVM_ENABLE_DWARF_RUNTIME)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "The native DWARF runtime currently supports Linux. Set MVVM_ENABLE_DWARF_RUNTIME=OFF to build portable codec tests.")
    endif()
    add_subdirectory(dwarf)
endif()

if(NOT MVVM_ENABLE_LEGACY_RUNTIME)
    return()
endif()

option(MVVM_ENABLE_WASI_NN "Build the TensorFlow Lite WASI-NN backend" OFF)
option(MVVM_ENABLE_RDMA "Build the libibverbs/rdma-core transport" OFF)
option(MVVM_ENABLE_LEVEL_ZERO "Build Intel Level Zero GPU execution when its SDK is available" ON)
option(MVVM_ENABLE_HIP "Build AMD HIP GPU execution when ROCm is available" ON)
option(MVVM_ENABLE_TENSOR_WASM_JIT "Build the tensor-wasm-jit CUDA/PTX translator" ON)
option(MVVM_BUILD_TEST "Build focused MVVM integration tests" OFF)
if(LINUX)
    option(MVVM_ENABLE_CXL "Build Linux CXL/DAX checkpoint streams" ON)
else()
    option(MVVM_ENABLE_CXL "Build Linux CXL/DAX checkpoint streams" OFF)
endif()

find_path(MVVM_SPDLOG_INCLUDE_DIR spdlog/spdlog.h REQUIRED)
add_compile_definitions(SPDLOG_HEADER_ONLY=1 SPDLOG_USE_STD_FORMAT=1)
find_package(cxxopts REQUIRED)
# Some development machines have a stale /usr/local LLVMConfig.cmake.  Prefer
# the newest complete distro LLVM unless the caller selected LLVM_DIR.
if (UNIX AND NOT APPLE AND NOT LLVM_DIR)
    file(GLOB _MVVM_LLVM_CONFIG_DIRS LIST_DIRECTORIES true "/usr/lib/llvm-*/lib/cmake/llvm")
    list(SORT _MVVM_LLVM_CONFIG_DIRS COMPARE NATURAL ORDER DESCENDING)
    foreach (_MVVM_LLVM_CONFIG_DIR IN LISTS _MVVM_LLVM_CONFIG_DIRS)
        get_filename_component(_MVVM_LLVM_ROOT "${_MVVM_LLVM_CONFIG_DIR}/../../.." ABSOLUTE)
        if (EXISTS "${_MVVM_LLVM_ROOT}/bin/llvm-tblgen")
            set(LLVM_DIR "${_MVVM_LLVM_CONFIG_DIR}" CACHE PATH "LLVM CMake package directory")
            break()
        endif ()
    endforeach ()
endif ()
find_package(LLVM REQUIRED CONFIG)
include(CTest)
if (WIN32)
    set(WASI_SDK_DIR D:/wasi-sdk/)
else ()
    set(WASI_SDK_DIR /opt/wasi-sdk/)
endif ()

if (APPLE)
    set(WAMR_BUILD_LIB_PTHREAD 1)
    set(WAMR_BUILD_LIB_PTHREAD_SEMAPHORE 1)
    set(WAMR_BUILD_LIB_WASI_THREADS 1)
    set(WAMR_BUILD_THREAD_MGR 1)
    set(WAMR_BUILD_PLATFORM "darwin")
    if (CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)")
        set(BLAS_LIBRARIES /opt/homebrew/opt/openblas/lib/libopenblas.0.dylib)
    else ()
        set(BLAS_LIBRARIES /usr/local/opt/openblas/lib/libopenblas.0.dylib)
    endif ()
    find_path(BLAS_INCLUDE_DIRS cblas.h
            /opt/homebrew/opt/openblas/include
            /usr/local/opt/openblas/include
            $ENV{BLAS_HOME}/include)
    message(${BLAS_INCLUDE_DIRS})
    add_compile_options(-D_GLIBCXX_USE_CXX11_ABI=0)
elseif (LINUX)
    set(WAMR_BUILD_PLATFORM "linux-tdx")
    set(WAMR_BUILD_LIB_PTHREAD 1)
    set(WAMR_BUILD_LIB_PTHREAD_SEMAPHORE 1)
    set(WAMR_BUILD_LIB_WASI_THREADS 1)
    set(WAMR_BUILD_THREAD_MGR 1)
    find_package(BLAS REQUIRED)
    set(BLAS_LIBRARIES BLAS::BLAS)
    if(MVVM_ENABLE_RDMA)
        find_path(MVVM_IBVERBS_INCLUDE_DIR infiniband/verbs.h REQUIRED)
        find_path(MVVM_RDMACM_INCLUDE_DIR rdma/rdma_cma.h REQUIRED)
        find_library(MVVM_IBVERBS_LIBRARY ibverbs REQUIRED)
        find_library(MVVM_RDMACM_LIBRARY rdmacm REQUIRED)
        list(APPEND BLAS_LIBRARIES ${MVVM_IBVERBS_LIBRARY} ${MVVM_RDMACM_LIBRARY})
        add_compile_definitions(MVVM_ENABLE_RDMA=1)
    endif()
    find_path(BLAS_INCLUDE_DIRS cblas.h
            /usr/include
            /usr/local/include
            /opt/OpenBLAS/include/
            $ENV{BLAS_HOME}/include)
    message(${BLAS_INCLUDE_DIRS})
    # set(WIN_EXTRA_LIBS ibverbs rdmacm)
else ()
    set(WAMR_BUILD_PLATFORM "windows")
    set(WAMR_BUILD_LIB_PTHREAD 1)
    set(WAMR_BUILD_LIB_WASI_THREADS 1)
    set(WAMR_BUILD_THREAD_MGR 1)
    set(WAMR_BUILD_LIBC_UVWASI 1)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "")
    set(CMAKE_GENERATOR_PLATFORM "")
    set(CMAKE_CXX_FLAGS "/MD /EHsc /DNOMINMAX")
    find_library(DETOURS_LIBRARY detours REQUIRED)
    find_path(DETOURS_INCLUDE_DIRS "detours/detours.h")
    find_library(DETOURS_LIBRARY detours REQUIRED)
    set(WIN_EXTRA_LIBS uvwasi_a msvcrt.lib libcmt.lib ${DETOURS_LIBRARY} uv_a ws2_32)
    include_directories(${DETOURS_INCLUDE_DIRS})
if(MVVM_BUILD_TEST)
    set(BLAS_LIBRARIES "C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v12.1/lib/x64/cublas.lib" "C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v12.1/lib/x64/cudart.lib")
    set(BLAS_INCLUDE_DIRS "C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA/v12.1/include/")
endif()
endif ()

if ("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
    add_compile_options(-fdiagnostics-color=always)
elseif ("${CMAKE_CXX_COMPILER_ID}" STREQUAL "Clang")
    add_compile_options(-fcolor-diagnostics)
endif ()

# Set WAMR_BUILD_TARGET, currently values supported:
# "X86_64", "AMD_64", "X86_32", "AARCH64[sub]", "ARM[sub]", "THUMB[sub]",
# "MIPS", "XTENSA", "RISCV64[sub]", "RISCV32[sub]"
if (NOT DEFINED WAMR_BUILD_TARGET)
    if (CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)")
        set(WAMR_BUILD_TARGET "AARCH64")
    elseif (CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
        set(WAMR_BUILD_TARGET "RISCV64")
    else ()
        # Build as X86_64 by default in 64-bit platform
        set(WAMR_BUILD_TARGET "X86_64")
    endif ()
endif ()

if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif ()

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_definitions(-DSPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_DEBUG)
else()
    add_definitions(-DSPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO)
endif()

set(WAMR_BUILD_INTERP 1)
set(WAMR_BUILD_AOT 1)
set(WAMR_BUILD_JIT 0)
set(WAMR_BUILD_DEBUG_INTERP 0)
set(WAMR_BUILD_DEBUG_AOT 0)
set(WAMR_BUILD_FAST_JIT 0)
if(MVVM_ENABLE_WASI_NN AND NOT WIN32)
    set(WAMR_BUILD_WASI_NN 1)
    set(WAMR_BUILD_WASI_NN_ENABLE_GPU 1)
else()
    set(WAMR_BUILD_WASI_NN 0)
    set(WAMR_BUILD_WASI_NN_ENABLE_GPU 0)
endif()
set(WAMR_BUILD_LIBC_BUILTIN 1)
set(WAMR_BUILD_LIBC_WASI 1)
set(WAMR_BUILD_DUMP_CALL_STACK 1)
set(WAMR_BUILD_FAST_INTERP 0)
set(WAMR_BUILD_SHARED_MEMORY 1)
set(WAMR_BUILD_BULK_MEMORY 1)
set(WAMR_BUILD_REF_TYPES 1)
set(WAMR_BUILD_SIMD 1)
set(WAMR_BUILD_CUSTOM_NAME_SECTION 1)
set(WAMR_BUILD_CHECKPOINT_RESTORE 1)
set(WAMR_DISABLE_HW_BOUND_CHECK 1)

if(APPLE)
    set(CMAKE_SHARED_LINKER_FLAGS "-Wl,-U,_get_ext_lib_export_apis")
endif()
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS}")

set(CMAKE_MACOSX_RPATH True)

set(WAMR_ROOT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/lib/wasm-micro-runtime)

include(${WAMR_ROOT_DIR}/build-scripts/runtime_lib.cmake)
add_library(vmlib STATIC ${WAMR_RUNTIME_LIB_SOURCE})

include(${SHARED_DIR}/utils/uncommon/shared_uncommon.cmake)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/lib/wasm-micro-runtime/core/iwasm/aot ${BLAS_INCLUDE_DIRS} ${MVVM_SPDLOG_INCLUDE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/lib/libcrafter/libcrafter/)

if(NOT WIN32)
    # s2n-tls is not compatible with Windows
    set(BUILD_TESTING OFF CACHE BOOL "Disable s2n-tls tests" FORCE)
    add_subdirectory(lib/s2n-tls)
endif()

if (MVVM_BUILD_BENCH)
    add_subdirectory(bench)
    add_subdirectory(test)
    add_subdirectory(examples)
endif()

find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(zstd REQUIRED)

file(GLOB_RECURSE SOURCE_FILES src/wamr*.cpp)
if(NOT MVVM_ENABLE_CXL)
    list(FILTER SOURCE_FILES EXCLUDE REGEX "/wamr_cxl_stream\\.cpp$")
endif()
add_library(MVVM_export STATIC ${SOURCE_FILES} ${UNCOMMON_SHARED_SOURCE})
if(MVVM_BUILD_NVIDIA_CC)
    target_compile_definitions(MVVM_export PRIVATE MVVM_ENABLE_NVIDIA_CC=1)
    target_link_libraries(MVVM_export CUDA::cuda_driver ${MVVM_NVML_LIBRARY} OpenSSL::Crypto)
endif()
set_target_properties(vmlib MVVM_export PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_definitions(MVVM_export PRIVATE MVVM_EXPORT_EXPORTS)
if(MVVM_ENABLE_CXL)
    target_compile_definitions(MVVM_export PUBLIC MVVM_ENABLE_CXL=1)
    if(MVVM_BUILD_TEST)
        add_executable(mvvm_cxl_fork_stream_test
            test/cxl_fork_stream_test.cpp
            src/wamr_cxl_stream.cpp
            src/wamr_memory_instance.cpp)
        target_include_directories(mvvm_cxl_fork_stream_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include")
        add_test(NAME mvvm_cxl_fork_stream COMMAND mvvm_cxl_fork_stream_test)
    endif()
endif()
set(MVVM_JS_BACKENDS core)
if(MVVM_ENABLE_TENSOR_WASM_JIT)
    find_program(MVVM_CARGO_EXECUTABLE cargo REQUIRED)
    set(MVVM_TENSOR_WASM_JIT_MANIFEST
        "${CMAKE_CURRENT_SOURCE_DIR}/rust/tensor-wasm-jit/Cargo.toml")
    set(MVVM_TENSOR_WASM_JIT_TARGET_DIR
        "${CMAKE_CURRENT_BINARY_DIR}/tensor-wasm-jit-target")
    set(MVVM_TENSOR_WASM_JIT_LIBRARY
        "${MVVM_TENSOR_WASM_JIT_TARGET_DIR}/release/${CMAKE_STATIC_LIBRARY_PREFIX}tensor_wasm_jit${CMAKE_STATIC_LIBRARY_SUFFIX}")
    file(GLOB_RECURSE MVVM_TENSOR_WASM_JIT_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/rust/tensor-wasm-jit/src/*.rs")
    add_custom_command(
        OUTPUT "${MVVM_TENSOR_WASM_JIT_LIBRARY}"
        COMMAND "${MVVM_CARGO_EXECUTABLE}" build --locked --release
                --features cuda-oxide-backend
                --manifest-path "${MVVM_TENSOR_WASM_JIT_MANIFEST}"
                --target-dir "${MVVM_TENSOR_WASM_JIT_TARGET_DIR}"
        DEPENDS
            "${MVVM_TENSOR_WASM_JIT_MANIFEST}"
            "${CMAKE_CURRENT_SOURCE_DIR}/rust/tensor-wasm-jit/Cargo.lock"
            ${MVVM_TENSOR_WASM_JIT_SOURCES}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Compiling the MVVM tensor-wasm-jit fork with cuda-oxide-backend"
        VERBATIM)
    add_custom_target(mvvm_tensor_wasm_jit_build DEPENDS "${MVVM_TENSOR_WASM_JIT_LIBRARY}")
    add_library(mvvm_tensor_wasm_jit STATIC IMPORTED GLOBAL)
    set_target_properties(mvvm_tensor_wasm_jit PROPERTIES
        IMPORTED_LOCATION "${MVVM_TENSOR_WASM_JIT_LIBRARY}")
    add_dependencies(mvvm_tensor_wasm_jit mvvm_tensor_wasm_jit_build)
    add_dependencies(MVVM_export mvvm_tensor_wasm_jit_build)
    target_compile_definitions(MVVM_export PRIVATE MVVM_ENABLE_TENSOR_WASM_JIT=1)
    target_link_libraries(MVVM_export mvvm_tensor_wasm_jit)
    if(MVVM_BUILD_TEST)
        add_executable(mvvm_tensor_wasm_jit_integration_test
            test/wasm_to_gpu_translator_integration_test.cpp
            src/wamr_wasm_to_gpu_translator.cpp)
        target_compile_definitions(mvvm_tensor_wasm_jit_integration_test PRIVATE
            MVVM_ENABLE_TENSOR_WASM_JIT=1)
        target_include_directories(mvvm_tensor_wasm_jit_integration_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(mvvm_tensor_wasm_jit_integration_test PRIVATE
            mvvm_tensor_wasm_jit ${CMAKE_DL_LIBS})
        add_test(NAME mvvm_tensor_wasm_jit_integration
                 COMMAND mvvm_tensor_wasm_jit_integration_test)
    endif()
    list(APPEND MVVM_JS_BACKENDS tensor_wasm_jit)
endif()
if(MVVM_ENABLE_WASI_NN)
    target_compile_definitions(MVVM_export PUBLIC WAMR_BUILD_WASI_NN=1)
    list(APPEND MVVM_JS_BACKENDS wasi_nn)
endif()
if(MVVM_ENABLE_LEVEL_ZERO AND UNIX AND NOT APPLE)
    find_path(MVVM_LEVEL_ZERO_INCLUDE_DIR level_zero/ze_api.h)
    find_library(MVVM_LEVEL_ZERO_LIBRARY NAMES ze_loader)
    if(MVVM_LEVEL_ZERO_INCLUDE_DIR AND MVVM_LEVEL_ZERO_LIBRARY)
        target_compile_definitions(MVVM_export PRIVATE MVVM_ENABLE_LEVEL_ZERO=1)
        target_include_directories(MVVM_export PRIVATE ${MVVM_LEVEL_ZERO_INCLUDE_DIR})
        target_link_libraries(MVVM_export ${MVVM_LEVEL_ZERO_LIBRARY})
        list(APPEND MVVM_JS_BACKENDS level_zero)
        message(STATUS "Intel Level Zero GPU backend enabled")
    else()
        message(STATUS "Intel Level Zero GPU backend disabled (install libze-dev/level-zero-dev)")
    endif()
endif()
if(MVVM_ENABLE_HIP AND UNIX AND NOT APPLE)
    find_path(MVVM_HIP_INCLUDE_DIR hip/hip_runtime_api.h PATH_SUFFIXES include)
    find_library(MVVM_HIP_LIBRARY NAMES amdhip64)
    if(MVVM_HIP_INCLUDE_DIR AND MVVM_HIP_LIBRARY)
        target_compile_definitions(MVVM_export PRIVATE MVVM_ENABLE_HIP=1 __HIP_PLATFORM_AMD__=1)
        target_include_directories(MVVM_export PRIVATE ${MVVM_HIP_INCLUDE_DIR})
        target_link_libraries(MVVM_export ${MVVM_HIP_LIBRARY})
        list(APPEND MVVM_JS_BACKENDS hip)
        message(STATUS "AMD HIP GPU backend enabled")
    else()
        message(STATUS "AMD HIP GPU backend disabled (install libamdhip64-dev/ROCm)")
    endif()
endif()
add_executable(MVVM_restore src/restore.cpp ${UNCOMMON_SHARED_SOURCE})
add_executable(MVVM_checkpoint src/checkpoint.cpp ${UNCOMMON_SHARED_SOURCE})
if(NOT WIN32)
    # Profile tool uses Unix-specific features
    add_executable(MVVM_profile src/profile.cpp ${UNCOMMON_SHARED_SOURCE})
endif()
include_directories(${LLVM_INCLUDE_DIRS} ${s2n_SOURCE_DIR}/api)
add_definitions(${LLVM_DEFINITIONS})

# Get LLVM components
llvm_map_components_to_libnames(llvm_libs Support Core IRReader)

if(WIN32)
    # Windows specific libraries
    target_link_libraries(MVVM_export ${BLAS_LIBRARIES} ${OPENSSL_CRYPTO_LIBRARY} ${OPENSSL_SSL_LIBRARY} ZLIB::ZLIB $<IF:$<TARGET_EXISTS:zstd::libzstd_shared>,zstd::libzstd_shared,zstd::libzstd_static>)
    target_link_libraries(MVVM_restore ${llvm_libs} cxxopts::cxxopts ${BLAS_LIBRARIES} MVVM_export vmlib ${WIN_EXTRA_LIBS})
    target_link_libraries(MVVM_checkpoint ${llvm_libs} cxxopts::cxxopts ${BLAS_LIBRARIES} MVVM_export vmlib ${WIN_EXTRA_LIBS})
else()
    # Non-Windows platforms
    target_link_libraries(MVVM_export ${BLAS_LIBRARIES} ${OPENSSL_CRYPTO_LIBRARY} ${OPENSSL_SSL_LIBRARY} ZLIB::ZLIB zstd dl)
    set(_MVVM_OPTIONAL_WASI_NN_LIBS)
    if(MVVM_ENABLE_WASI_NN)
        list(APPEND _MVVM_OPTIONAL_WASI_NN_LIBS tensorflow-lite)
    endif()
    target_link_libraries(MVVM_restore ${LLVM_LIBRARIES} cxxopts::cxxopts ${BLAS_LIBRARIES} MVVM_export vmlib s2n ${_MVVM_OPTIONAL_WASI_NN_LIBS})
    target_link_libraries(MVVM_checkpoint ${LLVM_LIBRARIES} cxxopts::cxxopts ${BLAS_LIBRARIES} MVVM_export vmlib s2n ${_MVVM_OPTIONAL_WASI_NN_LIBS})
    target_link_libraries(MVVM_profile ${LLVM_LIBRARIES} cxxopts::cxxopts ${BLAS_LIBRARIES} MVVM_export vmlib s2n ${_MVVM_OPTIONAL_WASI_NN_LIBS})
    set(_MVVM_JS_LINK_LIBS ${LLVM_LIBRARIES} ${BLAS_LIBRARIES} MVVM_export vmlib s2n ${_MVVM_OPTIONAL_WASI_NN_LIBS})
    set(MVVM_JS_LIBRARY_TARGETS)
    function(add_mvvm_js_library target output_name backend_name)
        add_library(${target} SHARED src/mvvm_js_api.cpp)
        target_compile_definitions(${target} PRIVATE MVVM_JS_BACKEND_NAME="${backend_name}")
        target_link_libraries(${target} PRIVATE ${_MVVM_JS_LINK_LIBS})
        set_target_properties(${target} PROPERTIES OUTPUT_NAME "${output_name}" POSITION_INDEPENDENT_CODE ON)
        set(MVVM_JS_LIBRARY_TARGETS ${MVVM_JS_LIBRARY_TARGETS} ${target} PARENT_SCOPE)
    endfunction()
    add_mvvm_js_library(MVVM_js_default MVVM default)
    foreach(_MVVM_JS_BACKEND IN LISTS MVVM_JS_BACKENDS)
        add_mvvm_js_library(MVVM_js_${_MVVM_JS_BACKEND} MVVM_${_MVVM_JS_BACKEND} ${_MVVM_JS_BACKEND})
    endforeach()
    add_custom_target(MVVM_js_libraries DEPENDS ${MVVM_JS_LIBRARY_TARGETS})
endif()
add_definitions(-DCXXOPTS_NO_RTTI=1)
