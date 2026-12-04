// web/main.cpp
// Browser host, built with Emscripten (see web/Makefile). The third host
// beside the macOS playground and the Pico firmware, and the thinnest:
// it mirrors firmware/main.cpp's run loop, but the page drives it.
//
//   - JavaScript calls seq_tick(now_ms) every few milliseconds (the
//     firmware's while-loop) and seq_draw() once per animation frame,
//     then paints the 128x64 buffer at seq_oled() onto a canvas.
//   - On-screen buttons call seq_button(id), with the firmware's ids.
//   - Web Audio reads each voice's DAC value, trigger and glide time
//     through seq_voice_* and plays the audition synth in JavaScript.
//
// Persistence is a no-op, as on first-light firmware: every page load
// starts from the defaults.

#include <emscripten/emscripten.h>

#include "App.h"

namespace {
uint32_t g_now_ms = 0;   // the page's clock, set on every tick

// Button ids, in the firmware's order (firmware/Buttons.h).
enum ButtonId { kUp, kDown, kClick, kBack, kPlay, kTap, kVoice, kRandom };

void DoTapTempo() {
  AppLock lk(g_mutex);
  const int after = g_sequencer.Tap(NowMs());
  if (g_bpm_item) g_bpm_item->set_value(after);
}
}  // namespace

// ===== Per-host App contract ===============================================

uint32_t NowMs() { return g_now_ms; }
void SaveStateLocked() {}
void LoadStateLocked() {}

// ===== Exports =============================================================

extern "C" {

EMSCRIPTEN_KEEPALIVE void seq_init(uint32_t now_ms) {
  g_now_ms = now_ms;
  BuildMenu();
  // No clock jack in a browser: boot on the internal clock, as a module
  // with nothing patched into Clock In would be set. The Clock menu can
  // still switch it back to Ext.
  AppLock lk(g_mutex);
  if (g_clock_src_item) {
    g_clock_src_item->set_selected_index(1);
    OnMenuCommit(nullptr);
  }
  // Defaults hold every step on the scale's first note, and the change
  // probabilities start at 0, so a fresh engine would drone one note.
  // The sim restores a saved state instead; here every voice starts from
  // a Randomize, the same action as the Random button.
  for (int v = 0; v < seq::Sequencer::kVoiceCount; ++v)
    g_sequencer.voice(v).Randomize(g_scale, g_scale_count);
}

// One pass of the firmware's main loop, minus the OLED push.
EMSCRIPTEN_KEEPALIVE void seq_tick(uint32_t now_ms) {
  g_now_ms = now_ms;
  AppLock lk(g_mutex);
  g_sequencer.Tick(now_ms);
  const seq::Voice& v = g_sequencer.voice(g_active_voice.load());
  g_disp_step.store(v.last_played_step());
  g_disp_dac.store(v.last_dac());
  g_glide_ms.store(v.glide_ms_total());
  g_disp_trig.store(v.trig_active());
  g_clock_edge_ms.store(g_sequencer.last_clock_edge_ms());
  for (int vi = 0; vi < seq::Sequencer::kVoiceCount; ++vi) {
    const seq::Voice& vv = g_sequencer.voice(vi);
    g_disp_step_all[vi] = vv.last_played_step();
    for (int i = 0; i < seq::kMaxSteps; ++i)
      g_disp_trig_grid_all[vi][i] = vv.trigger_sequence()[i];
  }
  for (int i = 0; i < seq::kMaxSteps; ++i) {
    g_disp_cv[i]        = v.cv_sequence()[i];
    g_disp_trig_grid[i] = v.trigger_sequence()[i];
  }
}

// Render the view stack; returns the framebuffer (128*64 bytes, 0 or 255).
EMSCRIPTEN_KEEPALIVE const uint8_t* seq_draw() {
  AppLock lk(g_mutex);
  g_views.Draw(g_oled);
  return g_oled.buf;
}

EMSCRIPTEN_KEEPALIVE const uint8_t* seq_oled() { return g_oled.buf; }

EMSCRIPTEN_KEEPALIVE void seq_button(int id) {
  switch (id) {
    case kUp:     DoEncoderRotate(+1);  break;
    case kDown:   DoEncoderRotate(-1);  break;
    case kClick:  DoEncoderPress();     break;
    case kBack:   DoEncoderLongPress(); break;
    case kPlay:   DoTogglePlay();       break;
    case kTap:    DoTapTempo();         break;
    case kVoice:  DoCycleVoice();       break;
    case kRandom: DoRandomize();        break;
    default: break;
  }
}

EMSCRIPTEN_KEEPALIVE int seq_voice_count() { return seq::Sequencer::kVoiceCount; }

// 12-bit DAC value (0..4095). The audition maps it as MIDI 24 + dac / 68.
EMSCRIPTEN_KEEPALIVE int seq_voice_dac(int v) { return g_sequencer.voice(v).last_dac(); }
EMSCRIPTEN_KEEPALIVE int seq_voice_trig(int v) { return g_sequencer.voice(v).trig_active() ? 1 : 0; }
EMSCRIPTEN_KEEPALIVE int seq_voice_glide_ms(int v) { return static_cast<int>(g_sequencer.voice(v).glide_ms_total()); }
EMSCRIPTEN_KEEPALIVE int seq_active_voice() { return g_active_voice.load(); }
EMSCRIPTEN_KEEPALIVE int seq_running() { return g_run_item && g_run_item->value() ? 1 : 0; }

}  // extern "C"
