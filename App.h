// App.h
// "App" layer — code that's shared between the sim host (playground.cpp)
// and the Pico-SDK firmware host (firmware/main.cpp). Holds the engine
// instance, menu items + views, and the helpers that build and drive
// them. Host-specific code stays in the host's own .cpp:
//   sim host       — ImGui windows, GLFW/OpenGL, PortAudio audition,
//                    file-based persistence, keyboard handling.
//   firmware host  — SSD1306 driver, button polling, GPIO triggers,
//                    flash-based persistence.
//
// Empty for now — populated incrementally as code is extracted from
// playground.cpp. Once extraction is complete, playground.cpp will
// #include "App.h" instead of owning the shared state directly.

#pragma once
