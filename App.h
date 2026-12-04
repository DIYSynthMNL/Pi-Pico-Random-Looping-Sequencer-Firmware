// App.h
// "App" layer — code that's shared between the sim host (playground.cpp)
// and the Pico-SDK firmware host (firmware/main.cpp). Holds the engine
// instance, per-voice menu state mirrors, display snapshots, and the
// helpers that build / drive them. Host-specific code stays in the
// host's own .cpp:
//   sim host       — ImGui windows, GLFW/OpenGL, PortAudio audition,
//                    file-based persistence, keyboard handling.
//   firmware host  — SSD1306 driver, button polling, GPIO triggers,
//                    flash-based persistence.

#pragma once

#include <atomic>
#include <cstdint>
#include <vector>
#include "Voice.h"
#include "Sequencer.h"
#include "FakeOled.h"
#include "Scales.h"
#include "Menu.h"

// ============================================================
//  AppMutex — cross-host mutex
// ============================================================
// std::mutex on the sim (libstdc++), the Pico SDK's mutex_t in firmware
// (newlib on bare-metal RP2350 doesn't provide <mutex>). AppLock is the
// RAII helper used everywhere instead of std::lock_guard.
#if defined(PICO_BUILD)
  #include "pico/mutex.h"
  class AppMutex {
   public:
    AppMutex() { mutex_init(&m_); }
    void lock()   { mutex_enter_blocking(&m_); }
    void unlock() { mutex_exit(&m_); }
   private:
    mutex_t m_;
  };
#else
  #include <mutex>
  class AppMutex {
   public:
    void lock()   { m_.lock(); }
    void unlock() { m_.unlock(); }
   private:
    std::mutex m_;
  };
#endif

class AppLock {
 public:
  explicit AppLock(AppMutex& m) : m_(m) { m_.lock(); }
  ~AppLock() { m_.unlock(); }
  AppLock(const AppLock&)            = delete;
  AppLock& operator=(const AppLock&) = delete;
 private:
  AppMutex& m_;
};

// ============================================================
//  Shared state — owned by App, referenced from every host
// ============================================================

// Serialises engine + menu-item + scale-buffer mutation. The sim host
// uses it from the clock / UI / audio threads; on single-core firmware
// it just never contends.
extern AppMutex               g_mutex;

extern seq::Sequencer         g_sequencer;
// Per-voice mirror of each Voice's params — the menu's working copy,
// one entry per voice. g_active_voice picks which voice the menu items
// edit and the active-voice playback views follow.
extern seq::VoiceParams       g_vparams[seq::Sequencer::kVoiceCount];
extern std::atomic<int>       g_active_voice;
extern seq::SequencerParams   g_sparams;

// Shared quantizer scale buffer (built by RebuildScale_locked).
extern uint16_t               g_scale[seq::kMaxScaleNotes];
extern int                    g_scale_count;
extern int                    g_scale_idx;
extern int                    g_starting_note;
extern int                    g_octaves;

// Display mirrors of the active voice — populated by the host's clock
// loop, read without holding g_mutex by the playback view + UI windows.
extern std::atomic<int>       g_disp_step;
extern std::atomic<uint16_t>  g_disp_dac;
extern std::atomic<bool>      g_disp_trig;
extern std::atomic<uint32_t>  g_glide_ms;
extern std::atomic<uint32_t>  g_clock_edge_ms;

// "Armed" — transport enabled but no step has fired yet. Drives the
// playback view's "WAITING FOR CLOCK" overlay.
extern std::atomic<bool>      g_armed;
extern std::atomic<uint32_t>  g_arm_ms;

// Deadline (host-ms) for the "VOICE n" overlay flash shown right after
// the active voice is cycled.
extern std::atomic<uint32_t>  g_voice_flash_until_ms;

// Active-voice step arrays (CV + trig) — written by the clock loop,
// read by the playback views.
extern uint16_t               g_disp_cv[seq::kMaxSteps];
extern uint8_t                g_disp_trig_grid[seq::kMaxSteps];

// Per-voice display snapshots for the All Voices layout (the scalars
// above mirror only the active voice).
extern int      g_disp_step_all[seq::Sequencer::kVoiceCount];
extern uint8_t  g_disp_trig_grid_all[seq::Sequencer::kVoiceCount][seq::kMaxSteps];

// The OLED framebuffer rendered into by the views — pushed to the
// display by the host (ImGui texture in the sim, SSD1306 in firmware).
extern seq::FakeOled          g_oled;

// ============================================================
//  Shared helpers
// ============================================================

// Host-ms timer. Defined per host because the underlying clock differs
// (std::chrono::steady_clock on the sim, to_ms_since_boot on Pico).
uint32_t NowMs();

// DAC value (12-bit 0..4095) → "C3" / "D#4" etc. into `out`.
void DacToNoteName(uint16_t dac, char* out, int cap);

// Rebuild g_scale from g_scale_idx + g_octaves + g_starting_note,
// then re-apply g_sparams via Sequencer::SetParams. Caller holds
// g_mutex.
void RebuildScale_locked();

// ============================================================
//  Menu labels — shared option tables for GridSelectItem / etc.
// ============================================================

inline constexpr const char*  kCvSourceNames[]   = { "Normal", "Test", "Tuning" };
inline constexpr int          kCvSourceCount     = 3;

inline constexpr const char*  kDigInModeNames[]  = { "None", "Reset", "RunStop", "Freeze" };
inline constexpr int          kDigInModeCount    = 4;

inline constexpr const char*  kStepDirNames[]    = { "Fwd", "Rev", "Pend", "Rand" };
inline constexpr int          kStepDirCount      = 4;

inline constexpr const char*  kRetriggerNames[]  = { "Kill", "Skip" };
inline constexpr int          kRetriggerCount    = 2;

inline constexpr const char*  kClockSrcNames[]   = { "Ext", "Int" };
inline constexpr int          kClockSrcCount     = 2;

inline constexpr const char*  kFontNames[]       = { "Classic", "Spleen", "X11", "ProFont" };
inline constexpr int          kFontCount         = 4;

inline constexpr const char*  kVoiceNames[]      = { "V1", "V2", "V3", "V4" };
inline constexpr int          kVoiceCount        = seq::Sequencer::kVoiceCount;

// Step rate options — each maps to a (divider, multiplier) pair the
// engine reads. Internally / and x express the same period × div / mult
// math; the menu shows the friendlier label.
//
// The prime divisors (/11 /7 /5 /3) are the generative-ambient lever:
// voices on coprime divisions recombine over LCM(d_i) edges — e.g. four
// voices on /3 /5 /7 /11 take LCM = 1155 master edges to realign.
inline constexpr const char*  kStepRateNames[]   = {
  "/11", "/8", "/7", "/5", "/4", "/3", "/2",
  "x1",
  "x2", "x3", "x4", "x6", "x8"
};
inline constexpr int          kStepRateCount     = 13;
inline constexpr int          kStepRateDefault   = 7;   // "x1"
struct StepRateMapping { int div; int mult; };
inline constexpr StepRateMapping kStepRateMap[kStepRateCount] = {
  {11, 1}, {8, 1}, {7, 1}, {5, 1}, {4, 1}, {3, 1}, {2, 1},
  {1, 1},                                  // x1 (default)
  {1, 2}, {1, 3}, {1, 4}, {1, 6}, {1, 8},
};

// ============================================================
//  Menu items + view stack
// ============================================================

extern std::vector<const char*>     g_scale_names;
extern seq::ViewStack               g_views;
extern seq::MenuListView            g_clock_menu;
extern seq::MenuListView            g_pitch_menu;
extern seq::MenuListView            g_rhythm_menu;
extern seq::MenuListView            g_actions_menu;
extern seq::MenuListView            g_settings_menu;

// Category-menu title strings — rebuilt with the active voice so the
// menu header always shows which voice you're editing. SetTitle stores
// the pointer; rewriting the buffer updates the header in place.
extern char g_menu_title[5][24];

extern seq::SingleSelectItem*       g_scale_item;
extern seq::NumericalItem*          g_cv_prob_item;
extern seq::NumericalItem*          g_trig_prob_item;
extern seq::NumericalItem*          g_trig_length_item;
extern seq::NumericalItem*          g_steps_item;
extern seq::NumericalItem*          g_octaves_item;
extern seq::NumericalItem*          g_start_note_item;
extern seq::NumericalItem*          g_glide_item;
extern seq::NumericalItem*          g_cv_reach_item;
extern seq::NumericalItem*          g_euclid_item;
extern seq::NumericalItem*          g_euclid_rot_item;
extern seq::NumericalItem*          g_swing_item;
extern seq::StepLockItem*           g_cv_lock_item;
extern seq::StepLockItem*           g_trig_lock_item;
extern seq::GridSelectItem*         g_step_rate_item;
extern seq::ActionItem*             g_clear_cv_item;
extern seq::ActionItem*             g_clear_trig_item;
extern seq::ActionItem*             g_rotate_fwd_item;
extern seq::ActionItem*             g_rotate_back_item;
extern seq::ActionItem*             g_randomize_item;
extern seq::ToggleItem*             g_run_item;
extern seq::GridSelectItem*         g_cv_source_item;
extern seq::GridSelectItem*         g_dig_in_item;
extern seq::GridSelectItem*         g_step_dir_item;
extern seq::GridSelectItem*         g_retrig_item;
extern seq::NumericalItem*          g_fire_item;
extern seq::NumericalItem*          g_density_item;
extern seq::GridSelectItem*         g_clock_src_item;
extern seq::NumericalItem*          g_bpm_item;
extern seq::GridSelectItem*         g_font_item;

extern seq::BackItem                g_back_item;
extern seq::SectionHeaderItem       g_global_header;
extern seq::SectionHeaderItem       g_voice_header;

extern std::vector<seq::MenuItem*>  g_clock_items;
extern std::vector<seq::MenuItem*>  g_pitch_items;
extern std::vector<seq::MenuItem*>  g_rhythm_items;
extern std::vector<seq::MenuItem*>  g_actions_items;
extern std::vector<seq::MenuItem*>  g_settings_items;

// True while BuildMenu / LoadState are doing their startup dance, so
// hosts can suppress persistence writes during the burst of OnMenuCommit
// calls that fire before the engine is fully initialised.
extern bool g_state_loading;

// ============================================================
//  App helpers
// ============================================================

// Rebuild the category-menu header strings to reflect the active voice
// (e.g. "Main > Clock      V2").
void UpdateMenuTitles();

// Repopulate every per-voice menu item from g_vparams[active], used
// after the active-voice selector changes. Item setters don't fire the
// commit callback, so this won't recurse.
void LoadMenuItemsFromActiveVoice();

// One-shot actions wired to the Clear / Rotate / Randomize menu items.
// Caller holds g_mutex (the menu OnPress path runs under lock).
void ActionClearCv(void* user);
void ActionClearTriggers(void* user);
void ActionRotateFwd(void* user);
void ActionRotateBack(void* user);
void ActionRandomize(void* user);

// The shared menu-commit callback — syncs every menu item into the
// engine, handles the voice-switch case, then asks the host to
// persist. Bound to every category menu's SetCommitCallback.
void OnMenuCommit(void* user);

// Build the menu hierarchy: construct items, populate item arrays,
// SetTitle / SetItems / SetCommitCallback, then push an initial
// OnMenuCommit + LoadStateLocked. Does NOT push any view onto g_views;
// the host pushes its own root playback view after calling this.
void BuildMenu();

// Host-provided persistence. The sim writes a text file; the firmware
// will use the Pico's onboard flash. Both called under g_mutex.
void SaveStateLocked();
void LoadStateLocked();

// ============================================================
//  PlaybackView / MainMenuView wrappers
// ============================================================
// PlaybackView and MainMenuView are defined inside App.cpp — these
// helpers let hosts drive them without taking a header dependency on
// the class internals. Callers hold g_mutex.
void CyclePlaybackLayout(bool forward = true);
int  PlaybackLayoutIdx();
int  PlaybackLayoutCount();
void SetPlaybackLayout(int target_idx);

void OpenMainMenu();          // Pop to PlaybackView, then push main menu.
bool IsMainMenuOnTop();
void MainMenuJumpTo(int idx);

// ============================================================
//  Input action helpers — take g_mutex, dispatch the event
// ============================================================
// Hosts call these from their button / keyboard / ImGui handlers.
void DoEncoderRotate(int delta);
// The Up / Down buttons (+1 / -1): up on the screen in lists, a bigger value in editors.
void DoUpDown(int up);
void DoEncoderPress();
void DoEncoderLongPress();

void DoCyclePlaybackLayout();
void DoSetVoice(int v);
void DoCycleVoice();
void DoTogglePlay();

void DoGoHome();                    // Pop to playback root.
void DoOpenMainMenu();
void DoOpenSubmenu(seq::MenuListView* sub);
void DoBack();                      // Single Pop (= long-press semantic).

// Scramble the active voice's pattern (CV + triggers) in-place.
// Bound to the Randomize button + a sim shortcut.
void DoRandomize();
