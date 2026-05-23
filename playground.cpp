// playground.cpp
// Native macOS simulator for the generative sequencer firmware.
//
// Phase A: rewired to the polyphonic-ready architecture —
// seq::Sequencer owns N voices (currently 1) and a ViewStack drives
// hierarchical OLED navigation.
//
// Two ImGui windows:
//   - "OLED 128x64"        : pixel-for-pixel render of what the firmware
//                            shows. Encoder keyboard-only: ←/→ to
//                            rotate, Space to press, Backspace (or hold
//                            Space) to long-press / cancel.
//   - "Sequencer Controls" : sliders bidirectionally synced with the
//                            menu items. Internal BPM clock, engine
//                            inspector with mini step grid.
//
// Keymap:
//   ← / →     encoder rotate
//   Space     encoder click (short press)
//   Backspace long-press / cancel-out-of-submenu
//   G         manual clock pulse
//   S         start/stop internal clock
//   R         reset transport
//   Esc / Q   quit

#include "App.h"
#include "Voice.h"
#include "Sequencer.h"
#include "Scales.h"
#include "FakeOled.h"
#include "Menu.h"

#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include <GLFW/glfw3.h>
#include <portaudio.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {

// ============================================================
//  Sim-only state — engine + display mirrors live in App.cpp.
// ============================================================
// Sim request flags driven from the Hardware window + keyboard.
std::atomic<bool>      g_manual_pulse_request{false};
std::atomic<bool>      g_reset_request{false};
std::atomic<bool>      g_app_quitting{false};

// Simulated DAC resolution — 12 (hardware-native) or 16 (sim-only, for
// A/B-ing glide smoothness). The audition callback quantizes its
// per-sample glide to this grid.
std::atomic<int>       g_dac_bits{12};

// ============================================================
//  Audition — desktop-only polyphonic synth
// ============================================================
// One sine-plus-AR-envelope synth voice per engine voice, summed to a
// stereo bus. Lets you *hear* the polyphony the engine is emitting
// without patching external hardware. Audio via PortAudio, 48 kHz.
constexpr int   kAudioSampleRate = 48000;
constexpr float kTwoPi           = 6.28318530717958647692f;

std::atomic<bool>  g_audition_enabled{false};
std::atomic<float> g_audition_volume{0.25f};
std::atomic<float> g_audition_attack_ms{8.0f};
std::atomic<float> g_audition_release_ms{300.0f};
std::atomic<float> g_audition_pitch_semis{0.0f};  // global transpose, ±48 semitones

enum class EnvStage : uint8_t { Idle, Attack, Sustain, Release };

// One audition synth voice. Audio-thread-only state (the audio thread
// is the only writer). cv is the live CV in 12-bit native units; it
// lerps from glide_from to glide_to over glide_total samples. cv == -1
// means not yet initialised (snap to the first step target).
struct AudioVoice {
  float    phase       = 0.0f;
  float    env         = 0.0f;
  bool     prev_trig   = false;
  EnvStage env_stage   = EnvStage::Idle;
  float    cv          = -1.0f;
  float    glide_from  = 0.0f;
  float    glide_to    = 0.0f;
  uint32_t glide_samp  = 0;
  uint32_t glide_total = 0;
  uint16_t last_target = 0xFFFF;
  float    cvq         = -1.0e9f;   // last quantized CV (freq cache key)
  float    phase_inc   = 0.0f;
};
AudioVoice g_audio_voices[seq::Sequencer::kVoiceCount];
float      g_audio_last_pitch = 0.0f;   // pitch transpose is global

// Per-voice audio inputs — written by the clock thread, read lock-free
// by the audio callback.
std::atomic<uint16_t> g_voice_dac[seq::Sequencer::kVoiceCount]      = {};
std::atomic<uint32_t> g_voice_glide_ms[seq::Sequencer::kVoiceCount] = {};
std::atomic<bool>     g_voice_trig[seq::Sequencer::kVoiceCount]     = {};

// Sim-only per-voice audition mute — silences that voice in the mix
// without touching the engine, so you can solo voices while building
// a 4-voice pattern.
std::atomic<bool>     g_voice_mute[seq::Sequencer::kVoiceCount]     = {};

// Constants, menu item globals, view stack, menus, and item vectors
// live in App.h / App.cpp — they're shared with the firmware host.

// Sim-only: fire a single digital-in rising/falling edge on the
// Sequencer when the user presses D. Matches the manual-pulse pattern.
std::atomic<bool>      g_digital_pulse_request{false};

// Per-window visibility — toggled from the View menu at the top.
bool g_show_oled       = true;
bool g_show_hardware   = true;
bool g_show_quicknav   = true;
bool g_show_params     = true;
bool g_show_sim        = true;
bool g_show_inspector  = true;

// Tap-tempo feedback timestamp. NowMs() < g_tap_flash_until_ms_ means
// the BPM slider in the Sim window should flash. Written by DoTapTempo,
// read by RenderSimWindow.
std::atomic<uint32_t> g_tap_flash_until_ms_{0};

}  // namespace

// ============================================================
//  Forward decls for input helpers used by the Sim window before
//  their definitions appear below.
// ============================================================
static void DoCyclePlaybackLayout();
static void DoCycleVoice();
static void DoTogglePlay();
static void DoTapTempo();

// Sim impl of App's NowMs() — milliseconds since the steady_clock
// epoch. Firmware host provides its own impl from the Pico SDK.
uint32_t NowMs() {
  return static_cast<uint32_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Tight proportional text rendering — advances by each glyph's actual
// content width plus an *absolute* (not scaled) gap of `gap` pixels.
// gap=1 stays a single oled pixel even at 2x scale so chars don't
// glue together. Returns x of the column just past the last drawn
// pixel.

// ============================================================
//  Icons — 6x8 pixel bitmaps drawn directly into the OLED buffer
// ============================================================
// Each icon is 6 columns × 8 rows, bit 0 = top row. Same encoding as
// the FakeOled font glyphs. Drawn by DrawIcon, which respects the
// `on` flag (so icons over an inverted background render correctly).

// ============================================================
//  PlaybackView — OLED home screen showing the engine in motion
// ============================================================
// Sits at the bottom of the view stack. Encoder click pushes the menu
// list on top of it; long-press cycles between playback layouts.
// ============================================================
//  Persistence — save/reload sim state across launches
// ============================================================
// All edits (menu commits, Sim window slider changes, layout toggles)
// are saved to ./playground.state. Atomic write via .tmp + rename.
// On launch, LoadState restores values into the menu items + sim
// atomics + the live cv/trig sequences. If the file is missing or a
// key is unknown, the corresponding default applies.
//
// Both Save and Load assume the caller holds g_mutex.

static constexpr const char* kStatePath    = "./playground.state";
static constexpr const char* kStateTmpPath = "./playground.state.tmp";

void SaveStateLocked() {
  if (g_state_loading) return;   // skip during BuildMenu's setup
  std::FILE* f = std::fopen(kStateTmpPath, "w");
  if (!f) return;
  std::fprintf(f, "# seq playground state — auto-saved\n");
  // Shared params — one set for the whole module (scale, transport,
  // clock, swing, font). Per-voice params are written further down.
  std::fprintf(f, "play=%d\n",            g_run_item        ? (g_run_item->value() ? 1 : 0) : 0);
  std::fprintf(f, "scale_idx=%d\n",       g_scale_item      ? g_scale_item->selected_index() : 0);
  std::fprintf(f, "octaves=%d\n",         g_octaves_item    ? g_octaves_item->value() : 1);
  std::fprintf(f, "start_note=%d\n",      g_start_note_item ? g_start_note_item->value() : 0);
  std::fprintf(f, "dig_in_idx=%d\n",      g_dig_in_item     ? g_dig_in_item->selected_index() : 1);
  std::fprintf(f, "font_idx=%d\n",        g_font_item       ? g_font_item->selected_index() : 1);
  std::fprintf(f, "swing_pct=%d\n",       g_swing_item      ? g_swing_item->value() : 50);
  std::fprintf(f, "dac_bits=%d\n",        g_dac_bits.load());
  std::fprintf(f, "clock_src_idx=%d\n",   g_clock_src_item  ? g_clock_src_item->selected_index() : 0);
  std::fprintf(f, "bpm=%d\n",             g_bpm_item        ? g_bpm_item->value() : 120);
  // Sim
  std::fprintf(f, "audition_enabled=%d\n",     g_audition_enabled.load() ? 1 : 0);
  std::fprintf(f, "audition_volume=%f\n",      g_audition_volume.load());
  std::fprintf(f, "audition_pitch_semis=%f\n", g_audition_pitch_semis.load());
  std::fprintf(f, "audition_attack_ms=%f\n",   g_audition_attack_ms.load());
  std::fprintf(f, "audition_release_ms=%f\n",  g_audition_release_ms.load());
  std::fprintf(f, "playback_layout=%d\n",
               PlaybackLayoutIdx());
  // View menu toggles — which ImGui windows are visible.
  std::fprintf(f, "show_oled=%d\n",      g_show_oled      ? 1 : 0);
  std::fprintf(f, "show_hardware=%d\n",  g_show_hardware  ? 1 : 0);
  std::fprintf(f, "show_quicknav=%d\n",  g_show_quicknav  ? 1 : 0);
  std::fprintf(f, "show_params=%d\n",    g_show_params    ? 1 : 0);
  std::fprintf(f, "show_sim=%d\n",       g_show_sim       ? 1 : 0);
  std::fprintf(f, "show_inspector=%d\n", g_show_inspector ? 1 : 0);

  // Per-voice params + live sequences. Keys are prefixed "vN." so each
  // voice round-trips independently.
  std::fprintf(f, "active_voice=%d\n", g_active_voice.load());
  for (int v = 0; v < seq::Sequencer::kVoiceCount; ++v) {
    const seq::VoiceParams& vp = g_vparams[v];
    std::fprintf(f, "v%d.steps=%d\n",      v, vp.number_of_steps);
    std::fprintf(f, "v%d.cv_change=%d\n",  v, vp.cv_change_pct);
    std::fprintf(f, "v%d.trig_change=%d\n",v, vp.trig_change_pct);
    std::fprintf(f, "v%d.trig_len=%d\n",   v, vp.trig_length_pct);
    std::fprintf(f, "v%d.cv_reach=%d\n",   v, vp.cv_reach);
    std::fprintf(f, "v%d.div=%d\n",        v, vp.clock_divider);
    std::fprintf(f, "v%d.mult=%d\n",       v, vp.clock_multiplier);
    std::fprintf(f, "v%d.cv_source=%d\n",  v, static_cast<int>(vp.cv_source));
    std::fprintf(f, "v%d.step_dir=%d\n",   v, static_cast<int>(vp.step_direction));
    std::fprintf(f, "v%d.glide=%d\n",      v, vp.glide_pct);
    std::fprintf(f, "v%d.euclid=%d\n",     v, vp.euclid_pulses);
    std::fprintf(f, "v%d.euclid_rot=%d\n", v, vp.euclid_rotate);
    std::fprintf(f, "v%d.cv_lock=%u\n",    v, static_cast<unsigned>(vp.cv_lock_mask));
    std::fprintf(f, "v%d.trig_lock=%u\n",  v, static_cast<unsigned>(vp.trig_lock_mask));
    std::fprintf(f, "v%d.mute=%d\n",       v, g_voice_mute[v].load() ? 1 : 0);
    const seq::Voice& vv = g_sequencer.voice(v);
    const uint16_t* cv = vv.cv_sequence();
    const uint8_t*  tr = vv.trigger_sequence();
    std::fprintf(f, "v%d.cv_seq=", v);
    for (int i = 0; i < seq::kMaxSteps; ++i)
      std::fprintf(f, "%s%u", i ? "," : "", static_cast<unsigned>(cv[i]));
    std::fprintf(f, "\n");
    std::fprintf(f, "v%d.trig_seq=", v);
    for (int i = 0; i < seq::kMaxSteps; ++i)
      std::fprintf(f, "%s%u", i ? "," : "", static_cast<unsigned>(tr[i]));
    std::fprintf(f, "\n");
  }

  std::fclose(f);
  std::rename(kStateTmpPath, kStatePath);
}

void LoadStateLocked() {
  std::FILE* f = std::fopen(kStatePath, "r");
  if (!f) return;
  char line[2048];
  // Per-voice sequence buffers — applied to the engine after parsing.
  uint16_t cv_buf[seq::Sequencer::kVoiceCount][seq::kMaxSteps] = {};
  uint8_t  tr_buf[seq::Sequencer::kVoiceCount][seq::kMaxSteps] = {};
  bool     have_cv[seq::Sequencer::kVoiceCount] = {};
  bool     have_tr[seq::Sequencer::kVoiceCount] = {};
  int      loaded_active = 0;
  while (std::fgets(line, sizeof(line), f)) {
    if (line[0] == '#' || line[0] == '\n' || line[0] == 0) continue;
    char* eq = std::strchr(line, '=');
    if (!eq) continue;
    *eq = 0;
    const char* key = line;
    char* val = eq + 1;
    char* nl = std::strchr(val, '\n');
    if (nl) *nl = 0;

    auto i  = [&]() { return std::atoi(val); };
    auto fl = [&]() { return static_cast<float>(std::atof(val)); };

    // Per-voice keys: "vN.field" — parse the index, dispatch on the rest.
    if (key[0] == 'v' && key[1] >= '0' &&
        key[1] < '0' + seq::Sequencer::kVoiceCount && key[2] == '.') {
      const int vidx = key[1] - '0';
      const char* sk = key + 3;
      seq::VoiceParams& vp = g_vparams[vidx];
      if      (!std::strcmp(sk, "steps"))       vp.number_of_steps  = i();
      else if (!std::strcmp(sk, "cv_change"))   vp.cv_change_pct    = i();
      else if (!std::strcmp(sk, "trig_change")) vp.trig_change_pct  = i();
      else if (!std::strcmp(sk, "trig_len"))    vp.trig_length_pct  = i();
      else if (!std::strcmp(sk, "cv_reach"))    vp.cv_reach         = i();
      else if (!std::strcmp(sk, "div"))         vp.clock_divider    = i();
      else if (!std::strcmp(sk, "mult"))        vp.clock_multiplier = i();
      else if (!std::strcmp(sk, "cv_source"))
        vp.cv_source = static_cast<seq::CvSource>(i());
      else if (!std::strcmp(sk, "step_dir"))
        vp.step_direction = static_cast<seq::StepDirection>(i());
      else if (!std::strcmp(sk, "glide"))       vp.glide_pct        = i();
      else if (!std::strcmp(sk, "euclid"))      vp.euclid_pulses    = i();
      else if (!std::strcmp(sk, "euclid_rot"))  vp.euclid_rotate    = i();
      else if (!std::strcmp(sk, "cv_lock"))
        vp.cv_lock_mask = static_cast<uint16_t>(i());
      else if (!std::strcmp(sk, "trig_lock"))
        vp.trig_lock_mask = static_cast<uint16_t>(i());
      else if (!std::strcmp(sk, "mute"))
        g_voice_mute[vidx].store(i() != 0);
      else if (!std::strcmp(sk, "cv_seq")) {
        int n = 0;
        for (char* tok = std::strtok(val, ","); tok && n < seq::kMaxSteps;
             tok = std::strtok(nullptr, ","))
          cv_buf[vidx][n++] = static_cast<uint16_t>(std::atoi(tok));
        if (n == seq::kMaxSteps) have_cv[vidx] = true;
      }
      else if (!std::strcmp(sk, "trig_seq")) {
        int n = 0;
        for (char* tok = std::strtok(val, ","); tok && n < seq::kMaxSteps;
             tok = std::strtok(nullptr, ","))
          tr_buf[vidx][n++] = static_cast<uint8_t>(std::atoi(tok) != 0);
        if (n == seq::kMaxSteps) have_tr[vidx] = true;
      }
      continue;
    }

    if      (!std::strcmp(key, "play"))         { if (g_run_item) g_run_item->set_value(i() != 0); }
    else if (!std::strcmp(key, "scale_idx"))    { if (g_scale_item) g_scale_item->set_selected_index(i()); }
    else if (!std::strcmp(key, "octaves"))      { if (g_octaves_item) g_octaves_item->set_value(i()); }
    else if (!std::strcmp(key, "start_note"))   { if (g_start_note_item) g_start_note_item->set_value(i()); }
    else if (!std::strcmp(key, "dig_in_idx"))   { if (g_dig_in_item) g_dig_in_item->set_selected_index(i()); }
    else if (!std::strcmp(key, "font_idx"))     { if (g_font_item) g_font_item->set_selected_index(i()); }
    else if (!std::strcmp(key, "swing_pct"))    { if (g_swing_item) g_swing_item->set_value(i()); }
    else if (!std::strcmp(key, "dac_bits"))     { g_dac_bits.store(i() == 16 ? 16 : 12); }
    else if (!std::strcmp(key, "clock_src_idx")){ if (g_clock_src_item) g_clock_src_item->set_selected_index(i()); }
    else if (!std::strcmp(key, "bpm"))          { if (g_bpm_item) g_bpm_item->set_value(i()); }
    else if (!std::strcmp(key, "active_voice")) { loaded_active = i(); }
    else if (!std::strcmp(key, "audition_enabled")) { g_audition_enabled.store(i() != 0); }
    else if (!std::strcmp(key, "audition_volume"))      { g_audition_volume.store(fl()); }
    else if (!std::strcmp(key, "audition_pitch_semis")) { g_audition_pitch_semis.store(fl()); }
    else if (!std::strcmp(key, "audition_attack_ms"))   { g_audition_attack_ms.store(fl()); }
    else if (!std::strcmp(key, "audition_release_ms"))  { g_audition_release_ms.store(fl()); }
    else if (!std::strcmp(key, "show_oled"))       { g_show_oled      = (i() != 0); }
    else if (!std::strcmp(key, "show_hardware"))   { g_show_hardware  = (i() != 0); }
    else if (!std::strcmp(key, "show_quicknav"))   { g_show_quicknav  = (i() != 0); }
    else if (!std::strcmp(key, "show_params"))     { g_show_params    = (i() != 0); }
    else if (!std::strcmp(key, "show_sim"))        { g_show_sim       = (i() != 0); }
    else if (!std::strcmp(key, "show_inspector"))  { g_show_inspector = (i() != 0); }
    else if (!std::strcmp(key, "playback_layout")) {
      // No public setter; cycle the layout until it matches.
      const int target = i();
      for (int n = 0; n < 8 &&
           PlaybackLayoutIdx() != target; ++n) {
        CyclePlaybackLayout();
      }
    }
  }
  std::fclose(f);

  // Push every voice's restored params + sequences into the engine,
  // then point the menu at the saved active voice.
  for (int v = 0; v < seq::Sequencer::kVoiceCount; ++v) {
    g_sequencer.voice(v).SetParams(g_vparams[v]);
    if (have_cv[v] || have_tr[v]) {
      g_sequencer.voice(v).SetSequences(have_cv[v] ? cv_buf[v] : nullptr,
                                        have_tr[v] ? tr_buf[v] : nullptr);
    }
  }
  if (loaded_active < 0 || loaded_active >= seq::Sequencer::kVoiceCount)
    loaded_active = 0;
  g_active_voice.store(loaded_active);
  if (g_voice_item) g_voice_item->set_selected_index(loaded_active);
  LoadMenuItemsFromActiveVoice();
}

// ============================================================
//  MainMenuView — the OLED "home menu" rendered graphically
// ============================================================
// Sits between PlaybackView (depth 1) and the per-category MenuListViews
// (depth 3). Layout:
//
//   y= 0..21 : big PLAY/STOP banner spanning full width
//   y=24..63 : 2x2 grid of category tiles (Clock, Pitch, Rhythm, Actions)
//
// highlighted_ ∈ [0..4] where 0 = Play banner, 1..4 = grid tiles row-
// major. Encoder rotation cycles; click activates.


// ============================================================
//  Clock thread
// ============================================================
static void ClockThreadMain() {
  // 1ms tick loop. Each iteration:
  //   1) Service async requests (reset, digital-in pulse, manual clock).
  //   2) Call Sequencer::Tick() — the engine self-clocks (internal-clock
  //      generator) and fires scheduled sub-edges / trigger-off timers.
  //   3) Refresh the display atomics.
  //
  // The internal clock used to be synthesised here in the sim. As of
  // #43 it lives in the engine (Sequencer::GenerateInternalClock), so
  // this thread just pumps Tick() at ~1 kHz; the external-clock path
  // (manual-pulse below) still calls OnClockEdge directly.
  using clock_t = std::chrono::steady_clock;

  while (!g_app_quitting.load()) {
    if (g_reset_request.exchange(false)) {
      std::lock_guard<std::mutex> lk(g_mutex);
      g_sequencer.Reset();
    }
    if (g_digital_pulse_request.exchange(false)) {
      const auto t0 = static_cast<uint32_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              clock_t::now().time_since_epoch()).count());
      std::lock_guard<std::mutex> lk(g_mutex);
      g_sequencer.OnDigitalEdge(true,  t0);
      g_sequencer.OnDigitalEdge(false, t0 + 1);
    }
    if (g_manual_pulse_request.exchange(false)) {
      const auto t0 = static_cast<uint32_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              clock_t::now().time_since_epoch()).count());
      constexpr uint32_t kManualGateMs = 100;
      {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_sequencer.OnClockEdge(true, t0);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(kManualGateMs));
      const auto t1 = t0 + kManualGateMs;
      {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_sequencer.OnClockEdge(false, t1);
      }
    }

    const auto now_ms = static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            clock_t::now().time_since_epoch()).count());

    {
      std::lock_guard<std::mutex> lk(g_mutex);

      // The engine self-clocks inside Tick() when the clock source is
      // internal; external clocking arrives via the manual-pulse path.
      g_sequencer.Tick(now_ms);

      // Display mirrors follow the active voice (Phase 1: always 0).
      const seq::Voice& v = g_sequencer.voice(g_active_voice.load());
      g_disp_step.store(v.last_played_step());
      // g_disp_dac = the step's target CV (stable per step → clean note
      // names). g_glide_ms = how long the audition should take to glide
      // there — the audio callback runs its own per-sample glide so it
      // can quantize faithfully to the selected DAC resolution.
      g_disp_dac.store(v.last_dac());
      g_glide_ms.store(v.glide_ms_total());
      g_disp_trig.store(v.trig_active());
      g_clock_edge_ms.store(g_sequencer.last_clock_edge_ms());
      std::memcpy(g_disp_cv,        v.cv_sequence(),      sizeof(g_disp_cv));
      std::memcpy(g_disp_trig_grid, v.trigger_sequence(), sizeof(g_disp_trig_grid));

      // Per-voice snapshots for the all-voices layout + the
      // polyphonic audition (audio callback reads g_voice_* lock-free).
      for (int vi = 0; vi < seq::Sequencer::kVoiceCount; ++vi) {
        const seq::Voice& vv = g_sequencer.voice(vi);
        g_disp_step_all[vi] = vv.last_played_step();
        std::memcpy(g_disp_trig_grid_all[vi], vv.trigger_sequence(),
                    sizeof(g_disp_trig_grid_all[vi]));
        g_voice_dac[vi].store(vv.last_dac(),         std::memory_order_relaxed);
        g_voice_glide_ms[vi].store(vv.glide_ms_total(), std::memory_order_relaxed);
        g_voice_trig[vi].store(vv.trig_active(),     std::memory_order_relaxed);
      }

      // Armed-state tracking: when the transport flips on, arm the
      // "waiting for clock" overlay; clear it once the first step
      // advances after arming (a clock edge has been received).
      static bool s_run_prev = false;
      const bool run_now = g_run_item && g_run_item->value();
      if (run_now && !s_run_prev) {
        g_arm_ms.store(now_ms);
        g_armed.store(true);
      }
      if (!run_now) g_armed.store(false);
      if (g_armed.load() && v.last_advance_ms() > g_arm_ms.load()) {
        g_armed.store(false);
      }
      s_run_prev = run_now;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

// ============================================================
//  OLED widget
// ============================================================
static void RenderOledWidget() {
  // Render whatever view is on top of the stack into the framebuffer.
  {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_views.Draw(g_oled);
  }
  ImGui::SetNextWindowPos (ImVec2(10, 30),  ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(440, 350), ImGuiCond_FirstUseEver);
  ImGui::Begin("OLED 128x64");
  // Tiny status banner — what view are we looking at?
  const int depth = g_views.depth();
  const char* view_name = (depth <= 1) ? "Playback"
                         : (depth == 2) ? "Menu"
                                       : "Editing";
  ImGui::TextColored(ImVec4(0.65f, 0.80f, 1.00f, 1.0f), "View: %s", view_name);
  ImGui::TextColored(ImVec4(0.55f, 0.55f, 0.55f, 1.0f),
                     "Space click  ← → rotate  Backspace cancel");
  ImGui::Separator();

  ImDrawList* dl = ImGui::GetWindowDrawList();
  // Bezel — a slightly larger rounded rect framing the OLED.
  const float scale  = 3.0f;
  const float bezel  = 8.0f;
  ImVec2 cursor      = ImGui::GetCursorScreenPos();
  ImVec2 bz_p0(cursor.x, cursor.y);
  ImVec2 bz_p1(bz_p0.x + 128 * scale + bezel * 2,
               bz_p0.y + 64  * scale + bezel * 2);
  dl->AddRectFilled(bz_p0, bz_p1, IM_COL32(28, 32, 38, 255), 6.0f);
  dl->AddRect      (bz_p0, bz_p1, IM_COL32(80, 90, 110, 255), 6.0f, 0, 1.5f);

  // Inner panel
  ImVec2 p0(bz_p0.x + bezel, bz_p0.y + bezel);
  ImVec2 p1(p0.x + 128 * scale, p0.y + 64 * scale);
  dl->AddRectFilled(p0, p1, IM_COL32(8, 12, 20, 255));
  for (int y = 0; y < 64; ++y) {
    for (int x = 0; x < 128; ++x) {
      if (g_oled.buf[y * 128 + x]) {
        ImVec2 a(p0.x + x * scale, p0.y + y * scale);
        ImVec2 b(a.x + scale, a.y + scale);
        dl->AddRectFilled(a, b, IM_COL32(140, 220, 255, 255));
      }
    }
  }
  ImGui::Dummy(ImVec2(128 * scale + bezel * 2, 64 * scale + bezel * 2));
  ImGui::End();
}

// ============================================================
//  Sequencer Controls window
// ============================================================
// ============================================================
//  Sim window — macOS-only conveniences (internal clock + audition)
// ============================================================
// Anything in here would NOT exist on real hardware. The OLED menu is
// the canonical edit surface for engine params; this window only hosts
// sim-side helpers so the user can drive the engine without an
// external clock source.
static void RenderSimWindow() {
  ImGui::SetNextWindowPos (ImVec2(470, 30),  ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(400, 350), ImGuiCond_FirstUseEver);
  ImGui::Begin("Sim");

  ImGui::SeparatorText("Internal clock");
  ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                     "Engine self-clocks when source is Internal.");
  bool internal_clk;
  int  bpm;
  {
    std::lock_guard<std::mutex> lk(g_mutex);
    internal_clk = g_clock_src_item && g_clock_src_item->selected_index() == 1;
    bpm          = g_bpm_item ? g_bpm_item->value() : 120;
  }
  if (ImGui::Checkbox("Internal clock (S)", &internal_clk)) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_clock_src_item->set_selected_index(internal_clk ? 1 : 0);
    OnMenuCommit(nullptr);
  }
  // Flash the BPM slider green for ~250 ms when a tap accepts a new
  // tempo — unmistakeable visual confirmation the tap registered.
  const bool tap_flash = NowMs() < g_tap_flash_until_ms_.load();
  if (tap_flash) {
    ImGui::PushStyleColor(ImGuiCol_FrameBg,        IM_COL32(60, 150, 80, 255));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, IM_COL32(70, 170, 95, 255));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive,  IM_COL32(50, 130, 70, 255));
  }
  if (ImGui::SliderInt("BPM", &bpm, 20, 300)) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_bpm_item->set_value(bpm);
    OnMenuCommit(nullptr);
  }
  if (tap_flash) ImGui::PopStyleColor(3);
  if (ImGui::Button("Tap tempo (T)", ImVec2(160, 0))) DoTapTempo();
  ImGui::SameLine();
  ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                     "tap 2+ times to set BPM from interval");

  ImGui::SeparatorText("Audition — hear the engine");
  bool aud = g_audition_enabled.load();
  if (ImGui::Checkbox("Audio on (A)", &aud)) g_audition_enabled.store(aud);
  // Per-voice mute — silences a voice in the mix without touching the
  // engine. The active voice's button is tinted so it's easy to find.
  ImGui::TextUnformatted("Mute:");
  for (int v = 0; v < seq::Sequencer::kVoiceCount; ++v) {
    ImGui::SameLine();
    const bool muted = g_voice_mute[v].load();
    if (muted) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.7f, 0.2f, 0.2f, 1.0f));
    char lbl[12];
    std::snprintf(lbl, sizeof(lbl), "V%d##mute", v + 1);
    if (ImGui::Button(lbl, ImVec2(40, 0))) g_voice_mute[v].store(!muted);
    if (muted) ImGui::PopStyleColor();
  }
  float vol = g_audition_volume.load();
  if (ImGui::SliderFloat("Volume",        &vol,   0.0f, 1.0f,    "%.2f")) g_audition_volume.store(vol);
  float pitch = g_audition_pitch_semis.load();
  if (ImGui::SliderFloat("Pitch (semis)", &pitch, -48.0f, 48.0f, "%+.1f")) g_audition_pitch_semis.store(pitch);
  ImGui::SameLine();
  if (ImGui::Button("0##pitch_reset")) g_audition_pitch_semis.store(0.0f);
  float atk = g_audition_attack_ms.load();
  if (ImGui::SliderFloat("Attack ms",     &atk,   1.0f,  500.0f,  "%.0f")) g_audition_attack_ms.store(atk);
  float rel = g_audition_release_ms.load();
  if (ImGui::SliderFloat("Release ms",    &rel,  10.0f, 3000.0f,  "%.0f")) g_audition_release_ms.store(rel);

  ImGui::SeparatorText("DAC resolution (sim only)");
  ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                     "Hardware is 12-bit; 16-bit is an A/B for glide smoothness.");
  const int bits = g_dac_bits.load();
  if (ImGui::RadioButton("12-bit", bits == 12)) g_dac_bits.store(12);
  ImGui::SameLine();
  if (ImGui::RadioButton("16-bit", bits == 16)) g_dac_bits.store(16);

  ImGui::End();
}

// ============================================================
//  Inspector window — read-only engine state visualization
// ============================================================
// All state shown here also exists on the OLED in some form. The point
// is a bigger, more debuggable rendering for development. No writeable
// controls — change params via the OLED menu (or the Encoder & Inputs
// window's button mirror).
static void RenderInspectorWindow() {
  ImGui::SetNextWindowPos (ImVec2(880, 30),  ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(510, 510), ImGuiCond_FirstUseEver);
  ImGui::Begin("Inspector");

  // ---- Status banner ----
  {
    char note[8];
    DacToNoteName(g_disp_dac.load(), note, sizeof(note));
    const int  step  = g_disp_step.load();
    const int  steps = g_steps_item ? g_steps_item->value() : 16;
    const bool run   = g_run_item  ? g_run_item->value()    : false;
    const bool trig  = g_disp_trig.load();
    const char* scale = (g_scale_idx >= 0 && g_scale_idx < seq::kNumScales)
                        ? seq::kScales[g_scale_idx].name : "";
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 bnr_p0 = ImGui::GetCursorScreenPos();
    const ImU32 bg     = run ? IM_COL32(28, 38, 48, 255) : IM_COL32(40, 28, 30, 255);
    const ImU32 accent = run ? IM_COL32(120, 200, 255, 255) : IM_COL32(220, 120, 120, 255);
    ImVec2 bnr_p1(bnr_p0.x + ImGui::GetContentRegionAvail().x, bnr_p0.y + 36);
    dl->AddRectFilled(bnr_p0, bnr_p1, bg, 4.0f);
    dl->AddRect      (bnr_p0, bnr_p1, accent, 4.0f, 0, 1.5f);
    char status[48];
    std::snprintf(status, sizeof(status), "V%d  %s   STEP %02d/%02d   %-4s   %s",
                  g_active_voice.load() + 1,
                  run ? "PLAY" : "STOP",
                  step + 1, steps, note,
                  trig ? "TRIG" : "    ");
    dl->AddText(ImVec2(bnr_p0.x + 8, bnr_p0.y + 5),
                IM_COL32(220, 230, 240, 255), status);
    char meta[48];
    std::snprintf(meta, sizeof(meta), "%s   %d BPM   DAC %u",
                  scale, g_bpm_item ? g_bpm_item->value() : 0,
                  static_cast<unsigned>(g_disp_dac.load()));
    dl->AddText(ImVec2(bnr_p0.x + 8, bnr_p0.y + 20),
                IM_COL32(140, 160, 180, 255), meta);
    ImGui::Dummy(ImVec2(0, 40));
  }

  // ---- Engine state line ----
  {
    char note[8];
    DacToNoteName(g_disp_dac.load(), note, sizeof(note));
    ImGui::Text("Step %2d   Note %-4s   DAC %4u   TRIG %s",
                g_disp_step.load(),
                note,
                static_cast<unsigned>(g_disp_dac.load()),
                g_disp_trig.load() ? "ON" : "off");
  }
  ImGui::Text("Scale: %d notes   Views in stack: %d",
              g_scale_count, g_views.depth());

  // ---- Step grid ----
  ImGui::SeparatorText("Step grid");
  const int   step  = g_disp_step.load();
  const int   steps = g_steps_item ? g_steps_item->value() : 16;
  ImDrawList* dl = ImGui::GetWindowDrawList();
  ImVec2 grid_p0 = ImGui::GetCursorScreenPos();
  const float cell  = 18.0f;
  const float gap   = 3.0f;
  for (int i = 0; i < seq::kMaxSteps; ++i) {
    const int   col = i % 8;
    const int   row = i / 8;
    const ImVec2 a(grid_p0.x + col * (cell + gap),
                   grid_p0.y + row * (cell + gap));
    const ImVec2 b(a.x + cell, a.y + cell);
    const bool active_seq = (i < steps);
    const bool has_trig   = g_disp_trig_grid[i] != 0;
    const bool is_cur     = (i == step);
    if (!active_seq) {
      dl->AddRect(a, b, IM_COL32(60, 60, 60, 255));
    } else if (is_cur) {
      dl->AddRectFilled(a, b, IM_COL32(255, 200, 80, 255));
    } else if (has_trig) {
      dl->AddRectFilled(a, b, IM_COL32(80, 100, 130, 255));
    } else {
      dl->AddRect(a, b, IM_COL32(120, 120, 120, 255));
    }
  }
  ImGui::Dummy(ImVec2(8 * (cell + gap), 2 * (cell + gap) + 6));

  // CV-per-step bar chart. Each bar height = cv_sequence[i]/4095, labels
  // below it show the note name (C3, D#4, etc.) — so you can read the
  // pattern at a glance instead of decoding 12-bit DAC numbers.
  ImGui::SeparatorText("CV per step");
  ImVec2 bar_p0 = ImGui::GetCursorScreenPos();
  const float bar_w     = 22.0f;
  const float bar_gap   = 2.0f;
  const float bar_max_h = 56.0f;
  const float label_h   = 14.0f;
  for (int i = 0; i < seq::kMaxSteps; ++i) {
    const float x  = bar_p0.x + i * (bar_w + bar_gap);
    const float frac = static_cast<float>(g_disp_cv[i]) / 4095.0f;
    const float bh = bar_max_h * (frac < 0.0f ? 0.0f : (frac > 1.0f ? 1.0f : frac));
    const ImVec2 a(x, bar_p0.y + (bar_max_h - bh));
    const ImVec2 b(x + bar_w, bar_p0.y + bar_max_h);
    const bool   is_cur = (i == step);
    const bool   active = (i < steps);
    ImU32 fill_col = active ? (is_cur ? IM_COL32(255, 200, 80, 255)
                                      : IM_COL32(120, 160, 220, 255))
                            : IM_COL32(60, 60, 60, 255);
    dl->AddRectFilled(a, b, fill_col);
    dl->AddRect(ImVec2(x, bar_p0.y),
                ImVec2(x + bar_w, bar_p0.y + bar_max_h),
                IM_COL32(80, 80, 80, 255));

    // Note name + step number labels under each bar
    if (active) {
      char note[8];
      DacToNoteName(g_disp_cv[i], note, sizeof(note));
      const ImVec2 tsz   = ImGui::CalcTextSize(note);
      const float  label_x = x + (bar_w - tsz.x) / 2.0f;
      dl->AddText(ImVec2(label_x, bar_p0.y + bar_max_h + 1),
                  is_cur ? IM_COL32(255, 220, 120, 255)
                         : IM_COL32(180, 200, 220, 255),
                  note);
    }
  }
  ImGui::Dummy(ImVec2(seq::kMaxSteps * (bar_w + bar_gap),
                      bar_max_h + label_h + 6));

  // Active scale notes — what notes is the engine actually choosing
  // from? Renders as note names rather than DAC numbers ("C3 D3 E3 …"
  // vs "1632 1768 1904 …"). Verifies that the scale + starting note +
  // octave combination is doing what you expect.
  ImGui::SeparatorText("Active scale notes");
  {
    std::lock_guard<std::mutex> lk(g_mutex);
    char buf[256];
    int  w = 0;
    for (int i = 0; i < g_scale_count && w < (int)sizeof(buf) - 8; ++i) {
      char note[8];
      DacToNoteName(g_scale[i], note, sizeof(note));
      w += std::snprintf(buf + w, sizeof(buf) - w,
                         (i == 0) ? "%s" : "  %s", note);
    }
    ImGui::TextWrapped("%s", buf);
  }

  ImGui::End();
}

// ============================================================
//  Input action helpers — shared by keyboard handler and the
//  "Encoder & Inputs" ImGui window's clickable buttons.
// ============================================================
static void DoEncoderRotate(int delta) {
  std::lock_guard<std::mutex> lk(g_mutex);
  g_views.OnRotate(delta);
}
static void DoEncoderPress() {
  std::lock_guard<std::mutex> lk(g_mutex);
  g_views.OnPress();
}
static void DoEncoderLongPress() {
  std::lock_guard<std::mutex> lk(g_mutex);
  g_views.OnLongPress();
}
// Returns the MenuListView currently on top, or nullptr if the top view
// isn't a menu list (PlaybackView, an editor view, etc.). Used by the
// number-key / Encoder-window-button shortcuts which should only jump
// when we're actually inside a list.
static seq::MenuListView* TopMenuList() {
  seq::View* top = g_views.top();
  seq::MenuListView* candidates[] = {
    &g_clock_menu, &g_pitch_menu, &g_rhythm_menu, &g_actions_menu,
    &g_settings_menu
  };
  for (auto* m : candidates) if (m == top) return m;
  return nullptr;
}
static void DoMenuJump(int index) {
  std::lock_guard<std::mutex> lk(g_mutex);
  // Number keys jump within whichever menu surface is on top.
  if (auto* m = TopMenuList()) {
    m->JumpTo(index);
    return;
  }
  if (IsMainMenuOnTop()) {
    MainMenuJumpTo(index);
  }
}
static void DoCyclePlaybackLayout() {
  std::lock_guard<std::mutex> lk(g_mutex);
  CyclePlaybackLayout();
}

// Switch the active voice. Re-targets the per-voice menu items and
// flashes a "VOICE n" overlay.
static void DoSetVoice(int v) {
  if (v < 0 || v >= seq::Sequencer::kVoiceCount) return;
  std::lock_guard<std::mutex> lk(g_mutex);
  if (v == g_active_voice.load()) return;
  g_active_voice.store(v);
  if (g_voice_item) g_voice_item->set_selected_index(v);
  LoadMenuItemsFromActiveVoice();
  g_voice_flash_until_ms.store(NowMs() + 900);
}

// Cycle the active voice V1 -> V2 -> V3 -> V4 -> V1. Bound to the Tab
// key and a Hardware-window button.
static void DoCycleVoice() {
  DoSetVoice((g_active_voice.load() + 1) % seq::Sequencer::kVoiceCount);
}

// Transport toggle — flips engine "Play" param via the menu item, which
// also fires OnMenuCommit so the engine and all other surfaces see the
// change. Bound to P key + big PLAY/STOP banner button.
static void DoTogglePlay() {
  std::lock_guard<std::mutex> lk(g_mutex);
  if (g_run_item) {
    g_run_item->set_value(!g_run_item->value());
    OnMenuCommit(nullptr);
  }
}

// Tap-tempo — forwards to Sequencer::Tap, which owns the interval
// timing + musical-range gate. If the tap changed the BPM, sync the
// BPM menu item to match and kick the BPM slider's green flash.
static void DoTapTempo() {
  const auto now_ms = static_cast<uint32_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
  int before, after;
  {
    std::lock_guard<std::mutex> lk(g_mutex);
    before = g_sequencer.bpm();
    after  = g_sequencer.Tap(now_ms);
    if (after != before && g_bpm_item) g_bpm_item->set_value(after);
  }
  if (after != before) g_tap_flash_until_ms_.store(now_ms + 250);
}

// Direct navigation — the sim doesn't have to play the "encoder dance"
// to get into the menu. These helpers manipulate the view stack
// directly so a mouse-driven user can jump anywhere in one click.
static void DoGoHome() {
  std::lock_guard<std::mutex> lk(g_mutex);
  while (g_views.can_pop()) g_views.Pop();   // pop to PlaybackView (depth 1)
}
static void DoOpenMainMenu() {
  std::lock_guard<std::mutex> lk(g_mutex);
  OpenMainMenu();
}
static void DoOpenSubmenu(seq::MenuListView* sub) {
  std::lock_guard<std::mutex> lk(g_mutex);
  OpenMainMenu();
  g_views.Push(sub);
}
static void DoBack() {
  // Pop one level. Already what long-press does — wrapper for clarity.
  DoEncoderLongPress();
}

// ============================================================
//  Hardware window — buttons that mirror real-panel controls
// ============================================================
// This is the "would exist on the eventual Eurorack module" surface:
// encoder rotate/click/long-press, manual clock-in, digital-in,
// reset jack. Use this view to feel out the hardware UX. Anything
// here will match the physical module.
static void RenderHardwareWindow() {
  ImGui::SetNextWindowPos (ImVec2(470, 390), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(400, 350), ImGuiCond_FirstUseEver);
  ImGui::Begin("Hardware (mirror)");

  ImGui::SeparatorText("Encoder");
  if (ImGui::Button("Rotate -",     ImVec2(100, 0))) DoEncoderRotate(-1);
  ImGui::SameLine();
  if (ImGui::Button("Click",        ImVec2(100, 0))) DoEncoderPress();
  ImGui::SameLine();
  if (ImGui::Button("Rotate +",     ImVec2(100, 0))) DoEncoderRotate(+1);
  if (ImGui::Button("Long press (back / cancel)", ImVec2(-FLT_MIN, 0))) DoEncoderLongPress();

  ImGui::SeparatorText("Jacks");
  if (ImGui::Button("Manual clock (G)", ImVec2(140, 0))) g_manual_pulse_request.store(true);
  ImGui::SameLine();
  if (ImGui::Button("Digital in (D)",   ImVec2(140, 0))) g_digital_pulse_request.store(true);
  if (ImGui::Button("Reset (R)",        ImVec2(140, 0))) g_reset_request.store(true);

  ImGui::SeparatorText("Voice");
  {
    char vb[48];
    std::snprintf(vb, sizeof(vb), "Cycle voice  (active: V%d)  [Tab]",
                  g_active_voice.load() + 1);
    if (ImGui::Button(vb, ImVec2(-FLT_MIN, 0))) DoCycleVoice();
  }

  ImGui::SeparatorText("Hardware keyboard reference");
  ImGui::BeginTable("hwkeys", 2, ImGuiTableFlags_SizingFixedFit);
  auto row = [](const char* k, const char* v) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn(); ImGui::TextColored(ImVec4(0.8f, 0.9f, 1.0f, 1.0f), "%s", k);
    ImGui::TableNextColumn(); ImGui::Text("%s", v);
  };
  row("Left / Right", "Encoder rotate");
  row("Space",        "Encoder click");
  row("Backspace",    "Long-press / back / cancel");
  row("G",            "Manual clock pulse");
  row("D",            "Digital-in pulse");
  row("R",            "Reset transport");
  row("Tab",          "Cycle active voice");
  ImGui::EndTable();

  ImGui::End();
}

// ============================================================
//  Params window — sim-only direct edit of every engine param
// ============================================================
// Bidirectionally synced with the OLED menu: change a slider here and
// the menu reflects it next frame; commit a menu edit and the sliders
// update. Lives in its own window because on hardware there are no
// sliders — the encoder + menu is the only path. Sim users can use
// whichever they prefer.
static void RenderParamsWindow() {
  ImGui::SetNextWindowPos (ImVec2(10, 390),  ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(440, 510), ImGuiCond_FirstUseEver);
  ImGui::Begin("Params (sim direct edit)");

  bool changed = false;
  int  cv_prob, trig_prob, trig_len, steps, octs, start_note, step_rate_idx;
  bool play_on;
  int  cv_source_idx, dig_in_idx, scale_idx, glide, euclid, euclid_rot, swing;
  int  cv_reach;
  {
    std::lock_guard<std::mutex> lk(g_mutex);
    play_on       = g_run_item->value();
    cv_prob       = g_cv_prob_item->value();
    trig_prob     = g_trig_prob_item->value();
    trig_len      = g_trig_length_item->value();
    steps         = g_steps_item->value();
    octs          = g_octaves_item->value();
    start_note    = g_start_note_item->value();
    step_rate_idx = g_step_rate_item->selected_index();
    cv_source_idx = g_cv_source_item->selected_index();
    dig_in_idx    = g_dig_in_item->selected_index();
    scale_idx     = g_scale_item->selected_index();
    glide         = g_glide_item->value();
    cv_reach      = g_cv_reach_item->value();
    euclid        = g_euclid_item->value();
    euclid_rot    = g_euclid_rot_item->value();
    swing         = g_swing_item->value();
  }

  // ---- Big PLAY/STOP banner at the top ----
  // Green when stopped (press to play), red when playing (press to stop).
  // Bound to the P keyboard shortcut as well.
  {
    const ImU32 play_color    = IM_COL32( 70, 170,  90, 255);
    const ImU32 play_hovered  = IM_COL32( 90, 200, 110, 255);
    const ImU32 play_active   = IM_COL32( 50, 140,  70, 255);
    const ImU32 stop_color    = IM_COL32(200,  80,  70, 255);
    const ImU32 stop_hovered  = IM_COL32(220, 100,  90, 255);
    const ImU32 stop_active   = IM_COL32(170,  60,  50, 255);
    const bool  on = play_on;
    ImGui::PushStyleColor(ImGuiCol_Button,        on ? stop_color   : play_color);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, on ? stop_hovered : play_hovered);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  on ? stop_active  : play_active);
    if (ImGui::Button(on ? "STOP  (P)" : "PLAY  (P)", ImVec2(-FLT_MIN, 40))) {
      DoTogglePlay();
    }
    ImGui::PopStyleColor(3);
  }
  ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                     "Direct sliders — syncs both ways with the OLED menu.");

  // Active-voice selector — the per-voice sliders below edit this voice.
  ImGui::TextUnformatted("Voice:");
  for (int v = 0; v < seq::Sequencer::kVoiceCount; ++v) {
    ImGui::SameLine();
    const bool is_active = (v == g_active_voice.load());
    if (is_active)
      ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.45f, 0.70f, 1.0f));
    char lbl[12];
    std::snprintf(lbl, sizeof(lbl), "V%d##pv", v + 1);
    if (ImGui::Button(lbl, ImVec2(48, 0))) DoSetVoice(v);
    if (is_active) ImGui::PopStyleColor();
  }
  ImGui::Separator();

  ImGui::SeparatorText("Clock");
  changed |= ImGui::SliderInt("Steps", &steps, seq::kMinSteps, seq::kMaxSteps);
  if (ImGui::BeginCombo("Step rate", kStepRateNames[step_rate_idx])) {
    for (int i = 0; i < kStepRateCount; ++i) {
      bool sel = (i == step_rate_idx);
      if (ImGui::Selectable(kStepRateNames[i], sel)) {
        step_rate_idx = i;
        changed = true;
      }
    }
    ImGui::EndCombo();
  }
  if (ImGui::BeginCombo("Digital-in mode", kDigInModeNames[dig_in_idx])) {
    for (int i = 0; i < kDigInModeCount; ++i) {
      bool sel = (i == dig_in_idx);
      if (ImGui::Selectable(kDigInModeNames[i], sel)) {
        dig_in_idx = i;
        changed = true;
      }
    }
    ImGui::EndCombo();
  }

  ImGui::SeparatorText("Pitch");
  if (ImGui::BeginCombo("Scale", seq::kScales[scale_idx].name)) {
    for (int i = 0; i < seq::kNumScales; ++i) {
      bool sel = (i == scale_idx);
      if (ImGui::Selectable(seq::kScales[i].name, sel)) {
        scale_idx = i;
        changed = true;
      }
    }
    ImGui::EndCombo();
  }
  changed |= ImGui::SliderInt("Octaves",       &octs,       seq::kMinOctaves, seq::kMaxOctaves);
  changed |= ImGui::SliderInt("Start note",    &start_note, 0, 36);
  changed |= ImGui::SliderInt("Glide %",       &glide,      0, 100);
  changed |= ImGui::SliderInt("CV change %",   &cv_prob,    0, 100);
  changed |= ImGui::SliderInt("CV reach",      &cv_reach,   1, 24);

  ImGui::SeparatorText("Rhythm");
  changed |= ImGui::SliderInt("Euclid pulses", &euclid,     0, seq::kMaxSteps);
  changed |= ImGui::SliderInt("Euclid rotate", &euclid_rot, 0, seq::kMaxSteps - 1);
  changed |= ImGui::SliderInt("Swing %",       &swing,      0, 100);
  changed |= ImGui::SliderInt("Trig change %", &trig_prob,  0, 100);
  changed |= ImGui::SliderInt("Trig length %", &trig_len,   0, 100);

  ImGui::SeparatorText("Settings");
  if (ImGui::BeginCombo("CV source", kCvSourceNames[cv_source_idx])) {
    for (int i = 0; i < kCvSourceCount; ++i) {
      bool sel = (i == cv_source_idx);
      if (ImGui::Selectable(kCvSourceNames[i], sel)) {
        cv_source_idx = i;
        changed = true;
      }
    }
    ImGui::EndCombo();
  }

  ImGui::SeparatorText("Actions");
  ImGui::PushStyleColor(ImGuiCol_Button,        IM_COL32(140, 50, 50, 255));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(180, 70, 70, 255));
  ImGui::PushStyleColor(ImGuiCol_ButtonActive,  IM_COL32(110, 40, 40, 255));
  if (ImGui::Button("Clear CV", ImVec2(140, 0))) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ActionClearCv(nullptr);
  }
  ImGui::SameLine();
  if (ImGui::Button("Clear Trig", ImVec2(140, 0))) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ActionClearTriggers(nullptr);
  }
  ImGui::PopStyleColor(3);
  if (ImGui::Button("Rotate Back", ImVec2(140, 0))) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ActionRotateBack(nullptr);
  }
  ImGui::SameLine();
  if (ImGui::Button("Rotate Fwd", ImVec2(140, 0))) {
    std::lock_guard<std::mutex> lk(g_mutex);
    ActionRotateFwd(nullptr);
  }

  if (changed) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_run_item       ->set_value(play_on);
    g_scale_item     ->set_selected_index(scale_idx);
    g_cv_prob_item   ->set_value(cv_prob);
    g_trig_prob_item ->set_value(trig_prob);
    g_trig_length_item->set_value(trig_len);
    g_steps_item     ->set_value(steps);
    g_octaves_item   ->set_value(octs);
    g_start_note_item->set_value(start_note);
    g_glide_item     ->set_value(glide);
    g_cv_reach_item  ->set_value(cv_reach);
    g_euclid_item    ->set_value(euclid);
    g_euclid_rot_item->set_value(euclid_rot);
    g_step_rate_item ->set_selected_index(step_rate_idx);
    g_cv_source_item ->set_selected_index(cv_source_idx);
    g_dig_in_item    ->set_selected_index(dig_in_idx);
    g_swing_item     ->set_value(swing);
    OnMenuCommit(nullptr);
  }

  ImGui::End();
}

// ============================================================
//  Quick Nav window — sim-only navigation shortcuts
// ============================================================
// Direct buttons for things you'd otherwise have to encoder-dance for.
// None of these will exist on the physical module — they're here so
// the sim is comfortable to operate with a mouse. The OLED menu (driven
// by the Hardware window's encoder mirror) is still the canonical edit
// surface, and the same actions are reachable that way.
static void RenderQuickNavWindow() {
  ImGui::SetNextWindowPos (ImVec2(880, 550), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(510, 350), ImGuiCond_FirstUseEver);
  ImGui::Begin("Quick Nav (sim only)");

  ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f),
                     "Sim shortcuts — not on hardware.");
  ImGui::Separator();

  ImGui::SeparatorText("Navigation");
  if (ImGui::Button("MENU  (M)", ImVec2(160, 36))) DoOpenMainMenu();
  ImGui::SameLine();
  if (ImGui::Button("BACK",      ImVec2(100, 36))) DoBack();
  ImGui::SameLine();
  if (ImGui::Button("HOME  (H)", ImVec2(160, 36))) DoGoHome();

  ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "Jump straight to a category:");
  if (ImGui::Button("Clock",   ImVec2(100, 0))) DoOpenSubmenu(&g_clock_menu);
  ImGui::SameLine();
  if (ImGui::Button("Pitch",   ImVec2(100, 0))) DoOpenSubmenu(&g_pitch_menu);
  ImGui::SameLine();
  if (ImGui::Button("Rhythm",  ImVec2(100, 0))) DoOpenSubmenu(&g_rhythm_menu);
  ImGui::SameLine();
  if (ImGui::Button("Actions", ImVec2(100, 0))) DoOpenSubmenu(&g_actions_menu);
  ImGui::SameLine();
  if (ImGui::Button("Settings",ImVec2(100, 0))) DoOpenSubmenu(&g_settings_menu);

  ImGui::SeparatorText("Menu shortcuts (only when a menu is on top)");
  const bool in_menu = (TopMenuList() != nullptr);
  if (!in_menu) ImGui::BeginDisabled();
  for (int i = 1; i <= 9; ++i) {
    char lbl[3] = { static_cast<char>('0' + i), 0, 0 };
    if (i > 1) ImGui::SameLine();
    if (ImGui::Button(lbl, ImVec2(28, 0))) DoMenuJump(i - 1);
  }
  if (!in_menu) ImGui::EndDisabled();

  ImGui::SeparatorText("Sim-only keyboard reference");
  ImGui::BeginTable("simkeys", 2, ImGuiTableFlags_SizingFixedFit);
  auto row = [](const char* k, const char* v) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn(); ImGui::TextColored(ImVec4(0.8f, 0.9f, 1.0f, 1.0f), "%s", k);
    ImGui::TableNextColumn(); ImGui::Text("%s", v);
  };
  row("P",       "Play / Stop transport");
  row("S",       "Toggle internal clock generator");
  row("T",       "Tap tempo");
  row("V",       "Cycle playback layout (Grid / Piano Roll)");
  row("M",       "Open main menu");
  row("H",       "Home — return to playback view");
  row("A",       "Toggle audition audio");
  row("1 .. 9",  "Jump to menu item N");
  row("Esc / Q", "Quit");
  ImGui::EndTable();

  ImGui::End();
}

// ============================================================
//  Keyboard
// ============================================================
static void OnKey(GLFWwindow* win, int key, int /*sc*/, int action, int /*mods*/) {
  if (action != GLFW_PRESS && action != GLFW_REPEAT) return;
  switch (key) {
    case GLFW_KEY_LEFT:  DoEncoderRotate(-1); break;
    case GLFW_KEY_RIGHT: DoEncoderRotate(+1); break;
    case GLFW_KEY_SPACE:
      if (action == GLFW_PRESS) DoEncoderPress();
      break;
    case GLFW_KEY_BACKSPACE:
      if (action == GLFW_PRESS) DoEncoderLongPress();
      break;
    // Number keys 1-9: jump directly to that submenu, but only when the
    // root list is on top (avoids weird jumps from inside an editor).
    case GLFW_KEY_1: case GLFW_KEY_2: case GLFW_KEY_3:
    case GLFW_KEY_4: case GLFW_KEY_5: case GLFW_KEY_6:
    case GLFW_KEY_7: case GLFW_KEY_8: case GLFW_KEY_9:
      if (action == GLFW_PRESS) DoMenuJump(key - GLFW_KEY_1);
      break;
    case GLFW_KEY_G:
      if (action == GLFW_PRESS) g_manual_pulse_request.store(true);
      break;
    case GLFW_KEY_D:
      if (action == GLFW_PRESS) g_digital_pulse_request.store(true);
      break;
    case GLFW_KEY_S:
      // Toggle clock source Ext <-> Int.
      if (action == GLFW_PRESS) {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (g_clock_src_item) {
          g_clock_src_item->set_selected_index(
              g_clock_src_item->selected_index() == 1 ? 0 : 1);
          OnMenuCommit(nullptr);
        }
      }
      break;
    case GLFW_KEY_R:
      if (action == GLFW_PRESS) g_reset_request.store(true);
      break;
    case GLFW_KEY_V:
      if (action == GLFW_PRESS) DoCyclePlaybackLayout();
      break;
    case GLFW_KEY_TAB:
      if (action == GLFW_PRESS) DoCycleVoice();
      break;
    case GLFW_KEY_M:
      if (action == GLFW_PRESS) DoOpenMainMenu();
      break;
    case GLFW_KEY_H:
      if (action == GLFW_PRESS) DoGoHome();
      break;
    case GLFW_KEY_P:
      if (action == GLFW_PRESS) DoTogglePlay();
      break;
    case GLFW_KEY_T:
      if (action == GLFW_PRESS) DoTapTempo();
      break;
    case GLFW_KEY_A:
      if (action == GLFW_PRESS) {
        g_audition_enabled.store(!g_audition_enabled.load());
      }
      break;
    case GLFW_KEY_ESCAPE:
    case GLFW_KEY_Q:
      if (action == GLFW_PRESS) glfwSetWindowShouldClose(win, GLFW_TRUE);
      break;
    default: break;
  }
}

// ============================================================
//  Audition audio callback
// ============================================================
static int AuditionCb(const void* /*input*/, void* output,
                      unsigned long frames,
                      const PaStreamCallbackTimeInfo* /*time*/,
                      PaStreamCallbackFlags /*flags*/,
                      void* /*user*/) {
  auto* out = static_cast<float*>(output);

  if (!g_audition_enabled.load(std::memory_order_relaxed)) {
    std::memset(output, 0, sizeof(float) * frames * 2);
    return paContinue;
  }

  const int   dac_bits     = g_dac_bits.load(std::memory_order_relaxed);
  const float volume       = g_audition_volume.load(std::memory_order_relaxed);
  const float attack_ms    = g_audition_attack_ms.load(std::memory_order_relaxed);
  const float release_ms   = g_audition_release_ms.load(std::memory_order_relaxed);
  const float pitch_offset = g_audition_pitch_semis.load(std::memory_order_relaxed);

  // Pitch-transpose changes invalidate every voice's frequency cache.
  const bool pitch_changed = (pitch_offset != g_audio_last_pitch);
  g_audio_last_pitch = pitch_offset;

  const float atk_per_s = 1.0f / (attack_ms  * 0.001f * kAudioSampleRate);
  const float rel_per_s = 1.0f / (release_ms * 0.001f * kAudioSampleRate);

  // Per-buffer setup for each voice: env transitions + glide retarget.
  for (int v = 0; v < seq::Sequencer::kVoiceCount; ++v) {
    AudioVoice&    av       = g_audio_voices[v];
    const uint16_t target   = g_voice_dac[v].load(std::memory_order_relaxed);
    const uint32_t glide_ms = g_voice_glide_ms[v].load(std::memory_order_relaxed);
    const bool     trig     = g_voice_trig[v].load(std::memory_order_relaxed);

    if (trig && !av.prev_trig)      av.env_stage = EnvStage::Attack;
    else if (!trig && av.prev_trig) av.env_stage = EnvStage::Release;
    av.prev_trig = trig;

    if (av.cv < 0.0f) av.cv = static_cast<float>(target);
    if (target != av.last_target) {
      av.last_target = target;
      av.glide_from  = av.cv;
      av.glide_to    = static_cast<float>(target);
      av.glide_total = glide_ms * kAudioSampleRate / 1000u;
      av.glide_samp  = 0;
    }
    if (pitch_changed) av.cvq = -1.0e9f;
  }

  for (unsigned long i = 0; i < frames; ++i) {
    float mix = 0.0f;
    for (int v = 0; v < seq::Sequencer::kVoiceCount; ++v) {
      AudioVoice& av = g_audio_voices[v];

      // Per-sample linear glide (own glide rather than an engine value
      // sampled once per buffer, so it can quantize every sample to the
      // DAC grid — that's what makes a 12-bit glide audibly stepped).
      if (av.glide_samp < av.glide_total) {
        const float t = static_cast<float>(av.glide_samp) /
                        static_cast<float>(av.glide_total);
        av.cv = av.glide_from + (av.glide_to - av.glide_from) * t;
        ++av.glide_samp;
      } else {
        av.cv = av.glide_to;
      }
      // Quantize to the selected DAC grid (12-bit native; 16-bit adds
      // 4 fractional bits → 1/16-unit steps).
      const float cvq = (dac_bits >= 16)
          ? std::round(av.cv * 16.0f) * 0.0625f
          : std::round(av.cv);
      if (cvq != av.cvq) {
        av.cvq = cvq;
        const float midi = 24.0f + cvq / 68.0f + pitch_offset;
        const float freq = 440.0f * std::pow(2.0f, (midi - 69.0f) / 12.0f);
        av.phase_inc = kTwoPi * freq / static_cast<float>(kAudioSampleRate);
      }
      switch (av.env_stage) {
        case EnvStage::Attack:
          av.env += atk_per_s;
          if (av.env >= 1.0f) { av.env = 1.0f; av.env_stage = EnvStage::Sustain; }
          break;
        case EnvStage::Sustain:
          av.env = 1.0f;
          break;
        case EnvStage::Release:
          av.env -= rel_per_s;
          if (av.env <= 0.0f) { av.env = 0.0f; av.env_stage = EnvStage::Idle; }
          break;
        case EnvStage::Idle:
        default:
          av.env = 0.0f;
          break;
      }
      // Muted voices still advance phase/env (so unmuting is seamless)
      // but contribute nothing to the mix.
      if (!g_voice_mute[v].load(std::memory_order_relaxed)) {
        mix += std::sin(av.phase) * av.env;
      }
      av.phase += av.phase_inc;
      if (av.phase >  kTwoPi) av.phase -= kTwoPi;
      if (av.phase < -kTwoPi) av.phase += kTwoPi;
    }
    // Sum the voices and clamp — volume controls headroom (4 voices at
    // full env sum to ±4 before the volume scale).
    float s = mix * volume;
    if (s >  1.0f) s =  1.0f;
    if (s < -1.0f) s = -1.0f;
    out[2 * i + 0] = s;
    out[2 * i + 1] = s;
  }
  return paContinue;
}

// ============================================================
//  Entry
// ============================================================
int main() {
  BuildMenu();   // App also pushes its PlaybackView as the view-stack root.

  if (!glfwInit()) { std::fprintf(stderr, "glfwInit failed\n"); return 1; }
  glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
  glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
  glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);

  GLFWwindow* win = glfwCreateWindow(
      1400, 920, "Generative Sequencer — Playground", nullptr, nullptr);
  if (!win) { glfwTerminate(); return 1; }
  glfwMakeContextCurrent(win);
  glfwSwapInterval(1);
  glfwSetKeyCallback(win, [](GLFWwindow* w, int k, int sc, int a, int m) {
    OnKey(w, k, sc, a, m);
  });

  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGui::StyleColorsDark();
  ImGui_ImplGlfw_InitForOpenGL(win, true);
  ImGui_ImplOpenGL3_Init("#version 150");

  // PortAudio for audition. Stream always runs (callback emits silence
  // when audition is disabled) — simpler than opening/closing on demand.
  bool audio_ok = false;
  PaStream* audio_stream = nullptr;
  if (Pa_Initialize() == paNoError) {
    PaError err = Pa_OpenDefaultStream(&audio_stream,
                                       0, 2, paFloat32,
                                       kAudioSampleRate, 256,
                                       AuditionCb, nullptr);
    if (err == paNoError && Pa_StartStream(audio_stream) == paNoError) {
      audio_ok = true;
    } else {
      std::fprintf(stderr, "PortAudio failed: %s\n", Pa_GetErrorText(err));
    }
  } else {
    std::fprintf(stderr, "PortAudio Init failed\n");
  }

  std::thread clock_thread(ClockThreadMain);

  // Periodic state-save tick — every 2 seconds, persist sim state.
  // Covers Sim-window slider changes + live cv/trig mutations that
  // OnMenuCommit doesn't get fired for.
  auto last_save = std::chrono::steady_clock::now();

  while (!glfwWindowShouldClose(win)) {
    glfwPollEvents();
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();
    // ---- Main menu bar — view toggles, key hints ----
    if (ImGui::BeginMainMenuBar()) {
      if (ImGui::BeginMenu("View")) {
        ImGui::MenuItem("OLED 128x64",         nullptr, &g_show_oled);
        ImGui::MenuItem("Hardware (mirror)",   nullptr, &g_show_hardware);
        ImGui::MenuItem("Quick Nav",           nullptr, &g_show_quicknav);
        ImGui::MenuItem("Params",              nullptr, &g_show_params);
        ImGui::MenuItem("Sim",                 nullptr, &g_show_sim);
        ImGui::MenuItem("Inspector",           nullptr, &g_show_inspector);
        ImGui::Separator();
        if (ImGui::MenuItem("Show all"))    {
          g_show_oled = g_show_hardware = g_show_quicknav =
          g_show_params = g_show_sim = g_show_inspector = true;
        }
        if (ImGui::MenuItem("OLED + Hardware only")) {
          g_show_oled = g_show_hardware = true;
          g_show_quicknav = g_show_params = g_show_sim = g_show_inspector = false;
        }
        ImGui::EndMenu();
      }
      if (ImGui::BeginMenu("Transport")) {
        bool playing = false;
        {
          std::lock_guard<std::mutex> lk(g_mutex);
          if (g_run_item) playing = g_run_item->value();
        }
        if (ImGui::MenuItem(playing ? "Stop  (P)" : "Play  (P)")) DoTogglePlay();
        if (ImGui::MenuItem("Reset transport (R)")) g_reset_request.store(true);
        if (ImGui::MenuItem("Tap tempo (T)"))      DoTapTempo();
        ImGui::EndMenu();
      }
      ImGui::EndMainMenuBar();
    }

    if (g_show_oled)      RenderOledWidget();
    if (g_show_hardware)  RenderHardwareWindow();
    if (g_show_quicknav)  RenderQuickNavWindow();
    if (g_show_params)    RenderParamsWindow();
    if (g_show_sim)       RenderSimWindow();
    if (g_show_inspector) RenderInspectorWindow();
    ImGui::Render();

    int w, h; glfwGetFramebufferSize(win, &w, &h);
    glViewport(0, 0, w, h);
    glClearColor(0.07f, 0.08f, 0.10f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    glfwSwapBuffers(win);

    // Periodic save — every 500 ms, capture Sim-window changes, layout
    // cycles, View menu toggles, and live cv/trig mutations that don't
    // fire OnMenuCommit. Tight enough that a quick kill rarely loses
    // unsaved state.
    const auto now = std::chrono::steady_clock::now();
    if (now - last_save > std::chrono::milliseconds(500)) {
      std::lock_guard<std::mutex> lk(g_mutex);
      SaveStateLocked();
      last_save = now;
    }
  }

  g_app_quitting.store(true);
  clock_thread.join();

  // Final save before tearing down — covers last-second edits.
  {
    std::lock_guard<std::mutex> lk(g_mutex);
    SaveStateLocked();
  }

  if (audio_ok && audio_stream) {
    Pa_StopStream(audio_stream);
    Pa_CloseStream(audio_stream);
  }
  Pa_Terminate();

  ImGui_ImplOpenGL3_Shutdown();
  ImGui_ImplGlfw_Shutdown();
  ImGui::DestroyContext();
  glfwDestroyWindow(win);
  glfwTerminate();

  delete g_scale_item;       delete g_cv_prob_item;
  delete g_trig_prob_item;   delete g_trig_length_item;
  delete g_steps_item;       delete g_octaves_item;
  delete g_start_note_item;  delete g_step_rate_item;
  delete g_clear_cv_item;    delete g_clear_trig_item;
  delete g_rotate_fwd_item;  delete g_rotate_back_item;
  delete g_run_item;         delete g_cv_source_item;
  delete g_dig_in_item;      delete g_step_dir_item;
  delete g_clock_src_item;   delete g_bpm_item;
  delete g_font_item;        delete g_glide_item;
  delete g_cv_reach_item;
  delete g_euclid_item;      delete g_euclid_rot_item;
  delete g_swing_item;       delete g_cv_lock_item;
  delete g_trig_lock_item;
  return 0;
}
