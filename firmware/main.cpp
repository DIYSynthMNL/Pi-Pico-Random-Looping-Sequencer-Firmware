// firmware/main.cpp
// Phase 4: OLED first light. Boots, sets up I2C, runs the SSD1306 init
// sequence, then loops drawing a test pattern into a FakeOled buffer
// and pushing it to the display. Confirms the panel + driver work.
//
// Pin assignment (Pico 2 default I2C0):
//   GPIO 4  → SDA
//   GPIO 5  → SCL
// The SSD1306 module also needs 3.3 V (or 5 V on tolerant boards) and
// ground. Default I2C address 0x3C.

#include "pico/stdlib.h"
#include "hardware/i2c.h"

#include "FakeOled.h"
#include "Ssd1306.h"

namespace {
constexpr uint  kI2cBaud      = 400 * 1000;   // 400 kHz fast-mode
constexpr uint  kSdaPin       = 4;
constexpr uint  kSclPin       = 5;
constexpr uint8_t kOledAddr   = 0x3C;
}  // namespace

int main() {
  stdio_init_all();
  gpio_init(PICO_DEFAULT_LED_PIN);
  gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);

  // I2C bus for the OLED.
  i2c_init(i2c0, kI2cBaud);
  gpio_set_function(kSdaPin, GPIO_FUNC_I2C);
  gpio_set_function(kSclPin, GPIO_FUNC_I2C);
  gpio_pull_up(kSdaPin);
  gpio_pull_up(kSclPin);

  Ssd1306 oled_drv(i2c0, kOledAddr);
  oled_drv.Init();

  seq::FakeOled oled;
  uint32_t frame = 0;

  while (true) {
    oled.Clear();
    oled.Text(8,  4, "HELLO PICO 2");
    oled.Text(8, 16, "SSD1306 OK");
    char buf[16];
    int n = 0;
    uint32_t v = frame;
    if (v == 0) { buf[n++] = '0'; }
    else {
      int i = 0;
      char tmp[12];
      while (v) { tmp[i++] = static_cast<char>('0' + (v % 10)); v /= 10; }
      while (i > 0) buf[n++] = tmp[--i];
    }
    buf[n] = 0;
    oled.Text(8, 28, "FRAME:");
    oled.Text(8 + 6 * 7, 28, buf);

    // Animated horizontal bar at the bottom to prove it's drawing live.
    const int bar = static_cast<int>(frame % 128);
    oled.FillRect(0, 56, bar, 6, true);
    oled.Rect    (0, 56, 128, 6);

    oled_drv.Push(oled);

    // Blink the LED for liveness too.
    gpio_put(PICO_DEFAULT_LED_PIN, (frame & 0x10) ? 1 : 0);
    ++frame;
    sleep_ms(16);   // ~60 fps cap
  }
}
