# mvvm_wasix: WASIX (wasix_32v1 + wasi-threads) runner on MVVM's WAMR, and
# the PID-1 init used on unkernel guests. Builds standalone
#   cmake -S wasix -B build-wasix
# or from the top level with -DMVVM_ENABLE_WASIX_RUNNER=ON.
cmake_minimum_required(VERSION 3.14)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(mvvm_wasix C ASM)
endif()

option(MVVM_WASIX_STATIC "Link mvvm_wasix statically (needed for initramfs use)" OFF)
option(MVVM_WASIX_SIMD "Enable wasm SIMD (the fast interpreter fetches SIMDe)" ON)

get_filename_component(MVVM_WASIX_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

if(NOT DEFINED WAMR_BUILD_TARGET)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)")
        set(WAMR_BUILD_TARGET "AARCH64")
    elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
        set(WAMR_BUILD_TARGET "RISCV64_LP64D")
    else()
        set(WAMR_BUILD_TARGET "X86_64")
    endif()
endif()

set(WAMR_BUILD_PLATFORM "linux")
set(WAMR_BUILD_INTERP 1)
set(WAMR_BUILD_FAST_INTERP 1)
set(WAMR_BUILD_AOT 1)
set(WAMR_BUILD_JIT 0)
set(WAMR_BUILD_FAST_JIT 0)
# the shim replaces both WAMR libcs
set(WAMR_BUILD_LIBC_BUILTIN 0)
set(WAMR_BUILD_LIBC_WASI 0)
set(WAMR_BUILD_LIB_WASI_THREADS 1)
set(WAMR_BUILD_BULK_MEMORY 1)
set(WAMR_BUILD_REF_TYPES 1)
if(MVVM_WASIX_SIMD)
    set(WAMR_BUILD_SIMD 1)
else()
    set(WAMR_BUILD_SIMD 0)
endif()
set(WAMR_BUILD_MULTI_MODULE 0)
# Software bounds checks: matches wamrc --bounds-checks=1 and keeps WAMR
# away from SIGSEGV/SIGBUS handlers, which emulated CPUs handle poorly.
set(WAMR_DISABLE_HW_BOUND_CHECK 1)
# The shim forwards signals itself; WAMR's wakeup signal would race it.
set(WAMR_DISABLE_WAKEUP_BLOCKING_OP 1)

set(WAMR_ROOT_DIR "${MVVM_WASIX_ROOT}/lib/wasm-micro-runtime")
include("${WAMR_ROOT_DIR}/build-scripts/runtime_lib.cmake")

# Native stacks: guest worker threads get 16 MiB and the guest main thread
# (created by mvvm_wasix, 256 MiB by default) may use up to 256 MiB before
# WAMR reports a native stack overflow.
add_definitions(
    "-DAPP_THREAD_STACK_SIZE_DEFAULT=(16*1024*1024)"
    "-DAPP_THREAD_STACK_SIZE_MIN=(24*1024)"
    "-DAPP_THREAD_STACK_SIZE_MAX=(256*1024*1024)")

add_library(mvvm_wasix_wamr STATIC ${WAMR_RUNTIME_LIB_SOURCE})

add_executable(mvvm_wasix
    "${CMAKE_CURRENT_SOURCE_DIR}/mvvm_wasix.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/wasix_shim.c")
set_target_properties(mvvm_wasix PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
target_include_directories(mvvm_wasix PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(mvvm_wasix PRIVATE mvvm_wasix_wamr pthread m dl)
if(MVVM_WASIX_STATIC)
    target_link_options(mvvm_wasix PRIVATE -static)
endif()
install(TARGETS mvvm_wasix RUNTIME DESTINATION bin)
