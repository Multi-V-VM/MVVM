# Cross toolchain for the unkernel guest (Linux/aarch64), e.g.
#   cmake -S wasix -B build-wasix-a64 \
#     -DCMAKE_TOOLCHAIN_FILE=wasix/toolchain-aarch64-linux-gnu.cmake \
#     -DMVVM_WASIX_STATIC=ON
# Override the compiler with -DCMAKE_C_COMPILER=... if yours is named
# differently.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

if(NOT CMAKE_C_COMPILER)
    find_program(MVVM_AARCH64_CC
        NAMES aarch64-linux-gnu-gcc-16 aarch64-linux-gnu-gcc-15
              aarch64-linux-gnu-gcc-14 aarch64-linux-gnu-gcc
        REQUIRED)
    set(CMAKE_C_COMPILER "${MVVM_AARCH64_CC}")
endif()

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
