// firmware/main.cpp
// Phase 6: first playable hardware UI.
//
// Initialises the OLED + the 7 buttons, calls App::BuildMenu (which
// constructs all the menu items, pushes the PlaybackView onto the
// shared g_views, and runs an initial state-load), then drops into
// the run loop:
//   - poll the buttons; each clean press dispatches the matching App
//     Do* helper
//   - call Sequencer::Tick once per loop (self-clocks the internal
//     clock generator and fires multiplier sub-edges)
//   - render g_views into g_oled at ~30 fps and push to the SSD1306
//
// Pin assignment (all GPIOs on the Pico 2):
//   I2C0     GPIO 4  → SDA          GPIO 5  → SCL    (SSD1306 at 0x3C)
//   Buttons  GPIO 6..12              Up / Down / Click / Back / Play / Tap / Voice
//   LED      Pico onboard            heartbeat
//
// External jacks (clock-in, digital-in, CV out, gates out) are not
// wired yet — see firmware roadmap; they'll bind to seq::Sequencer's
// existing OnClockEdge / OnDigitalEdge entry points and read each
// voice's last_dac() / trig_active() in subsequent phases.

#include "pico/stdlib.h"
#include "hardware/i2c.h"

#include "App.h"
#include "Buttons.h"
#include "Ssd1306.h"

#include <cstdio>

namespace {
constexpr uint   kI2cBaud  = 400 * 1000;
constexpr uint   kSdaPin   = 4;
constexpr uint   kSclPin   = 5;
constexpr uint8_t kOledAddr = 0x3C;

constexpr uint32_t kFrameIntervalMs = 33;   // ~30 fps OLED refresh

Ssd1306* g_drv = nullptr;

// Tagged log macro — every line goes out USB-CDC as
// "[TAG] message\n", grep-friendly. Disable by defining NLOG.
#ifdef NLOG
  #define LOG(tag, ...) ((void)0)
#else
  #define LOG(tag, ...) do { \
      std::printf("[" tag "] "); std::printf(__VA_ARGS__); std::printf("\n"); \
    } while (0)
#endif

constexpr const char* kButtonName[Buttons::Count] = {
  "Up", "Down", "Click", "Back", "Play", "Tap", "Voice", "Random"
};
}  // namespace

// ===== Per-host App contract impls ========================================

// App declares NowMs(); each host supplies its own clock source. The
// firmware uses the Pico SDK's monotonic ms-since-boot counter.
uint32_t NowMs() {
  return to_ms_since_boot(get_absolute_time());
}

// App declares Save/Load; eventually the firmware will back these with
// the Pico's onboard flash (last 4 KB sector + the pico-sdk flash_*
// helpers). For first light they're no-ops, so every cold boot starts
// from defaults — menu still works, just no persistence.
void SaveStateLocked() {}
void LoadStateLocked() {}

// ===== Button dispatch =====================================================

// Firmware-side tap-tempo helper. The sim's DoTapTempo lives in
// playground.cpp because it also kicks a slider flash; firmware just
// wants the engine + BPM-item update.
static void DoTapTempo() {
  AppLock lk(g_mutex);
  const int after = g_sequencer.Tap(NowMs());
  if (g_bpm_item) g_bpm_item->set_value(after);
}

static void OnButton(Buttons::Id id) {
  LOG("BTN", "%s", (id < Buttons::Count) ? kButtonName[id] : "?");
  switch (id) {
    case Buttons::Up:    DoEncoderRotate(+1);  break;
    case Buttons::Down:  DoEncoderRotate(-1);  break;
    case Buttons::Click: DoEncoderPress();     break;
    case Buttons::Back:  DoEncoderLongPress(); break;
    case Buttons::Play:  DoTogglePlay();       break;
    case Buttons::Tap:   DoTapTempo();         break;
    case Buttons::Voice:  DoCycleVoice();      break;
    case Buttons::Random: DoRandomize();       break;
    default: break;
  }
}

// ===== Boot ================================================================

int main() {
  stdio_init_all();
  // Unbuffered USB-CDC so short LOG lines reach the host immediately
  // instead of sitting in the stdio buffer until something else flushes.
  std::setvbuf(stdout, nullptr, _IONBF, 0);

  gpio_init(PICO_DEFAULT_LED_PIN);
  gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);

  // Settle window for the SSD1306 to come up after VCC stabilises and
  // for the host USB-CDC enumerator to attach (so the boot LOGs aren't
  // lost before the serial port is even open).
  sleep_ms(500);
  LOG("BOOT", "seq_firmware — first light");

  // I2C bus + SSD1306.
  LOG("BOOT", "i2c0 init: SDA=%u SCL=%u %u Hz", kSdaPin, kSclPin, kI2cBaud);
  i2c_init(i2c0, kI2cBaud);
  gpio_set_function(kSdaPin, GPIO_FUNC_I2C);
  gpio_set_function(kSclPin, GPIO_FUNC_I2C);
  gpio_pull_up(kSdaPin);
  gpio_pull_up(kSclPin);
  // Per SSD1306 datasheet: ~100 ms after VCC stable before commands.
  sleep_ms(100);
  LOG("BOOT", "ssd1306 init @ 0x%02X", kOledAddr);
  Ssd1306 oled_drv(i2c0, kOledAddr);
  oled_drv.Init();
  g_drv = &oled_drv;

  // Buttons.
  LOG("BOOT", "buttons init: GPIO 6..13");
  Buttons buttons;
  buttons.Init(&OnButton);

  // Build the menu — constructs every item, populates the category
  // arrays, runs the initial OnMenuCommit dance, and pushes the
  // PlaybackView onto g_views as the root.
  LOG("BOOT", "App::BuildMenu");
  BuildMenu();
  LOG("BOOT", "ready — entering main loop");

  // Main loop — Tick the engine every iteration, redraw the OLED at
  // ~30 fps. The internal clock generator runs inside Tick(), so an
  // engine on the internal clock starts advancing as soon as the
  // transport is enabled (PLAY button).
  uint32_t last_draw_ms = 0;
  uint32_t frame        = 0;
  while (true) {
    const uint32_t now = NowMs();

    buttons.Poll(now);

    {
      AppLock lk(g_mutex);
      g_sequencer.Tick(now);
      // Active-voice display mirrors (read lock-free by the views).
      const seq::Voice& v = g_sequencer.voice(g_active_voice.load());
      g_disp_step.store(v.last_played_step());
      g_disp_dac.store(v.last_dac());
      g_glide_ms.store(v.glide_ms_total());
      g_disp_trig.store(v.trig_active());
      g_clock_edge_ms.store(g_sequencer.last_clock_edge_ms());
      // Per-voice display snapshots for the All Voices layout.
      for (int vi = 0; vi < seq::Sequencer::kVoiceCount; ++vi) {
        const seq::Voice& vv = g_sequencer.voice(vi);
        g_disp_step_all[vi] = vv.last_played_step();
        for (int i = 0; i < seq::kMaxSteps; ++i)
          g_disp_trig_grid_all[vi][i] = vv.trigger_sequence()[i];
      }
      for (int i = 0; i < seq::kMaxSteps; ++i)
        g_disp_cv[i] = v.cv_sequence()[i];
      for (int i = 0; i < seq::kMaxSteps; ++i)
        g_disp_trig_grid[i] = v.trigger_sequence()[i];
    }

    if (now - last_draw_ms >= kFrameIntervalMs) {
      {
        AppLock lk(g_mutex);
        g_views.Draw(g_oled);
      }
      oled_drv.Push(g_oled);
      last_draw_ms = now;
      gpio_put(PICO_DEFAULT_LED_PIN, (frame++ & 1) ? 1 : 0);
    }
  }
}
