// firmware/main.cpp
// Phase 5: button shim demo. OLED draws a row of 7 button rectangles
// + the name of the last button pressed. Verifies wiring + debounce
// before Phase 6 wires the buttons into the real App layer.
//
// Pin assignment:
//   I2C0   GPIO 4  → SDA      GPIO 5  → SCL    (SSD1306 at 0x3C)
//   Buttons GPIO 6..12 — Up / Down / Click / Back / Play / Tap / Voice
//   All buttons wired to GND, internal pull-up enabled.

#include "pico/stdlib.h"
#include "hardware/i2c.h"

#include "FakeOled.h"
#include "Ssd1306.h"
#include "Buttons.h"

namespace {
constexpr uint   kI2cBaud  = 400 * 1000;
constexpr uint   kSdaPin   = 4;
constexpr uint   kSclPin   = 5;
constexpr uint8_t kOledAddr = 0x3C;

constexpr const char* kLabels[Buttons::Count] = {
  "UP", "DOWN", "CLICK", "BACK", "PLAY", "TAP", "VOICE"
};

volatile int      g_last_btn        = -1;     // last pressed button id
volatile uint32_t g_last_btn_at_ms  = 0;
volatile uint32_t g_press_count[Buttons::Count] = {0};
}  // namespace

static uint32_t NowMs() {
  return to_ms_since_boot(get_absolute_time());
}

static void OnPress(Buttons::Id id) {
  g_last_btn       = id;
  g_last_btn_at_ms = NowMs();
  g_press_count[id]++;
}

int main() {
  stdio_init_all();
  gpio_init(PICO_DEFAULT_LED_PIN);
  gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);

  i2c_init(i2c0, kI2cBaud);
  gpio_set_function(kSdaPin, GPIO_FUNC_I2C);
  gpio_set_function(kSclPin, GPIO_FUNC_I2C);
  gpio_pull_up(kSdaPin);
  gpio_pull_up(kSclPin);
  Ssd1306 oled_drv(i2c0, kOledAddr);
  oled_drv.Init();

  Buttons buttons;
  buttons.Init(&OnPress);

  seq::FakeOled oled;
  uint32_t frame = 0;

  while (true) {
    const uint32_t now = NowMs();
    buttons.Poll(now);

    oled.Clear();
    oled.Text(8, 1, "BUTTONS PHASE 5");

    // Row of 7 button cells — current press lights briefly (300 ms).
    constexpr int kRowY = 14;
    constexpr int kCellW = 17;
    for (int i = 0; i < Buttons::Count; ++i) {
      const int x = 4 + i * kCellW;
      const bool hot = (g_last_btn == i) && (now - g_last_btn_at_ms < 300);
      if (hot) oled.FillRect(x, kRowY, kCellW - 2, 10, true);
      else     oled.Rect    (x, kRowY, kCellW - 2, 10);
      // Tiny 1-char ID on each cell (U/D/C/B/P/T/V).
      char id[2] = { kLabels[i][0], 0 };
      oled.Text(x + 5, kRowY + 1, id, !hot);
    }

    // Last-pressed label + count.
    if (g_last_btn >= 0 && g_last_btn < Buttons::Count) {
      oled.Text(8, 28, "LAST:");
      oled.Text(40, 28, kLabels[g_last_btn]);
      // Stringify the count manually (avoid pulling in <cstdio>'s
      // snprintf weight if it's already not in flash).
      char cnt[12];
      uint32_t v = g_press_count[g_last_btn];
      int n = 0;
      if (v == 0) { cnt[n++] = '0'; }
      else {
        char tmp[12]; int i = 0;
        while (v) { tmp[i++] = static_cast<char>('0' + (v % 10)); v /= 10; }
        while (i > 0) cnt[n++] = tmp[--i];
      }
      cnt[n] = 0;
      oled.Text(8,  40, "COUNT:");
      oled.Text(48, 40, cnt);
    } else {
      oled.Text(8, 28, "press a button");
    }

    // Heartbeat bar at the bottom.
    oled.FillRect(0, 56, (frame % 128), 4, true);
    oled.Rect    (0, 56, 128, 4);

    oled_drv.Push(oled);

    gpio_put(PICO_DEFAULT_LED_PIN, (frame & 0x10) ? 1 : 0);
    ++frame;
    sleep_ms(16);
  }
}
