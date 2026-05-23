// firmware/Buttons.cpp — see Buttons.h.

#include "Buttons.h"
#include "hardware/gpio.h"

void Buttons::Init(Handler on_press, const uint8_t* pins) {
  on_press_ = on_press;
  for (int i = 0; i < Count; ++i) {
    pins_[i] = pins[i];
    gpio_init(pins_[i]);
    gpio_set_dir(pins_[i], GPIO_IN);
    gpio_pull_up(pins_[i]);   // button to GND, idle reads HIGH
    raw_prev_[i]       = false;
    stable_[i]         = false;
    last_change_ms_[i] = 0;
  }
}

void Buttons::Poll(uint32_t now_ms) {
  for (int i = 0; i < Count; ++i) {
    // Active-low — pressed when the pin reads 0.
    const bool raw = !gpio_get(pins_[i]);
    if (raw != raw_prev_[i]) {
      raw_prev_[i]       = raw;
      last_change_ms_[i] = now_ms;
    }
    // Promote raw -> stable only after it's held still for the
    // debounce window.
    if (raw != stable_[i] &&
        now_ms - last_change_ms_[i] >= kDebounceMs) {
      stable_[i] = raw;
      // Fire on the press edge (released -> pressed). Held-down doesn't
      // repeat — chord-free design with one event per button push.
      if (raw && on_press_) on_press_(static_cast<Id>(i));
    }
  }
}
