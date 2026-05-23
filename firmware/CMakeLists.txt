# firmware/CMakeLists.txt
# Build the Pico-SDK firmware host for the generative sequencer.
#
# Prereqs (one-time):
#   1. ARM toolchain:   brew install --cask gcc-arm-embedded
#   2. CMake:           brew install cmake
#   3. Pico SDK:        git clone -b master https://github.com/raspberrypi/pico-sdk
#                       cd pico-sdk && git submodule update --init
#                       export PICO_SDK_PATH=$PWD       # add to ~/.zshrc
#
# Build:
#   cd firmware
#   mkdir -p build && cd build
#   cmake .. -DPICO_BOARD=pico2
#   make
#
# Flash:
#   Hold BOOTSEL on the Pico, plug it in, drag seq_firmware.uf2 onto
#   the RPI-RP2 mass-storage device that mounts.

cmake_minimum_required(VERSION 3.13)

# Default board: Raspberry Pi Pico 2 (RP2350). Override with
# `cmake -DPICO_BOARD=pico` for the original RP2040 Pico.
if(NOT DEFINED PICO_BOARD)
  set(PICO_BOARD pico2 CACHE STRING "Pico board type")
endif()

# Pull in the Pico SDK (resolves PICO_SDK_PATH from env or fetches from
# git as a fallback).
include(pico_sdk_import.cmake)

project(seq_firmware C CXX ASM)
set(CMAKE_C_STANDARD   11)
set(CMAKE_CXX_STANDARD 17)

pico_sdk_init()

# Phase 3 target: blink the onboard LED to prove the toolchain works.
# Phases 4+ will add the SSD1306 driver, button polling, and link the
# shared App + engine sources from the repo root.
add_executable(seq_firmware
  main.cpp
)

target_link_libraries(seq_firmware
  pico_stdlib
)

# USB CDC serial for printf — handy when bringing up new hardware.
# Disable UART to free GPIO 0/1 for buttons / other uses.
pico_enable_stdio_usb(seq_firmware  1)
pico_enable_stdio_uart(seq_firmware 0)

# Generate .uf2 / .hex / .bin / .map alongside the .elf.
pico_add_extra_outputs(seq_firmware)
