# With PICO_SDK_PATH set: cmake -B ../build/flash -G Ninja && cmake --build ../build/flash
# For an RP2350 add -DPICO_BOARD=pico2, and -DPICO_PLATFORM=rp2350-riscv for its RISC-V cores
cmake_minimum_required(VERSION 3.20)
include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)
project(flash C CXX ASM)
pico_sdk_init()
add_executable(flash main.c)
target_link_libraries(flash pico_stdlib pico_multicore)
