// firmware/Ssd1306.h
// Thin SSD1306 I2C driver — packs a seq::FakeOled framebuffer (128x64,
// 1 byte per pixel) into the display's native page format (1024 bytes,
// 8 rows per "page") and pushes it over the wire.
//
// Default address is 0x3C — the common 4-pin SSD1306 module wiring.
// I2C bus + pin assignment is the caller's job (set up i2c_inst_t and
// GPIO pin mux before calling Init).

#pragma once
#include "hardware/i2c.h"
#include "FakeOled.h"
#include <cstddef>
#include <cstdint>

class Ssd1306 {
 public:
  Ssd1306(i2c_inst_t* i2c, uint8_t addr = 0x3C) : i2c_(i2c), addr_(addr) {}

  // Run the SSD1306 power-on init sequence. Call once after the I2C
  // bus is set up and the display is powered.
  void Init();

  // Pack `oled` into the display's page format and write the whole
  // 128x64 frame to GDDRAM. Blocks until the I2C transfer completes —
  // ~30 ms at 100 kHz, ~7 ms at 400 kHz.
  void Push(const seq::FakeOled& oled);

 private:
  i2c_inst_t* i2c_;
  uint8_t     addr_;
  uint8_t     packed_[1024];   // 128 columns * 8 pages

  // Send one or more command bytes (control byte 0x00 prefix).
  void Cmd(uint8_t c);
  void Cmds(const uint8_t* cmds, size_t n);
};
