// firmware/main.cpp
// Phase 3: minimal "first-light" firmware — boots the Pico 2 and blinks
// the onboard LED. Confirms the toolchain (arm-none-eabi-gcc + Pico SDK
// + CMake + UF2 flashing) is working end-to-end before any of the
// engine / App layer gets linked in.
//
// Subsequent phases will add the SSD1306 driver, button polling, and a
// real main loop that calls into App::BuildMenu / Tick / etc.

#include "pico/stdlib.h"

int main() {
  stdio_init_all();
  gpio_init(PICO_DEFAULT_LED_PIN);
  gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
  while (true) {
    gpio_put(PICO_DEFAULT_LED_PIN, 1);
    sleep_ms(250);
    gpio_put(PICO_DEFAULT_LED_PIN, 0);
    sleep_ms(250);
  }
}
