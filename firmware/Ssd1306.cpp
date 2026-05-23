// firmware/Ssd1306.cpp — see Ssd1306.h.

#include "Ssd1306.h"

namespace {
constexpr uint8_t kCtrlCmd  = 0x00;   // Control byte: stream of commands
constexpr uint8_t kCtrlData = 0x40;   // Control byte: stream of data
}  // namespace

void Ssd1306::Cmd(uint8_t c) {
  const uint8_t buf[2] = { kCtrlCmd, c };
  i2c_write_blocking(i2c_, addr_, buf, 2, false);
}

void Ssd1306::Cmds(const uint8_t* cmds, size_t n) {
  for (size_t i = 0; i < n; ++i) Cmd(cmds[i]);
}

void Ssd1306::Init() {
  // Canonical 128x64 SSD1306 power-on sequence. See SSD1306 datasheet
  // section 9 ("Application examples") and the Adafruit reference
  // driver for the rationale behind each value.
  static constexpr uint8_t kInit[] = {
    0xAE,                   // Display OFF
    0xD5, 0x80,             // Set display clock divide / oscillator freq
    0xA8, 0x3F,             // Set multiplex ratio: 1/64 duty
    0xD3, 0x00,             // Display offset = 0
    0x40,                   // Display start line = 0
    0x8D, 0x14,             // Enable charge pump (internal VCC)
    0x20, 0x00,             // Memory addressing mode: horizontal
    0xA1,                   // Segment remap (column 127 -> SEG0)
    0xC8,                   // COM output scan direction: remapped
    0xDA, 0x12,             // COM pins hardware config (alternative, no remap)
    0x81, 0xCF,             // Contrast
    0xD9, 0xF1,             // Pre-charge period
    0xDB, 0x40,             // V-COMH deselect level
    0xA4,                   // Display follows RAM (not all-on)
    0xA6,                   // Normal (non-inverted)
    0x2E,                   // Deactivate scroll
    0xAF,                   // Display ON
  };
  Cmds(kInit, sizeof(kInit));
}

void Ssd1306::Push(const seq::FakeOled& oled) {
  // Pack the 128x64 framebuffer into the SSD1306's page format.
  // Each output byte covers 8 vertical pixels in one column: bit 0 is
  // the top pixel (y = page*8), bit 7 the bottom (y = page*8 + 7).
  for (int p = 0; p < 8; ++p) {
    for (int x = 0; x < 128; ++x) {
      uint8_t b = 0;
      for (int row = 0; row < 8; ++row) {
        const int y = p * 8 + row;
        if (oled.buf[y * 128 + x]) b |= static_cast<uint8_t>(1u << row);
      }
      packed_[p * 128 + x] = b;
    }
  }

  // Set the column + page address window to the whole display, then
  // stream the packed framebuffer as one data write.
  static constexpr uint8_t kWindow[] = {
    0x21, 0, 127,           // Column address: start 0, end 127
    0x22, 0,   7,           // Page address: start 0, end 7
  };
  Cmds(kWindow, sizeof(kWindow));

  uint8_t hdr_and_data[1 + sizeof(packed_)];
  hdr_and_data[0] = kCtrlData;
  for (size_t i = 0; i < sizeof(packed_); ++i)
    hdr_and_data[1 + i] = packed_[i];
  i2c_write_blocking(i2c_, addr_, hdr_and_data, sizeof(hdr_and_data), false);
}
