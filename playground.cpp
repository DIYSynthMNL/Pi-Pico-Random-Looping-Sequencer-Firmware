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
//  Shared state
// ============================================================
std::mutex             g_mutex;          // guards Sequencer + Menu items + scale buffer

seq::Sequencer         g_sequencer;
// Per-voice mirror of each Voice's params — the menu's working copy,
// one entry per voice. g_active_voice is the voice the menu currently
// edits and the active-voice playback views / audition follow.
seq::VoiceParams       g_vparams[seq::Sequencer::kVoiceCount];
std::atomic<int>       g_active_voice{0};
seq::SequencerParams   g_sparams;

// Quantizer scale buffer the host owns.
uint16_t               g_scale[seq::kMaxScaleNotes] = {0};
int                    g_scale_count    = 0;
int                    g_scale_idx      = -1;
int                    g_starting_note  = 12;
int                    g_octaves        = 1;

// Internal clock — the tempo + source now live in the engine
// (SequencerParams). The host just drives the menu items below.
std::atomic<bool>      g_manual_pulse_request{false};
std::atomic<bool>      g_reset_request{false};
std::atomic<bool>      g_app_quitting{false};

// Display-only mirrors for ImGui rendering (read without holding the mutex).
std::atomic<int>       g_disp_step{0};
std::atomic<uint16_t>  g_disp_dac{0};     // step target CV (12-bit, 0..4095)
std::atomic<bool>      g_disp_trig{false};
std::atomic<uint32_t>  g_glide_ms{0};     // glide duration of the current step
std::atomic<uint32_t>  g_clock_edge_ms{0};// last clock-edge time — pulse blink

// "Armed" — transport is enabled but no step has fired yet, i.e. the
// engine is waiting for the first clock edge. Set when the transport
// flips on, cleared once a step advances. Drives the playback view's
// "waiting for clock" overlay.
std::atomic<bool>      g_armed{false};
std::atomic<uint32_t>  g_arm_ms{0};       // host-ms when the transport armed

// "VOICE n" overlay deadline — set when the active voice is cycled, so
// the playback view flashes which voice is now selected.
std::atomic<uint32_t>  g_voice_flash_until_ms{0};

// Simulated DAC resolution — 12 (hardware-native) or 16 (sim-only, for
// A/B-ing glide smoothness). The audition callback quantizes its
// per-sample glide to this grid.
std::atomic<int>       g_dac_bits{12};
uint16_t               g_disp_cv[seq::kMaxSteps]      = {0};
uint8_t                g_disp_trig_grid[seq::kMaxSteps] = {0};

// Per-voice display snapshots — the scalars/arrays above mirror only
// the active voice; these hold all voices for the all-voices layout.
// Written by the clock thread under g_mutex.
int      g_disp_step_all[seq::Sequencer::kVoiceCount] = {0};
uint8_t  g_disp_trig_grid_all[seq::Sequencer::kVoiceCount][seq::kMaxSteps] = {{0}};

seq::FakeOled          g_oled;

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

// CV source labels — index = enum value.
constexpr const char*  kCvSourceNames[]   = { "Normal", "Test", "Tuning" };
constexpr int          kCvSourceCount     = 3;

// DigitalInMode labels — index = enum value (matches seq::DigitalInMode).
constexpr const char*  kDigInModeNames[]  = { "None", "Reset", "RunStop", "Freeze" };
constexpr int          kDigInModeCount    = 4;

// StepDirection labels — index = enum value (matches seq::StepDirection).
constexpr const char*  kStepDirNames[]    = { "Fwd", "Rev", "Pend", "Rand" };
constexpr int          kStepDirCount      = 4;

// Clock source labels — index 0 = external, 1 = internal.
constexpr const char*  kClockSrcNames[]   = { "Ext", "Int" };
constexpr int          kClockSrcCount     = 2;

// OLED font labels — index = seq::FontId value.
constexpr const char*  kFontNames[]       = { "Classic", "Spleen", "X11", "ProFont" };
constexpr int          kFontCount         = 4;

// Active-voice selector labels — index = voice number (#45 polyphony).
constexpr const char*  kVoiceNames[]      = { "V1", "V2", "V3", "V4" };
constexpr int          kVoiceCount        = seq::Sequencer::kVoiceCount;


// Step rate options — how long each step is relative to the incoming
// clock. Replaces the v0.8 "ClkDiv" / "ClkMult" pair. Internally maps
// to (divider, multiplier) — the engine still uses those fields but
// users never see them as separate numbers.
constexpr const char*  kStepRateNames[]   = {
  "/8", "/4", "/2", "x1", "x2", "x3", "x4", "x6", "x8"
};
constexpr int          kStepRateCount     = 9;
constexpr int          kStepRateDefault   = 3;   // "x1"
struct StepRateMapping { int div; int mult; };
constexpr StepRateMapping kStepRateMap[kStepRateCount] = {
  {8, 1}, {4, 1}, {2, 1},        // /8 /4 /2
  {1, 1},                         // x1 (default)
  {1, 2}, {1, 3}, {1, 4},        // x2 x3 x4
  {1, 6}, {1, 8},                // x6 x8 (triplet 16 / 32nd)
};

// Menu items + view stack — hierarchical now.
//
//   PlaybackView  (root, depth 1)
//     └─ g_main_menu      (depth 2)
//         ├─ Run                       (toggle, inline)
//         ├─ CLOCK >  → g_clock_menu   (depth 3)
//         ├─ PITCH >  → g_pitch_menu   (depth 3)
//         ├─ RHYTHM > → g_rhythm_menu  (depth 3)
//         └─ ACTIONS> → g_actions_menu (depth 3)
//
// Long-press pops at every level (PlaybackView at depth 1 cycles its
// layout instead). The encoder's number-key shortcuts (1-9) jump within
// whichever MenuListView happens to be on top.
std::vector<const char*>  g_scale_names;
seq::ViewStack            g_views;
seq::MenuListView         g_clock_menu;
seq::MenuListView         g_pitch_menu;
seq::MenuListView         g_rhythm_menu;
seq::MenuListView         g_actions_menu;
seq::MenuListView         g_settings_menu;

// Category-menu title strings — rebuilt with the active voice so the
// menu header always shows which voice you're editing (even when the
// "Voice" selector row has scrolled off). SetTitle stores the pointer,
// so rewriting these buffers in place updates the header live.
char g_menu_title[5][24] = {};

seq::SingleSelectItem*    g_scale_item        = nullptr;
seq::NumericalItem*       g_cv_prob_item      = nullptr;
seq::NumericalItem*       g_trig_prob_item    = nullptr;
seq::NumericalItem*       g_trig_length_item  = nullptr;
seq::NumericalItem*       g_steps_item        = nullptr;
seq::NumericalItem*       g_octaves_item      = nullptr;
seq::NumericalItem*       g_start_note_item   = nullptr;
seq::NumericalItem*       g_glide_item        = nullptr;  // #36 glide
seq::NumericalItem*       g_cv_reach_item     = nullptr;  // #41 CV reach
seq::NumericalItem*       g_euclid_item       = nullptr;  // #37 euclid pulses
seq::NumericalItem*       g_euclid_rot_item   = nullptr;  // #37 euclid rotate
seq::NumericalItem*       g_swing_item        = nullptr;  // #39 swing
seq::StepLockItem*        g_cv_lock_item      = nullptr;  // #40 per-step CV lock
seq::StepLockItem*        g_trig_lock_item    = nullptr;  // #40 per-step trig lock
// Replaced ClkDiv + ClkMult with a single Step rate, rendered as a
// 3x3 grid on the OLED.
seq::GridSelectItem*      g_step_rate_item    = nullptr;
seq::ActionItem*          g_clear_cv_item     = nullptr;  // audit 2a
seq::ActionItem*          g_clear_trig_item   = nullptr;  // audit 2a
seq::ActionItem*          g_rotate_fwd_item   = nullptr;  // #44 pattern rotate
seq::ActionItem*          g_rotate_back_item  = nullptr;  // #44 pattern rotate
seq::ToggleItem*          g_run_item          = nullptr;  // audit 2f
seq::GridSelectItem*      g_cv_source_item    = nullptr;
seq::GridSelectItem*      g_dig_in_item       = nullptr;  // audit 2e
seq::GridSelectItem*      g_step_dir_item     = nullptr;
seq::GridSelectItem*      g_clock_src_item    = nullptr;  // #43 Ext/Int clock
seq::NumericalItem*       g_bpm_item          = nullptr;  // #43 internal BPM
seq::GridSelectItem*      g_font_item         = nullptr;  // Settings: OLED font
seq::GridSelectItem*      g_voice_item        = nullptr;  // #45 active voice 1-4

// Stateless — one shared instance for every submenu's "< Back" row.
seq::BackItem             g_back_item;

// Section dividers shared across the category menus — "GLOBAL" for
// module-wide params, "VOICE" for per-voice ones. The voice number
// isn't repeated here — the "Voice" selector row just above owns it.
seq::SectionHeaderItem    g_global_header{"GLOBAL"};
seq::SectionHeaderItem    g_voice_header{"VOICE"};

// Item arrays per menu (must outlive the MenuListViews).
std::vector<seq::MenuItem*> g_clock_items;
std::vector<seq::MenuItem*> g_pitch_items;
std::vector<seq::MenuItem*> g_rhythm_items;
std::vector<seq::MenuItem*> g_actions_items;
std::vector<seq::MenuItem*> g_settings_items;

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

// MainMenuView is defined later (it needs Play toggle and submenu
// list views which exist in this file lower down). PlaybackView's
// OnPress wants to push the main view — go through this trampoline.
static seq::View* MainView();

// Milliseconds since the steady-clock epoch. Used by views that want
// to animate (step pulse halo, trig flash, etc.).
static uint32_t NowMs() {
  return static_cast<uint32_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
}
// MainMenuView::OnPress toggles g_run_item directly (it's already
// under the mutex from DoEncoderPress) and then fires OnMenuCommit
// to sync into engine params — declared below, used above.
static void OnMenuCommit(void*);

// Persistence helpers — defined further down so they can reference
// PlaybackView / Voice / etc., but forward-declared here because
// OnMenuCommit calls SaveStateLocked.
static void SaveStateLocked();
static void LoadStateLocked();
// Defined with OnMenuCommit; LoadStateLocked calls it to point the menu
// items at the restored active voice.
static void LoadMenuItemsFromActiveVoice();

// Suppressed during BuildMenu's startup sequence so the first
// OnMenuCommit doesn't write a half-initialised state to disk.
static bool g_state_loading = false;


// ============================================================
//  Scale rebuild
// ============================================================
static void RebuildScale_locked() {
  if (g_scale_idx < 0 || g_scale_idx >= seq::kNumScales) g_scale_idx = 0;
  g_scale_count = seq::BuildScale(seq::kScales[g_scale_idx],
                                  g_starting_note + 12,
                                  g_octaves, g_scale);
  g_sparams.scale        = g_scale;
  g_sparams.scale_length = g_scale_count;
  g_sequencer.SetParams(g_sparams);
}

// ============================================================
//  One-shot actions (audit 2a)
// ============================================================
// Called by the corresponding ActionItem when pressed in the menu. The
// caller already holds g_mutex (the menu OnPress path runs under lock),
// so these touch engine state directly.
static void ActionClearCv(void* /*user*/) {
  g_sequencer.voice(g_active_voice.load()).ClearCv(g_scale, g_scale_count);
}
static void ActionClearTriggers(void* /*user*/) {
  g_sequencer.voice(g_active_voice.load()).ClearTriggers();
}
static void ActionRotateFwd(void* /*user*/) {
  g_sequencer.voice(g_active_voice.load()).RotatePattern(+1);
}
static void ActionRotateBack(void* /*user*/) {
  g_sequencer.voice(g_active_voice.load()).RotatePattern(-1);
}

// ============================================================
//  Note-name helper — DAC → "C3" / "D#4" etc.
// ============================================================
// Matches the audition's pitch model: DAC 0 = MIDI 24 = C1, every 68
// DAC units = 1 semitone. Used by the OLED PlaybackView, the engine
// inspector's CV-bar labels, and the active-scale-notes panel.
namespace {
constexpr const char* kNoteNames[12] = {
  "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
};
}  // namespace

static void DacToNoteName(uint16_t dac, char* out, int cap) {
  const int midi      = 24 + static_cast<int>(dac) / 68;
  const int idx       = ((midi % 12) + 12) % 12;
  const int octave    = (midi / 12) - 1;   // MIDI 24 = C1
  std::snprintf(out, cap, "%s%d", kNoteNames[idx], octave);
}

// Tight proportional text rendering — advances by each glyph's actual
// content width plus an *absolute* (not scaled) gap of `gap` pixels.
// gap=1 stays a single oled pixel even at 2x scale so chars don't
// glue together. Returns x of the column just past the last drawn
// pixel.
static int DrawTightText(seq::FakeOled& oled, int x, int y, const char* s,
                         int scale = 1, int gap = 1) {
  int pen = x;
  for (const char* p = s; *p; ++p) {
    const uint8_t* g = seq::FakeOled::Glyph(*p);
    int left = 6, right = -1;
    for (int c = 0; c < 6; ++c) {
      if (g[c] != 0) { if (c < left) left = c; if (c > right) right = c; }
    }
    if (right < left) { pen += 3 * scale; continue; }   // empty glyph (space)
    for (int c = left; c <= right; ++c) {
      const uint8_t bits = g[c];
      for (int row = 0; row < 8; ++row) {
        if (bits & (1u << row)) {
          if (scale == 1) {
            oled.Px(pen + (c - left), y + row, true);
          } else {
            oled.FillRect(pen + (c - left) * scale, y + row * scale,
                          scale, scale, true);
          }
        }
      }
    }
    pen += (right - left + 1) * scale + gap;
  }
  return pen;
}

// ============================================================
//  Icons — 6x8 pixel bitmaps drawn directly into the OLED buffer
// ============================================================
// Each icon is 6 columns × 8 rows, bit 0 = top row. Same encoding as
// the FakeOled font glyphs. Drawn by DrawIcon, which respects the
// `on` flag (so icons over an inverted background render correctly).
namespace icons {

struct Icon6x8 { uint8_t cols[6]; };

constexpr Icon6x8 kPlay    = {{0xFF, 0x7E, 0x3C, 0x18, 0x00, 0x00}};  // right-pointing triangle
constexpr Icon6x8 kStop    = {{0x00, 0x7E, 0x7E, 0x7E, 0x7E, 0x00}};  // filled square
constexpr Icon6x8 kPause   = {{0x00, 0x7E, 0x7E, 0x00, 0x7E, 0x7E}};
[[maybe_unused]] constexpr Icon6x8 kNote    = {{0x00, 0x30, 0xFF, 0x00, 0x18, 0x1C}};
constexpr Icon6x8 kTrig    = {{0xFF, 0x03, 0x03, 0xFF, 0x80, 0x80}};  // pulse shape
[[maybe_unused]] constexpr Icon6x8 kDice    = {{0x7E, 0x49, 0x65, 0x49, 0x7E, 0x00}};
constexpr Icon6x8 kReset   = {{0x3C, 0x42, 0x81, 0x81, 0x42, 0x18}};
[[maybe_unused]] constexpr Icon6x8 kLoop    = {{0x3C, 0x42, 0x81, 0x91, 0x42, 0x3C}};
[[maybe_unused]] constexpr Icon6x8 kArrowUp = {{0x08, 0x0C, 0xFE, 0xFE, 0x0C, 0x08}};
[[maybe_unused]] constexpr Icon6x8 kArrowDn = {{0x10, 0x30, 0x7F, 0x7F, 0x30, 0x10}};
// Direction indicators — column-major 6 bytes, rows 0..7 LSB first.
// kArrowR/kArrowL = single chevron; kPendulum = two chevrons back-to-back;
// kDiceQ = "?" for random.
constexpr Icon6x8 kArrowR  = {{0x18, 0x3C, 0x7E, 0xFF, 0x18, 0x18}};
constexpr Icon6x8 kArrowL  = {{0x18, 0x18, 0xFF, 0x7E, 0x3C, 0x18}};
constexpr Icon6x8 kPendulum= {{0x18, 0xFF, 0x7E, 0x7E, 0xFF, 0x18}};
constexpr Icon6x8 kDiceQ   = {{0x00, 0x06, 0x01, 0xB1, 0x0E, 0x00}};

static void Draw(seq::FakeOled& oled, const Icon6x8& icon,
                 int x, int y, bool on = true) {
  for (int col = 0; col < 6; ++col) {
    const uint8_t bits = icon.cols[col];
    for (int row = 0; row < 8; ++row) {
      if (bits & (1u << row)) oled.Px(x + col, y + row, on);
    }
  }
}

}  // namespace icons

// ============================================================
//  PlaybackView — OLED home screen showing the engine in motion
// ============================================================
// Sits at the bottom of the view stack. Encoder click pushes the menu
// list on top of it; long-press cycles between playback layouts.
class PlaybackView : public seq::View {
 public:
  enum class Layout : uint8_t {
    Grid      = 0,
    PianoRoll = 1,
    Scope     = 2,
    Card      = 3,
    Overview  = 4,
    Ring      = 5,
    AllVoices = 6,
    Count     = 7
  };

  void Draw(seq::FakeOled& oled) const override {
    oled.Clear();   // critical — without this, previous frames' pixels
                    // (especially the menu's, after popping back) bleed
                    // through and ghost the playback view.
    UpdateTrailAndScope();
    DrawHeader(oled);
    switch (layout_) {
      case Layout::PianoRoll: DrawPianoRoll(oled); break;
      case Layout::Scope:     DrawScope(oled);     break;
      case Layout::Card:      DrawCard(oled);      break;
      case Layout::Overview:  DrawOverview(oled);  break;
      case Layout::Ring:      DrawRing(oled);      break;
      case Layout::AllVoices: DrawAllVoices(oled); break;
      case Layout::Grid:
      default:                DrawGrid(oled);      break;
    }
    DrawIdleOverlay(oled);
    DrawVoiceFlash(oled);
    DrawLayoutHint(oled);
  }

  // Click → enter the menu.
  void OnPress() override {
    if (stack()) stack()->Push(MainView());
  }

  // Rotate at the root cycles through playback layouts. Positive delta
  // = next layout, negative = previous. (Long-press used to do this,
  // but Rex's encoder model assigns long-press to "back" — and the
  // root has nowhere to back out to.)
  void OnRotate(int delta) override {
    if (delta > 0) CycleLayout(/*forward=*/true);
    else if (delta < 0) CycleLayout(/*forward=*/false);
  }

  // Long-press is a no-op at depth 1 (nothing to pop to).
  void OnLongPress() override {}

  // Exposed so the keyboard handler / Encoder & Inputs window can also
  // cycle layouts without going through the rotation path.
  void CycleLayout(bool forward = true) {
    const int count = static_cast<int>(Layout::Count);
    const int cur   = static_cast<int>(layout_);
    const int next  = forward ? (cur + 1) % count
                              : (cur - 1 + count) % count;
    layout_ = static_cast<Layout>(next);
    hint_frames_remaining_ = 60;   // ~1 s at 60 fps
  }
  Layout layout() const { return layout_; }

 private:
  Layout      layout_                = Layout::Grid;
  mutable int hint_frames_remaining_ = 0;
  // Animation state — driven by NowMs() comparisons in Draw.
  mutable int      last_step_seen_       = -1;
  mutable uint32_t step_pulse_started_ms_ = 0;
  mutable bool     last_trig_seen_        = false;
  mutable uint32_t trig_pulse_started_ms_ = 0;

  // Trail of recently played step indices — used by Grid + PianoRoll
  // to visualise pendulum/random movement. Newest first. -1 = empty.
  static constexpr int kTrailLen = 4;
  mutable int trail_[kTrailLen] = { -1, -1, -1, -1 };

  // Rolling CV history for the Scope layout. Sampled once per step
  // change. Newest at scope_head_; we render right-to-left from there.
  static constexpr int kScopeLen = 32;
  mutable uint16_t scope_cv_[kScopeLen]   = {0};
  mutable uint8_t  scope_trig_[kScopeLen] = {0};
  mutable int      scope_head_            = 0;
  mutable int      scope_filled_          = 0;

  // Called once per Draw — pushes step into trail/scope buffers if the
  // playhead has advanced. ALSO owns the step-pulse animation timestamp
  // and the shared last_step_seen_ counter (previously only DrawGrid
  // touched last_step_seen_, which meant trail/scope thought the step
  // changed every frame in non-Grid layouts → trail collapsed and
  // scope sampled at 60 Hz instead of once per step).
  void UpdateTrailAndScope() const {
    const int step = g_disp_step.load();
    if (step == last_step_seen_) return;
    last_step_seen_        = step;
    step_pulse_started_ms_ = NowMs();
    for (int i = kTrailLen - 1; i > 0; --i) trail_[i] = trail_[i - 1];
    trail_[0] = step;
    scope_cv_[scope_head_]   = g_disp_dac.load();
    scope_trig_[scope_head_] = g_disp_trig.load() ? 1 : 0;
    scope_head_ = (scope_head_ + 1) % kScopeLen;
    if (scope_filled_ < kScopeLen) ++scope_filled_;
  }

  void DrawHeader(seq::FakeOled& oled) const {
    const int  step  = g_disp_step.load();
    const int  steps = g_steps_item ? g_steps_item->value() : 16;
    const bool run   = g_run_item  ? g_run_item->value()    : false;
    const char* scale = (g_scale_idx >= 0 && g_scale_idx < seq::kNumScales)
                        ? seq::kScales[g_scale_idx].name : "";

    char now_note[8];
    DacToNoteName(g_disp_dac.load(), now_note, sizeof(now_note));

    // Play/Stop icon at the far left, then text.
    icons::Draw(oled, run ? icons::kPlay : icons::kStop, 1, 1);
    // Clock-pulse halo — a brief ring around the transport icon on each
    // clock edge (internal or external), so a running clock is visible
    // at its actual rate. ~60 ms flash.
    if (NowMs() - g_clock_edge_ms.load() < 60) {
      oled.Rect(0, 0, 8, 10);
    }
    // Note name first, with tight kerning — fixed-pitch rendering made
    // "C3" look like "C 3" because both have sparse edge columns. After
    // tight render, advance to the next 6-px slot for the rest of the
    // header (so the scale name lines up at a stable column).
    int pen = DrawTightText(oled, 10, 1, now_note);
    // Pad to column x=32 so the tail always starts at the same place
    // regardless of note width — keeps the rest of the header stable.
    if (pen < 32) pen = 32;
    // "Vn scl 05/16" — active voice, 3-char scale abbreviation, step
    // counter. Scale is abbreviated to keep room for the voice tag;
    // the full name lives in the Pitch menu and the Card layout.
    char tail[24];
    std::snprintf(tail, sizeof(tail), "V%d %-3.3s %02d/%02d",
                  g_active_voice.load() + 1, scale, step + 1, steps);
    oled.Text(pen, 1, tail);

    // Direction indicator just to the left of the trig area. Picks an
    // icon based on the current step direction so pendulum/random are
    // distinguishable from forward/reverse at a glance.
    if (g_step_dir_item) {
      const auto dir = static_cast<seq::StepDirection>(
          g_step_dir_item->selected_index());
      const icons::Icon6x8* dico = &icons::kArrowR;
      switch (dir) {
        case seq::StepDirection::Reverse:  dico = &icons::kArrowL;  break;
        case seq::StepDirection::Pendulum: dico = &icons::kPendulum;break;
        case seq::StepDirection::Random:   dico = &icons::kDiceQ;   break;
        case seq::StepDirection::Forward:
        default:                           dico = &icons::kArrowR;  break;
      }
      icons::Draw(oled, *dico, 112, 1);
    }

    // Live trig indicator on the right edge if the gate is high.
    // On the rising edge (transition off → on) we kick off a brief
    // outline flash around the icon so a fast gate is still visible.
    const bool trig = g_disp_trig.load();
    if (trig && !last_trig_seen_) {
      trig_pulse_started_ms_ = NowMs();
    }
    last_trig_seen_ = trig;
    if (trig) {
      icons::Draw(oled, icons::kTrig, 121, 1);
      const uint32_t age = NowMs() - trig_pulse_started_ms_;
      if (age < 80) {
        // Outline 1 px outside the icon, fades after ~80 ms.
        oled.Rect(119, -1, 9, 11);
      }
    }
  }

  void DrawLayoutHint(seq::FakeOled& oled) const {
    if (hint_frames_remaining_ <= 0) return;
    --hint_frames_remaining_;
    // Small "n/N" badge at top-right just after a layout switch.
    const int total = static_cast<int>(Layout::Count);
    const int idx   = static_cast<int>(layout_) + 1;
    char b[8];
    std::snprintf(b, sizeof(b), "%d/%d", idx, total);
    const int w = static_cast<int>(std::strlen(b)) * 6;
    oled.FillRect(128 - w - 2, 0, w + 2, 9, true);   // white badge
    oled.Text   (128 - w - 1, 1, b, false);
  }

  // ---- Layout 0: 8x2 grid, note letter + trig per cell ----
  void DrawGrid(seq::FakeOled& oled) const {
    const int  step  = g_disp_step.load();
    const int  steps = g_steps_item ? g_steps_item->value() : 16;

    // Pulse-age comes from step_pulse_started_ms_, which is updated by
    // UpdateTrailAndScope() at top of Draw() on every step change.
    const uint32_t pulse_age = NowMs() - step_pulse_started_ms_;

    constexpr int kCellW   = 16;
    constexpr int kCellH   = 26;
    constexpr int kGridTop = 11;

    auto cell_xy = [&](int i, int& cx, int& cy) {
      const int col = i % 8;
      const int row = i / 8;
      cx = col * kCellW;
      cy = kGridTop + row * kCellH;
    };

    // Trail: mark recently-played steps with small corner ticks. The
    // old full dotted-outline treatment got visually noisy with three
    // stacked ghosts, so this is lighter — corner ticks only, and just
    // the two most recent steps. Mostly visible in Pendulum/Random; in
    // Forward it reads as a short "where we came from" tail.
    for (int t = 1; t < kTrailLen && t <= 2; ++t) {
      const int idx = trail_[t];
      if (idx < 0 || idx >= steps) continue;
      if (idx == step) continue;   // don't ghost under the playhead
      int x, y;
      cell_xy(idx, x, y);
      const int leg = (t == 1) ? 3 : 2;   // older ghost = shorter ticks
      for (int k = 0; k < leg; ++k) {
        oled.Px(x + k,              y,                  true);
        oled.Px(x,                  y + k,              true);
        oled.Px(x + kCellW - 1 - k, y,                  true);
        oled.Px(x + kCellW - 1,     y + k,              true);
        oled.Px(x + k,              y + kCellH - 1,     true);
        oled.Px(x,                  y + kCellH - 1 - k, true);
        oled.Px(x + kCellW - 1 - k, y + kCellH - 1,     true);
        oled.Px(x + kCellW - 1,     y + kCellH - 1 - k, true);
      }
    }

    for (int i = 0; i < seq::kMaxSteps; ++i) {
      int x, y;
      cell_xy(i, x, y);
      const bool active = (i < steps);
      const bool trig   = g_disp_trig_grid[i] != 0;
      const bool is_cur = (i == step);

      if (!active) {
        oled.Px(x + kCellW / 2, y + kCellH / 2, true);
        continue;
      }
      if (is_cur) {
        oled.FillRect(x, y, kCellW, kCellH, true);
        // Pulse halo — expanding outline that fades in 150 ms after a
        // step change. Gives the playhead an "alive" feel.
        if (pulse_age < 150) {
          const int outset = (pulse_age < 50) ? 2 :
                             (pulse_age < 100) ? 1 : 0;
          if (outset > 0) {
            oled.Rect(x - outset, y - outset,
                      kCellW + outset * 2, kCellH + outset * 2);
          }
        }
      }

      char note_full[8];
      DacToNoteName(g_disp_cv[i], note_full, sizeof(note_full));
      char note_letters[4] = {0};
      int  nlen = 0;
      for (int k = 0; note_full[k] && nlen < 3; ++k) {
        const char c = note_full[k];
        if ((c >= 'A' && c <= 'G') || c == '#') note_letters[nlen++] = c;
      }
      const int note_w = nlen * 6;
      const int note_x = x + (kCellW - note_w) / 2;
      oled.Text(note_x, y + 3, note_letters, !is_cur);

      // Trig icon below the note (centred). Filled icon if trig on,
      // dim dot if off.
      const int trig_x = x + (kCellW - 6) / 2;
      const int trig_y = y + 14;
      if (trig) {
        icons::Draw(oled, icons::kTrig, trig_x, trig_y, !is_cur);
      } else {
        // single centre dot — "step exists, trig off"
        oled.Px(trig_x + 3, trig_y + 4, !is_cur);
      }
    }
  }

  // ---- Layout 1: piano roll — pitch contour ----
  void DrawPianoRoll(seq::FakeOled& oled) const {
    const int  step  = g_disp_step.load();
    const int  steps = g_steps_item ? g_steps_item->value() : 16;
    if (steps <= 0) return;

    // Auto-scale Y to the actual pitch range in the sequence (otherwise
    // a tight chromatic cluster wastes most of the screen).
    uint16_t cv_min = 4095, cv_max = 0;
    for (int i = 0; i < steps; ++i) {
      if (g_disp_cv[i] < cv_min) cv_min = g_disp_cv[i];
      if (g_disp_cv[i] > cv_max) cv_max = g_disp_cv[i];
    }
    if (cv_max <= cv_min) cv_max = cv_min + 1;

    constexpr int kGraphTop = 12;
    constexpr int kGraphBot = 48;
    constexpr int kGraphH   = kGraphBot - kGraphTop;
    constexpr int kTrigY    = 52;
    constexpr int kTrigSize = 6;

    const int step_w = 128 / steps;
    auto x_for = [&](int i) { return i * step_w + step_w / 2; };
    auto y_for = [&](uint16_t cv) {
      return kGraphBot -
             static_cast<int>((static_cast<int32_t>(cv - cv_min) * kGraphH) /
                              (cv_max - cv_min));
    };

    // Current-step vertical playhead (dashed)
    const int cx = x_for(step);
    for (int y = kGraphTop; y < kTrigY + kTrigSize; y += 2) oled.Px(cx, y, true);

    // Trail ghosts — small marker rings on previously played step
    // positions, sparser the further back. Sells pendulum/random by
    // showing the path the playhead took.
    for (int t = 1; t < kTrailLen; ++t) {
      const int idx = trail_[t];
      if (idx < 0 || idx >= steps) continue;
      if (idx == step) continue;
      const int tx = x_for(idx);
      const int ty = y_for(g_disp_cv[idx]);
      if (t == 1)      oled.Rect(tx - 2, ty - 2, 5, 5);
      else if (t == 2) { oled.Px(tx - 2, ty, true); oled.Px(tx + 2, ty, true);
                         oled.Px(tx, ty - 2, true); oled.Px(tx, ty + 2, true); }
      else              oled.Px(tx, ty, true);
    }

    // Pitch contour line — connect consecutive steps.
    for (int i = 0; i < steps; ++i) {
      const int x = x_for(i);
      const int y = y_for(g_disp_cv[i]);
      if (i > 0) {
        const int px = x_for(i - 1);
        const int py = y_for(g_disp_cv[i - 1]);
        oled.Line(px, py, x, y);
      }
      // Step dot (filled square at the point)
      oled.FillRect(x - 1, y - 1, 3, 3, true);
    }

    // Trig row beneath the graph
    for (int i = 0; i < steps; ++i) {
      const int x = i * step_w + (step_w - kTrigSize) / 2;
      const bool is_cur = (i == step);
      if (g_disp_trig_grid[i]) {
        oled.FillRect(x, kTrigY, kTrigSize, kTrigSize, true);
        if (is_cur) {
          // Punch out a dot so the current trig reads "selected".
          oled.Px(x + kTrigSize / 2, kTrigY + kTrigSize / 2, false);
        }
      } else {
        oled.Rect(x, kTrigY, kTrigSize, kTrigSize);
      }
    }

    // Tiny min/max note labels in the right margin so you can read
    // the y-axis range of the contour. Drawn over the rightmost step
    // — at 16 steps × 8 px each = 128 px there's no clean margin, so
    // we paint a thin dark strip first.
    char nmin[8], nmax[8];
    DacToNoteName(cv_min, nmin, sizeof(nmin));
    DacToNoteName(cv_max, nmax, sizeof(nmax));
    const int min_w = static_cast<int>(std::strlen(nmin)) * 6;
    const int max_w = static_cast<int>(std::strlen(nmax)) * 6;
    // Top-right = high range
    oled.FillRect(128 - max_w - 1, kGraphTop, max_w + 1, 8, false);
    oled.Text   (128 - max_w,     kGraphTop, nmax, true);
    // Bottom-right = low range, just above the trig row
    oled.FillRect(128 - min_w - 1, kGraphBot - 8, min_w + 1, 8, false);
    oled.Text   (128 - min_w,     kGraphBot - 8, nmin, true);
  }

  // ---- Layout 2: scope — rolling CV waveform over time ----
  // Time flows left → right; newest sample on the right. Auto-scales Y
  // to the recorded range so a tight melody still fills the screen.
  // Trig events render as tick marks along the bottom rail.
  void DrawScope(seq::FakeOled& oled) const {
    constexpr int kTop  = 12;
    constexpr int kBot  = 52;
    constexpr int kTickY = 56;
    if (scope_filled_ <= 0) {
      oled.Text(20, 28, "waiting for clock");
      return;
    }
    // Y-axis range = the pattern's pitch range (stable across pattern
    // wraps), not the rolling buffer's range (which jumps when the
    // sequence wraps and brings new lows/highs into the window).
    const int steps_now = g_steps_item ? g_steps_item->value() : 16;
    uint16_t lo = 4095, hi = 0;
    for (int i = 0; i < steps_now; ++i) {
      if (g_disp_cv[i] < lo) lo = g_disp_cv[i];
      if (g_disp_cv[i] > hi) hi = g_disp_cv[i];
    }
    if (hi <= lo) hi = lo + 1;
    const int kH = kBot - kTop;
    auto y_for = [&](uint16_t cv) {
      return kBot - static_cast<int>(
          (static_cast<int32_t>(cv - lo) * kH) / (hi - lo));
    };
    // Plot newest at x=127, walking left. Connect consecutive samples.
    // 4 px per sample × 32 samples = 128 px wide. Bigger stride than
    // earlier 2×64 — the contour reads as steps instead of a dense
    // zigzag, and trig ticks are clearly spaced.
    int prev_x = -1, prev_y = -1;
    const int x_step = 4;
    for (int n = 0; n < scope_filled_; ++n) {
      const int idx = (scope_head_ - 1 - n + kScopeLen) % kScopeLen;
      const int x   = 127 - n * x_step;
      if (x < 0) break;
      const int y = y_for(scope_cv_[idx]);
      if (prev_x >= 0) oled.Line(x, y, prev_x, prev_y);
      // Larger dot (3×3) since samples are sparser.
      oled.FillRect(x - 1, y - 1, 3, 3, true);
      if (scope_trig_[idx]) {
        // Wider tick mark to match the new sample spacing.
        oled.FillRect(x - 1, kTickY,     3, 1, true);
        oled.FillRect(x - 2, kTickY + 1, 5, 1, true);
      }
      prev_x = x; prev_y = y;
    }
    // While the rolling buffer is still filling, the contour only
    // reaches partway across — bridge the empty left span with a dotted
    // mid-height guide so the axis labels stay connected to the data
    // instead of floating over blank space.
    if (scope_filled_ < kScopeLen) {
      const int left_x = 127 - (scope_filled_ - 1) * x_step;
      const int mid_y  = (kTop + kBot) / 2;
      for (int x = 0; x < left_x; x += 3) oled.Px(x, mid_y, true);
    }
    // Newest-sample marker on the right rail.
    oled.Line(127, kTop, 127, kBot);
    // Min/max labels on the left margin.
    char nmin[8], nmax[8];
    DacToNoteName(lo, nmin, sizeof(nmin));
    DacToNoteName(hi, nmax, sizeof(nmax));
    oled.FillRect(0, kTop, static_cast<int>(std::strlen(nmax)) * 6, 8, false);
    oled.Text(0, kTop, nmax);
    oled.FillRect(0, kBot - 8, static_cast<int>(std::strlen(nmin)) * 6, 8, false);
    oled.Text(0, kBot - 8, nmin);
  }

  // ---- Layout 3: card — dense "now-playing" summary ----
  // Large note name, BPM, scale + section, direction, step rate, step
  // counter, trig length. The reading screen — nothing animates per step
  // except the playhead bar at the bottom.
  void DrawCard(seq::FakeOled& oled) const {
    constexpr int kBigY = 14;
    char now_note[8];
    DacToNoteName(g_disp_dac.load(), now_note, sizeof(now_note));
    // Big note name at 2x with tight proportional spacing.
    DrawTightText(oled, 4, kBigY, now_note, /*scale=*/2);
    // Right column: BPM big-ish.
    {
      char bpm_buf[12];
      std::snprintf(bpm_buf, sizeof(bpm_buf), "%d",
                    g_bpm_item ? g_bpm_item->value() : 120);
      const int bw = static_cast<int>(std::strlen(bpm_buf)) * 6;
      oled.Text(127 - bw, kBigY,     bpm_buf);
      oled.Text(127 - 18, kBigY + 8, "BPM");
    }
    // Middle: scale section + name.
    const char* scale = (g_scale_idx >= 0 && g_scale_idx < seq::kNumScales)
                        ? seq::kScales[g_scale_idx].name : "";
    const char* sect_name = (g_scale_idx >= 0)
                            ? seq::ScaleSectionForIndex(g_scale_idx) : "";
    char scale_line[32];
    std::snprintf(scale_line, sizeof(scale_line), "%-7s %s", sect_name, scale);
    oled.Text(0, 36, scale_line);
    // Bottom row: step rate label + step counter + direction icon.
    const int steps = g_steps_item ? g_steps_item->value() : 16;
    const int step  = g_disp_step.load();
    char foot[24];
    const char* rate = (g_step_rate_item) ?
        kStepRateNames[g_step_rate_item->selected_index()] : "x1";
    std::snprintf(foot, sizeof(foot), "%-3s  %02d/%02d", rate, step + 1, steps);
    oled.Text(0, 46, foot);
    // Step progress bar bottom.
    const int bar_w = (steps > 0)
        ? (128 * (step + 1)) / steps : 0;
    oled.Rect(0, 60, 128, 4);
    oled.FillRect(0, 60, bar_w, 4, true);
  }

  // ---- Layout 4: overview — zoomed-out step strip ----
  // 16 step cells, each shows CV height (vertical bar) + trig marker.
  // No playhead clutter — just the pattern shape. Current step gets a
  // small caret above it.
  void DrawOverview(seq::FakeOled& oled) const {
    const int  steps = g_steps_item ? g_steps_item->value() : 16;
    const int  step  = g_disp_step.load();
    if (steps <= 0) return;
    constexpr int kTop  = 14;
    // kBot/kTrigY pulled up so the trig row sits in a clear band with a
    // 2 px gap above (the CV bars) and below (the pitch-range label) —
    // the label used to butt straight against the trig markers.
    constexpr int kBot  = 48;
    constexpr int kTrigY = 51;
    constexpr int kH    = kBot - kTop;
    // Find pitch range.
    uint16_t lo = 4095, hi = 0;
    for (int i = 0; i < steps; ++i) {
      if (g_disp_cv[i] < lo) lo = g_disp_cv[i];
      if (g_disp_cv[i] > hi) hi = g_disp_cv[i];
    }
    if (hi <= lo) hi = lo + 1;
    const int cell_w = 128 / steps;
    for (int i = 0; i < steps; ++i) {
      const int x = i * cell_w;
      const int h = static_cast<int>(
          (static_cast<int32_t>(g_disp_cv[i] - lo) * kH) / (hi - lo));
      // Bar from bottom up to height h.
      const int by = kBot - h;
      const bool is_cur = (i == step);
      if (is_cur) {
        oled.FillRect(x, by, cell_w - 1, h + 1, true);
      } else {
        oled.Rect(x, by, cell_w - 1, h + 1);
      }
      // Trig: filled square below if on, hollow if off.
      const int tx = x + (cell_w - 3) / 2;
      if (g_disp_trig_grid[i]) {
        oled.FillRect(tx, kTrigY, 3, 3, true);
      } else {
        oled.Px(tx + 1, kTrigY + 1, true);
      }
      // Caret above the current step.
      if (is_cur) {
        const int cx = x + (cell_w - 1) / 2;
        oled.Px(cx,     kTop - 2, true);
        oled.Px(cx - 1, kTop - 1, true);
        oled.Px(cx,     kTop - 1, true);
        oled.Px(cx + 1, kTop - 1, true);
      }
    }
    // Pitch range labels — pre-v0.15.4 these sat at the right margin
    // (x = 128 - text_w) and clobbered the rightmost step bar (cells
    // fill x=0..127). Tuck them at the very bottom of the screen
    // instead, below the trig row, where there's a clear horizontal
    // band y=56..63.
    char nmin[8], nmax[8];
    DacToNoteName(lo, nmin, sizeof(nmin));
    DacToNoteName(hi, nmax, sizeof(nmax));
    char rng[24];
    std::snprintf(rng, sizeof(rng), "%s..%s", nmin, nmax);
    oled.Text(0, 56, rng);
  }

  // ---- Layout 5: ring — Euclidean necklace ----
  // Steps placed evenly around a circle (step 0 at the top, going
  // clockwise). Triggered steps are filled dots joined into a polygon;
  // untriggered steps are single pixels. The current step gets a square
  // halo that orbits the ring. With Euclidean mode on this draws the
  // classic Toussaint necklace; it works for any trigger pattern.
  void DrawRing(seq::FakeOled& oled) const {
    const int steps = g_steps_item ? g_steps_item->value() : 16;
    const int step  = g_disp_step.load();
    if (steps <= 0) return;
    constexpr int cx = 64, cy = 37, R = 23;

    int px[seq::kMaxSteps], py[seq::kMaxSteps];
    for (int i = 0; i < steps; ++i) {
      const float a = -1.5707963f + (6.2831853f * i) / steps;  // 0 at top
      px[i] = cx + static_cast<int>(R * std::cos(a) + 0.5f);
      py[i] = cy + static_cast<int>(R * std::sin(a) + 0.5f);
    }

    // Polygon — connect consecutive triggered steps (wrapping).
    int first = -1, prev = -1;
    for (int i = 0; i < steps; ++i) {
      if (!g_disp_trig_grid[i]) continue;
      if (prev >= 0) oled.Line(px[prev], py[prev], px[i], py[i]);
      if (first < 0) first = i;
      prev = i;
    }
    if (first >= 0 && prev != first) {
      oled.Line(px[prev], py[prev], px[first], py[first]);
    }

    // Step markers + orbiting playhead halo.
    for (int i = 0; i < steps; ++i) {
      if (g_disp_trig_grid[i]) oled.FillRect(px[i] - 1, py[i] - 1, 3, 3, true);
      else                     oled.Px(px[i], py[i], true);
      if (i == step) oled.Rect(px[i] - 3, py[i] - 3, 7, 7);
    }

    // Centre — pulse count over step count, on a cleared patch so the
    // polygon lines don't muddy it.
    int k = 0;
    for (int i = 0; i < steps; ++i) if (g_disp_trig_grid[i]) ++k;
    char c[8];
    std::snprintf(c, sizeof(c), "%d/%d", k, steps);
    const int w = static_cast<int>(std::strlen(c)) * 6;
    oled.FillRect(cx - w / 2 - 1, cy - 4, w + 2, 9, false);
    oled.Text(cx - w / 2, cy - 3, c);
  }

  // ---- Armed overlay — "waiting for clock" hint after play ----
  // Shown once the transport is armed (play pressed) until the first
  // clock edge advances a step. Without it a slow clock — or no clock
  // at all — gives no feedback that play even registered.
  void DrawIdleOverlay(seq::FakeOled& oled) const {
    if (!g_armed.load()) return;
    constexpr int bx = 14, by = 18, bw = 100, bh = 28;
    oled.FillRect(bx, by, bw, bh, true);               // white slab
    oled.Rect(bx + 1, by + 1, bw - 2, bh - 2, false);  // black inset border

    const char* l1 = "WAITING FOR";
    const int   w1 = static_cast<int>(std::strlen(l1)) * 6;
    oled.Text(bx + (bw - w1) / 2, by + 4, l1, false);

    // "CLOCK" plus 0..3 animated dots so the prompt reads as live.
    const int dots = (NowMs() / 350) % 4;
    char l2[12];
    std::snprintf(l2, sizeof(l2), "CLOCK%.*s", dots, "...");
    const int slab = (5 + 3) * 6;   // width reserved for "CLOCK" + 3 dots
    oled.Text(bx + (bw - slab) / 2, by + 15, l2, false);
  }

  // ---- "VOICE n" flash — shown briefly after the voice is cycled ----
  void DrawVoiceFlash(seq::FakeOled& oled) const {
    if (NowMs() >= g_voice_flash_until_ms.load()) return;
    constexpr int bx = 30, by = 22, bw = 68, bh = 20;
    oled.FillRect(bx, by, bw, bh, true);
    oled.Rect(bx + 1, by + 1, bw - 2, bh - 2, false);
    char l[12];
    std::snprintf(l, sizeof(l), "VOICE %d", g_active_voice.load() + 1);
    const int w = static_cast<int>(std::strlen(l)) * 6;
    oled.Text(bx + (bw - w) / 2, by + (bh - 8) / 2, l, false);
  }

  // ---- Layout 6: all voices — 4 stacked step lanes ----
  // Each lane is one voice's trigger pattern as a row of cells; the
  // active voice's label is an inverted chip; the current step inverts
  // its cell so the playhead reads on every lane at once.
  void DrawAllVoices(seq::FakeOled& oled) const {
    const int active = g_active_voice.load();
    constexpr int kLaneTop = 14, kLaneH = 12, kStripX = 16;
    for (int v = 0; v < seq::Sequencer::kVoiceCount; ++v) {
      const int  ly        = kLaneTop + v * kLaneH;
      const bool is_active = (v == active);

      char vl[4];
      std::snprintf(vl, sizeof(vl), "V%d", v + 1);
      if (is_active) oled.FillRect(0, ly, 13, 9, true);
      oled.Text(1, ly + 1, vl, !is_active);

      int n = g_vparams[v].number_of_steps;
      if (n < 1) n = 1;
      if (n > seq::kMaxSteps) n = seq::kMaxSteps;
      const int sw  = (128 - kStripX) / n;
      const int cur = g_disp_step_all[v];
      for (int s = 0; s < n; ++s) {
        const int  x    = kStripX + s * sw;
        const bool trig = g_disp_trig_grid_all[v][s] != 0;
        // Current step inverts the cell fill so the playhead reads.
        const bool fill = trig ^ (s == cur);
        if (fill) oled.FillRect(x, ly, sw - 1, 9, true);
        else      oled.Rect(x, ly, sw - 1, 9);
      }
    }
  }
};

PlaybackView g_playback_view;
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

static void SaveStateLocked() {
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
               static_cast<int>(g_playback_view.layout()));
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

static void LoadStateLocked() {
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
           static_cast<int>(g_playback_view.layout()) != target; ++n) {
        g_playback_view.CycleLayout();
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
class MainMenuView : public seq::View {
 public:
  void Draw(seq::FakeOled& oled) const override {
    oled.Clear();

    const bool playing = g_run_item ? g_run_item->value() : false;
    DrawBanner(oled, playing, highlighted_ == 0);
    DrawTiles (oled);
    DrawSettingsTile(oled);
  }

  void OnRotate(int delta) override {
    highlighted_ += delta;
    if (highlighted_ < 0) highlighted_ = 0;
    if (highlighted_ > 5) highlighted_ = 5;
  }

  void OnPress() override {
    // NOTE: OnPress runs *under* g_mutex (acquired by DoEncoderPress).
    // We must not call DoTogglePlay() or DoOpenSubmenu() here — they
    // try to re-lock the same non-recursive mutex on the same thread,
    // which is UB on std::mutex and locks up the app on macOS.
    if (highlighted_ == 0) {
      if (g_run_item) {
        g_run_item->set_value(!g_run_item->value());
        OnMenuCommit(nullptr);
      }
      return;
    }
    seq::MenuListView* targets[5] = {
      &g_clock_menu, &g_pitch_menu, &g_rhythm_menu, &g_actions_menu,
      &g_settings_menu
    };
    if (stack()) stack()->Push(targets[highlighted_ - 1]);
  }

  // Number-key jump: 1=play banner, 2-5 = category tiles, 6 = settings.
  void JumpTo(int idx) {
    if (idx < 0 || idx > 5) return;
    highlighted_ = idx;
  }

 private:
  static constexpr int kBannerH      = 18;
  static constexpr int kTileTop      = 20;
  static constexpr int kTileH        = 13;
  static constexpr int kTileW        = 64;
  static constexpr int kSettingsTop  = 47;
  static constexpr int kSettingsH    = 14;

  static void DrawBanner(seq::FakeOled& oled, bool playing, bool highlighted) {
    if (highlighted) {
      oled.FillRect(0, 0, 128, kBannerH, true);
    } else {
      oled.Rect(0, 0, 128, kBannerH);
    }
    const bool ink_on = !highlighted;
    const int  cy = (kBannerH - 8) / 2;
    icons::Draw(oled, playing ? icons::kStop : icons::kPlay, 8, cy, ink_on);
    const char* label = playing ? "STOP" : "PLAY";
    const int label_w = static_cast<int>(std::strlen(label)) * 6;
    oled.Text((128 - label_w) / 2, cy, label, ink_on);
  }

  // Full-width SETTINGS tile below the 2x2 category grid.
  void DrawSettingsTile(seq::FakeOled& oled) const {
    const bool sel = (highlighted_ == 5);
    if (sel) {
      oled.FillRect(0, kSettingsTop, 128, kSettingsH, true);
      const uint32_t phase = NowMs() % 1500;
      const int halo = (phase < 200) ? 1 : (phase < 400) ? 2 : 0;
      if (halo > 0) {
        oled.Rect(-halo, kSettingsTop - halo,
                  128 + halo * 2, kSettingsH + halo * 2);
      }
    } else {
      oled.Rect(0, kSettingsTop, 128, kSettingsH);
    }
    const bool ink_on = !sel;
    const int  cy = kSettingsTop + (kSettingsH - 8) / 2;
    icons::Draw(oled, icons::kReset, 8, cy, ink_on);
    const char* label = "SETTINGS";
    const int label_w = static_cast<int>(std::strlen(label)) * 6;
    oled.Text((128 - label_w) / 2, cy, label, ink_on);
  }

  void DrawTiles(seq::FakeOled& oled) const {
    static const char* kNames[4] = { "CLOCK", "PITCH", "RHYTHM", "ACTIONS" };
    const icons::Icon6x8* tile_icons[4] = {
      &icons::kReset,   // Clock — circle (closest to clock face)
      &icons::kNote,    // Pitch — music note
      &icons::kTrig,    // Rhythm — pulse / trigger shape
      &icons::kDice,    // Actions — leftover; clears are one-shot
    };
    // Breathing halo phase (single shared phase so all selected tiles
    // pulse in unison — looks more intentional than per-tile timing).
    const uint32_t phase     = NowMs() % 1500;
    const int      halo_out  = (phase < 200) ? 1 : (phase < 400) ? 2 : 0;
    for (int i = 0; i < 4; ++i) {
      const int col = i % 2;
      const int row = i / 2;
      const int x   = col * kTileW;
      const int y   = kTileTop + row * kTileH;
      const bool sel = (highlighted_ == i + 1);
      if (sel) {
        oled.FillRect(x, y, kTileW, kTileH, true);
        // Outer breathing halo — pulses every 1.5 s.
        if (halo_out > 0) {
          oled.Rect(x - halo_out, y - halo_out,
                    kTileW + halo_out * 2, kTileH + halo_out * 2);
        }
      } else {
        oled.Rect(x, y, kTileW, kTileH);
      }
      const bool ink_on = !sel;
      // Icon on the left side of the tile, text to its right.
      const int icon_x = x + 6;
      const int icon_y = y + (kTileH - 8) / 2;
      icons::Draw(oled, *tile_icons[i], icon_x, icon_y, ink_on);
      const char* name = kNames[i];
      const int name_w = static_cast<int>(std::strlen(name)) * 6;
      // Right of the icon, then visually centred in the remaining space.
      const int region_start = icon_x + 8;
      const int region_w     = (x + kTileW) - region_start;
      const int tx = region_start + (region_w - name_w) / 2;
      const int ty = y + (kTileH - 8) / 2;
      oled.Text(tx, ty, name, ink_on);
    }
  }

  int highlighted_ = 0;
};

MainMenuView g_main_view;
static seq::View* MainView() { return &g_main_view; }

// ============================================================
//  Active-voice menu helpers (#45 polyphony)
// ============================================================
// Repopulate every per-voice menu item from the active voice's stored
// params. Called after the active-voice selector changes so the menu
// reflects the voice just switched to. Item setters don't fire the
// commit callback, so this doesn't recurse into OnMenuCommit.
// Rebuild the category-menu header strings so each shows the active
// voice, e.g. "Main > Clock      V2".
static void UpdateMenuTitles() {
  static const char* kBase[5] = {
    "Main > Clock", "Main > Pitch", "Main > Rhythm",
    "Main > Actions", "Main > Settings",
  };
  const int v = g_active_voice.load() + 1;
  for (int m = 0; m < 5; ++m)
    std::snprintf(g_menu_title[m], sizeof(g_menu_title[m]),
                  "%-17s V%d", kBase[m], v);
}

static void LoadMenuItemsFromActiveVoice() {
  UpdateMenuTitles();
  const seq::VoiceParams& vp = g_vparams[g_active_voice.load()];
  g_cv_prob_item    ->set_value(vp.cv_change_pct);
  g_trig_prob_item  ->set_value(vp.trig_change_pct);
  g_trig_length_item->set_value(vp.trig_length_pct);
  g_steps_item      ->set_value(vp.number_of_steps);
  g_glide_item      ->set_value(vp.glide_pct);
  g_euclid_item     ->set_value(vp.euclid_pulses);
  g_euclid_rot_item ->set_value(vp.euclid_rotate);
  g_cv_reach_item   ->set_value(vp.cv_reach);
  g_cv_source_item  ->set_selected_index(static_cast<int>(vp.cv_source));
  g_step_dir_item   ->set_selected_index(static_cast<int>(vp.step_direction));
  g_cv_lock_item    ->set_mask(vp.cv_lock_mask);
  g_trig_lock_item  ->set_mask(vp.trig_lock_mask);
  // Step rate is stored as (divider, multiplier) — reverse-map to the
  // grid index. Falls back to x1 if no exact pair matches.
  int rate_idx = kStepRateDefault;
  for (int i = 0; i < kStepRateCount; ++i) {
    if (kStepRateMap[i].div  == vp.clock_divider &&
        kStepRateMap[i].mult == vp.clock_multiplier) { rate_idx = i; break; }
  }
  g_step_rate_item->set_selected_index(rate_idx);
}

// ============================================================
//  Menu commit callback — sync menu items into engine params
// ============================================================
static void OnMenuCommit(void* /*user*/) {
  // Voice-switch detection: when the active-voice selector changes the
  // per-voice items still hold the *old* voice's values — so don't
  // write them anywhere; switch and reload the items from the newly
  // selected voice's stored params instead.
  const int sel_voice = g_voice_item ? g_voice_item->selected_index() : 0;
  if (sel_voice != g_active_voice.load()) {
    g_active_voice.store(sel_voice);
    LoadMenuItemsFromActiveVoice();
  } else {
    // Normal commit — write the per-voice items into the active voice.
    const int av = g_active_voice.load();
    g_vparams[av].cv_change_pct      = g_cv_prob_item->value();
    g_vparams[av].trig_change_pct    = g_trig_prob_item->value();
    g_vparams[av].trig_length_pct    = g_trig_length_item->value();
    g_vparams[av].number_of_steps    = g_steps_item->value();
    {
      const int rate_idx = g_step_rate_item->selected_index();
      const auto& m = kStepRateMap[
          (rate_idx >= 0 && rate_idx < kStepRateCount) ? rate_idx : kStepRateDefault];
      g_vparams[av].clock_divider    = m.div;
      g_vparams[av].clock_multiplier = m.mult;
    }
    g_vparams[av].cv_source          = static_cast<seq::CvSource>(
        g_cv_source_item->selected_index());
    g_vparams[av].step_direction     = static_cast<seq::StepDirection>(
        g_step_dir_item->selected_index());
    g_vparams[av].glide_pct          = g_glide_item->value();
    g_vparams[av].euclid_pulses      = g_euclid_item->value();
    g_vparams[av].euclid_rotate      = g_euclid_rot_item->value();
    g_vparams[av].cv_reach           = g_cv_reach_item->value();
    g_vparams[av].cv_lock_mask       = g_cv_lock_item->mask();
    g_vparams[av].trig_lock_mask     = g_trig_lock_item->mask();
    g_sequencer.voice(av).SetParams(g_vparams[av]);
  }

  // Shared params — applied on every commit, voice switch or not.
  g_scale_idx                  = g_scale_item->selected_index();
  g_octaves                    = g_octaves_item->value();
  g_starting_note              = g_start_note_item->value();
  g_sparams.enabled            = g_run_item->value();
  g_sparams.digital_in_mode    = static_cast<seq::DigitalInMode>(
      g_dig_in_item->selected_index());
  g_sparams.swing_pct          = g_swing_item->value();
  g_sparams.clock_internal     = (g_clock_src_item->selected_index() == 1);
  g_sparams.bpm                = g_bpm_item->value();

  // Settings: apply the chosen OLED font globally.
  if (g_font_item) {
    const int fi = g_font_item->selected_index();
    if (fi >= 0 && fi < static_cast<int>(seq::FontId::Count)) {
      seq::FakeOled::SetFont(static_cast<seq::FontId>(fi));
    }
  }
  RebuildScale_locked();   // also re-applies g_sparams via Sequencer::SetParams
  SaveStateLocked();        // persist after every menu commit
}

// ============================================================
//  Menu setup
// ============================================================
static void BuildMenu() {
  g_scale_idx = seq::FindScaleIndex("major");
  if (g_scale_idx < 0) g_scale_idx = 0;

  g_scale_names.reserve(seq::kNumScales);
  for (int i = 0; i < seq::kNumScales; ++i)
    g_scale_names.push_back(seq::kScales[i].name);

  g_run_item          = new seq::ToggleItem("Play", true);
  g_scale_item        = new seq::SingleSelectItem(
      "Scale", g_scale_names.data(), seq::kNumScales, g_scale_idx);
  // Wire the scale section info — Scales.h provides ScaleSectionForIndex.
  g_scale_item->SetSectionForIndex(&seq::ScaleSectionForIndex);
  // Wire a per-scale preview that paints the 12 semitones of the scale
  // as a tiny piano-roll bar — lit cell means "the scale contains this
  // semitone." Helps the user "see" the scale's shape while browsing.
  g_scale_item->SetPreviewFn([](int idx, seq::FakeOled& oled,
                                int x, int y, int w, int h) {
    if (idx < 0 || idx >= seq::kNumScales) return;
    const seq::ScaleInterval& s = seq::kScales[idx];
    bool in_scale[12] = {true};   // root is always present
    int note = 0;
    for (int i = 0; i < s.step_count; ++i) {
      note = (note + s.steps[i]) % 12;
      if (note >= 0 && note < 12) in_scale[note] = true;
    }
    // 12 columns spread evenly across the rect.
    const int cell_w = w / 12;
    for (int i = 0; i < 12; ++i) {
      const int cx = x + i * cell_w;
      if (in_scale[i]) {
        oled.FillRect(cx + 1, y + 1, cell_w - 2, h - 2);
      } else {
        // single dim dot — slot exists but is not in scale
        oled.Px(cx + cell_w / 2, y + h / 2, true);
      }
    }
  });
  g_cv_prob_item      = new seq::NumericalItem("CVProb",    0,  0, 100, 5);
  g_trig_prob_item    = new seq::NumericalItem("TrigProb",  0,  0, 100, 5);
  g_trig_length_item  = new seq::NumericalItem("TrgLngth%",50,  0, 100, 10);
  g_steps_item        = new seq::NumericalItem("Steps",    16,
                                               seq::kMinSteps,
                                               seq::kMaxSteps, 1);
  g_octaves_item      = new seq::NumericalItem("Octaves",   1,
                                               seq::kMinOctaves,
                                               seq::kMaxOctaves, 1);
  g_start_note_item   = new seq::NumericalItem("Start note",0,  0, 36, 1);
  g_glide_item        = new seq::NumericalItem("Glide%",    0,  0, 100, 5);
  g_cv_reach_item     = new seq::NumericalItem("CV Reach",  4,  1,  24, 1);
  g_step_rate_item    = new seq::GridSelectItem(
      "Step rate", kStepRateNames, kStepRateCount, kStepRateDefault,
      /*cols=*/3);
  g_clear_cv_item     = new seq::ActionItem(
      "Clear CV",   &ActionClearCv,       nullptr,
      /*confirm=*/true, "Clear all CVs?");
  g_clear_trig_item   = new seq::ActionItem(
      "Clear Trig", &ActionClearTriggers, nullptr,
      /*confirm=*/true, "Clear all trigs?");
  // Rotate is trivially reversible (rotate back) — no confirm needed.
  g_rotate_fwd_item   = new seq::ActionItem(
      "Rotate Fwd",  &ActionRotateFwd,  nullptr);
  g_rotate_back_item  = new seq::ActionItem(
      "Rotate Back", &ActionRotateBack, nullptr);
  g_cv_source_item    = new seq::GridSelectItem(
      "CV Source", kCvSourceNames, kCvSourceCount, 0,
      /*cols=*/3);
  g_dig_in_item       = new seq::GridSelectItem(
      "DigIn", kDigInModeNames, kDigInModeCount,
      static_cast<int>(seq::DigitalInMode::Reset),
      /*cols=*/2);
  g_step_dir_item     = new seq::GridSelectItem(
      "StepDir", kStepDirNames, kStepDirCount,
      static_cast<int>(seq::StepDirection::Forward),
      /*cols=*/2);
  g_clock_src_item    = new seq::GridSelectItem(
      "Clock Src", kClockSrcNames, kClockSrcCount, 0, /*cols=*/2);
  g_bpm_item          = new seq::NumericalItem("BPM", 120, 20, 300, 1);
  g_euclid_item       = new seq::NumericalItem("Euclid",  0, 0,
                                               seq::kMaxSteps, 1);
  g_euclid_rot_item   = new seq::NumericalItem("EuclRot", 0, 0,
                                               seq::kMaxSteps - 1, 1);
  g_swing_item        = new seq::NumericalItem("Swing%", 50, 0, 100, 1);
  g_cv_lock_item      = new seq::StepLockItem("CV Lock");
  g_trig_lock_item    = new seq::StepLockItem("Trig Lock");
  g_font_item         = new seq::GridSelectItem(
      "OLED Font", kFontNames, kFontCount,
      static_cast<int>(seq::FakeOled::Font()),
      /*cols=*/1);
  // Active-voice selector — the per-voice menu items all edit whichever
  // voice this picks. 4 cells in one row.
  g_voice_item        = new seq::GridSelectItem(
      "Voice", kVoiceNames, kVoiceCount, 0, /*cols=*/kVoiceCount);

  // ---- Category submenus ----
  // Each submenu opens with a "< Back" row so the navigation is
  // discoverable (long-press still works as the shortcut).
  // Menus grouped by domain: Clock = playhead structure & speed,
  // Pitch = what note plays (incl. its randomization), Rhythm = when /
  // whether / how-long a trigger fires (incl. its randomization).
  // Back + the active-voice selector sit at the top of every category;
  // then a GLOBAL section (module-wide params) and a VOICE section
  // (per-voice params) divided by SectionHeaderItem rows, so it's
  // always clear which params re-target when the voice is switched.
  g_clock_items = {
    &g_back_item, g_voice_item,
    &g_global_header, g_clock_src_item, g_bpm_item, g_dig_in_item,
    &g_voice_header,  g_steps_item, g_step_rate_item, g_step_dir_item,
  };
  g_pitch_items = {
    &g_back_item, g_voice_item,
    &g_global_header, g_scale_item, g_octaves_item, g_start_note_item,
    &g_voice_header,  g_glide_item, g_cv_prob_item, g_cv_reach_item,
    g_cv_lock_item,
  };
  g_rhythm_items = {
    &g_back_item, g_voice_item,
    &g_global_header, g_swing_item,
    &g_voice_header,  g_euclid_item, g_euclid_rot_item,
    g_trig_prob_item, g_trig_length_item, g_trig_lock_item,
  };
  g_actions_items = {
    &g_back_item, g_voice_item,
    &g_voice_header, g_clear_cv_item, g_clear_trig_item,
    g_rotate_fwd_item, g_rotate_back_item,
  };
  g_settings_items = {
    &g_back_item, g_voice_item,
    &g_global_header, g_font_item,
    &g_voice_header,  g_cv_source_item,
  };
  // Breadcrumb titles so the user knows where they are in the hierarchy.
  UpdateMenuTitles();
  g_clock_menu   .SetTitle(g_menu_title[0]);
  g_pitch_menu   .SetTitle(g_menu_title[1]);
  g_rhythm_menu  .SetTitle(g_menu_title[2]);
  g_actions_menu .SetTitle(g_menu_title[3]);
  g_settings_menu.SetTitle(g_menu_title[4]);
  g_clock_menu   .SetItems(g_clock_items.data(),    static_cast<int>(g_clock_items.size()));
  g_pitch_menu   .SetItems(g_pitch_items.data(),    static_cast<int>(g_pitch_items.size()));
  g_rhythm_menu   .SetItems(g_rhythm_items.data(),    static_cast<int>(g_rhythm_items.size()));
  g_actions_menu .SetItems(g_actions_items.data(),  static_cast<int>(g_actions_items.size()));
  g_settings_menu.SetItems(g_settings_items.data(), static_cast<int>(g_settings_items.size()));
  // Same commit callback on every menu — any commit anywhere syncs all
  // params into the engine.
  g_clock_menu   .SetCommitCallback(&OnMenuCommit, nullptr);
  g_pitch_menu   .SetCommitCallback(&OnMenuCommit, nullptr);
  g_rhythm_menu   .SetCommitCallback(&OnMenuCommit, nullptr);
  g_actions_menu .SetCommitCallback(&OnMenuCommit, nullptr);
  g_settings_menu.SetCommitCallback(&OnMenuCommit, nullptr);

  // Main menu doesn't use a MenuListView any more — it's rendered as
  // a graphical MainMenuView (defined below, with a PLAY banner + 2x2
  // category tiles). The MainMenuView pushes the per-category
  // MenuListViews on tile press.

  // PlaybackView is the bottom of the view stack — the OLED "home"
  // screen. User clicks the encoder to push the menu on top of it,
  // long-presses inside the menu to pop back here.
  g_views.Push(&g_playback_view);

  // BuildMenu does a few rounds of sync that we don't want to persist:
  // the first OnMenuCommit runs before engine.Init populates voice
  // sequences, and LoadStateLocked may overwrite values. Suppress
  // SaveStateLocked while this dance happens; turn saves back on at
  // the end so the next user edit / periodic tick captures everything.
  g_state_loading = true;
  OnMenuCommit(nullptr);
  g_sequencer.Init();
  // Restore any persisted state from a previous session.
  LoadStateLocked();
  // Re-commit so the engine sees the loaded menu values.
  OnMenuCommit(nullptr);
  g_state_loading = false;
}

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
  if (g_views.top() == &g_main_view) {
    g_main_view.JumpTo(index);
  }
}
static void DoCyclePlaybackLayout() {
  std::lock_guard<std::mutex> lk(g_mutex);
  g_playback_view.CycleLayout();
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
  while (g_views.can_pop()) g_views.Pop();
  g_views.Push(&g_main_view);
}
static void DoOpenSubmenu(seq::MenuListView* sub) {
  std::lock_guard<std::mutex> lk(g_mutex);
  while (g_views.can_pop()) g_views.Pop();
  g_views.Push(&g_main_view);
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
  BuildMenu();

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
