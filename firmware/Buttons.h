// firmware/Buttons.h
// Active-low momentary-switch poller with software debounce + edge
// detection. Hosts wire one button per GPIO (button to GND, internal
// pull-up); Poll() is called from the main loop, and an OnPress()
// callback fires once per clean press.
//
// Stopgap input until the rotary encoder lands. The 7 button layout
// mirrors the sim's keyboard shortcuts so the menu UX feels the same
// on hardware as on macOS:
//
//   Up  / Down   DoUpDown(±1): up the screen in lists, bigger in value editors
//   Click        encoder press
//   Back         long-press (back / cancel)
//   Play         transport toggle
//   Tap          tap-tempo
//   Voice        cycle active voice

#pragma once
#include <cstdint>

class Buttons {
 public:
  enum Id : uint8_t {
    Up = 0, Down, Click, Back, Play, Tap, Voice, Random,
    Count
  };

  // GPIO pin assignment — sequential by default, override via Init().
  static constexpr uint8_t kDefaultPins[Count] = {6, 7, 8, 9, 10, 11, 12, 13};

  // Debounce window — the button has to be stable in the new state
  // for this many ms before the press is committed.
  static constexpr uint32_t kDebounceMs = 8;

  using Handler = void(*)(Id);

  // Configure each pin as input with pull-up. on_press fires once on
  // each clean low-to-high press transition.
  void Init(Handler on_press, const uint8_t* pins = kDefaultPins);

  // Sample the pins, run debounce, fire OnPress for any new presses.
  // Call from the main loop with the host's millisecond clock.
  void Poll(uint32_t now_ms);

 private:
  uint8_t  pins_[Count]            = {};
  Handler  on_press_               = nullptr;
  bool     raw_prev_[Count]        = {};   // last sampled level (true = pressed)
  bool     stable_[Count]          = {};   // debounced level (true = pressed)
  uint32_t last_change_ms_[Count]  = {};   // when raw last flipped
};
