# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.2.0)
set(toolchainVersion 14_2_Rel1)
set(picotoolVersion 2.2.0-a4)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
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

# Phase 6 target: full sequencer firmware — links the shared App layer
# and the engine sources from the repo root so the menu / playback /
# polyphony / persistence behave identically to the sim.
add_executable(seq_firmware
  # Firmware host
  main.cpp
  Ssd1306.cpp
  Buttons.cpp
  # Shared App layer (one copy of the menu + view + state code, with
  # the sim's playground.cpp as the other host).
  ../App.cpp
  # Engine
  ../Voice.cpp
  ../Sequencer.cpp
  ../Menu.cpp
)

# Engine + App headers (Voice.h, Sequencer.h, Menu.h, Scales.h,
# FakeOled.h, App.h) live at the repo root.
target_include_directories(seq_firmware PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)

target_link_libraries(seq_firmware
  pico_stdlib
  hardware_i2c
)

# USB CDC serial for printf — handy when bringing up new hardware.
# Disable UART to free GPIO 0/1 for buttons / other uses.
pico_enable_stdio_usb(seq_firmware  1)
pico_enable_stdio_uart(seq_firmware 0)

# Generate .uf2 / .hex / .bin / .map alongside the .elf.
pico_add_extra_outputs(seq_firmware)
