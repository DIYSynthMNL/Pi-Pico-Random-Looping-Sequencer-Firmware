// App.cpp — see App.h. Owns the engine + shared menu state + display
// snapshots. Host-specific code stays in the host's own .cpp.

#include "App.h"
#include <cstdio>
#include "Scales.h"
#include "FakeOled.h"

AppMutex               g_mutex;
seq::Sequencer         g_sequencer;
seq::VoiceParams       g_vparams[seq::Sequencer::kVoiceCount];
std::atomic<int>       g_active_voice{0};
seq::SequencerParams   g_sparams;

uint16_t               g_scale[seq::kMaxScaleNotes] = {0};
int                    g_scale_count    = 0;
int                    g_scale_idx      = -1;
int                    g_starting_note  = 12;
int                    g_octaves        = 1;

std::atomic<int>       g_disp_step{0};
std::atomic<uint16_t>  g_disp_dac{0};
std::atomic<bool>      g_disp_trig{false};
std::atomic<uint32_t>  g_glide_ms{0};
std::atomic<uint32_t>  g_clock_edge_ms{0};

std::atomic<bool>      g_armed{false};
std::atomic<uint32_t>  g_arm_ms{0};
std::atomic<uint32_t>  g_voice_flash_until_ms{0};

uint16_t               g_disp_cv[seq::kMaxSteps]      = {0};
uint8_t                g_disp_trig_grid[seq::kMaxSteps] = {0};

int      g_disp_step_all[seq::Sequencer::kVoiceCount] = {0};
uint8_t  g_disp_trig_grid_all[seq::Sequencer::kVoiceCount][seq::kMaxSteps] = {{0}};

seq::FakeOled          g_oled;

namespace {
constexpr const char* kNoteNames[12] = {
  "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
};
}  // namespace

void DacToNoteName(uint16_t dac, char* out, int cap) {
  // Matches the audition's pitch model: DAC 0 = MIDI 24 = C1, every
  // 68 DAC units = 1 semitone.
  const int midi   = 24 + static_cast<int>(dac) / 68;
  const int idx    = ((midi % 12) + 12) % 12;
  const int octave = (midi / 12) - 1;   // MIDI 24 = C1
  std::snprintf(out, cap, "%s%d", kNoteNames[idx], octave);
}

void RebuildScale_locked() {
  if (g_scale_idx < 0 || g_scale_idx >= seq::kNumScales) g_scale_idx = 0;
  g_scale_count = seq::BuildScale(seq::kScales[g_scale_idx],
                                  g_starting_note + 12,
                                  g_octaves, g_scale);
  g_sparams.scale        = g_scale;
  g_sparams.scale_length = g_scale_count;
  g_sequencer.SetParams(g_sparams);
}

// ============================================================
//  Menu items + view stack
// ============================================================

std::vector<const char*>     g_scale_names;
seq::ViewStack               g_views;
seq::MenuListView            g_clock_menu;
seq::MenuListView            g_pitch_menu;
seq::MenuListView            g_rhythm_menu;
seq::MenuListView            g_actions_menu;
seq::MenuListView            g_settings_menu;

char g_menu_title[5][24] = {};

seq::SingleSelectItem*       g_scale_item        = nullptr;
seq::NumericalItem*          g_cv_prob_item      = nullptr;
seq::NumericalItem*          g_trig_prob_item    = nullptr;
seq::NumericalItem*          g_trig_length_item  = nullptr;
seq::NumericalItem*          g_steps_item        = nullptr;
seq::NumericalItem*          g_octaves_item      = nullptr;
seq::NumericalItem*          g_start_note_item   = nullptr;
seq::NumericalItem*          g_glide_item        = nullptr;
seq::NumericalItem*          g_cv_reach_item     = nullptr;
seq::NumericalItem*          g_euclid_item       = nullptr;
seq::NumericalItem*          g_euclid_rot_item   = nullptr;
seq::NumericalItem*          g_swing_item        = nullptr;
seq::StepLockItem*           g_cv_lock_item      = nullptr;
seq::StepLockItem*           g_trig_lock_item    = nullptr;
seq::GridSelectItem*         g_step_rate_item    = nullptr;
seq::ActionItem*             g_clear_cv_item     = nullptr;
seq::ActionItem*             g_clear_trig_item   = nullptr;
seq::ActionItem*             g_rotate_fwd_item   = nullptr;
seq::ActionItem*             g_rotate_back_item  = nullptr;
seq::ActionItem*             g_randomize_item    = nullptr;
seq::ToggleItem*             g_run_item          = nullptr;
seq::GridSelectItem*         g_cv_source_item    = nullptr;
seq::GridSelectItem*         g_dig_in_item       = nullptr;
seq::GridSelectItem*         g_step_dir_item     = nullptr;
seq::GridSelectItem*         g_retrig_item       = nullptr;
seq::NumericalItem*          g_fire_item         = nullptr;
seq::NumericalItem*          g_density_item      = nullptr;
seq::GridSelectItem*         g_clock_src_item    = nullptr;
seq::NumericalItem*          g_bpm_item          = nullptr;
seq::GridSelectItem*         g_font_item         = nullptr;

seq::BackItem                g_back_item;
seq::SectionHeaderItem       g_global_header{"GLOBAL"};
seq::SectionHeaderItem       g_voice_header{"VOICE"};

std::vector<seq::MenuItem*>  g_clock_items;
std::vector<seq::MenuItem*>  g_pitch_items;
std::vector<seq::MenuItem*>  g_rhythm_items;
std::vector<seq::MenuItem*>  g_actions_items;
std::vector<seq::MenuItem*>  g_settings_items;

bool g_state_loading = false;

// ============================================================
//  One-shot actions wired to the Clear / Rotate menu items
// ============================================================
void ActionClearCv(void* /*user*/) {
  g_sequencer.voice(g_active_voice.load()).ClearCv(g_scale, g_scale_count);
}
void ActionClearTriggers(void* /*user*/) {
  g_sequencer.voice(g_active_voice.load()).ClearTriggers();
}
void ActionRotateFwd(void* /*user*/) {
  g_sequencer.voice(g_active_voice.load()).RotatePattern(+1);
}
void ActionRotateBack(void* /*user*/) {
  g_sequencer.voice(g_active_voice.load()).RotatePattern(-1);
}
void ActionRandomize(void* /*user*/) {
  g_sequencer.voice(g_active_voice.load()).Randomize(g_scale, g_scale_count);
}

// ============================================================
//  Active-voice menu helpers
// ============================================================
void UpdateMenuTitles() {
  // Voice number lives in the title-bar right label now (via the
  // Menu.h callback); the title text is just the breadcrumb.
  static const char* kBase[5] = {
    "Main > Clock", "Main > Pitch", "Main > Rhythm",
    "Main > Actions", "Main > Settings",
  };
  for (int m = 0; m < 5; ++m)
    std::snprintf(g_menu_title[m], sizeof(g_menu_title[m]),
                  "%s", kBase[m]);
}

void LoadMenuItemsFromActiveVoice() {
  UpdateMenuTitles();
  const seq::VoiceParams& vp = g_vparams[g_active_voice.load()];
  g_cv_prob_item    ->set_value(vp.cv_change_pct);
  g_trig_prob_item  ->set_value(vp.trig_change_pct);
  g_trig_length_item->set_value(vp.trig_length_pct);
  g_steps_item      ->set_value(vp.number_of_steps);
  g_fire_item       ->set_value(vp.fire_pct);
  g_glide_item      ->set_value(vp.glide_pct);
  g_euclid_item     ->set_value(vp.euclid_pulses);
  g_euclid_rot_item ->set_value(vp.euclid_rotate);
  g_cv_reach_item   ->set_value(vp.cv_reach);
  g_cv_source_item  ->set_selected_index(static_cast<int>(vp.cv_source));
  g_step_dir_item   ->set_selected_index(static_cast<int>(vp.step_direction));
  g_retrig_item     ->set_selected_index(static_cast<int>(vp.retrigger_mode));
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
void OnMenuCommit(void* /*user*/) {
  // Write the per-voice menu items into whichever voice is currently
  // active. Voice switching is now handled by DoSetVoice (dedicated
  // Voice button / Tab key), not through the menu — so OnMenuCommit
  // doesn't need to detect a selector change.
  const int av = g_active_voice.load();
  g_vparams[av].cv_change_pct      = g_cv_prob_item->value();
  g_vparams[av].trig_change_pct    = g_trig_prob_item->value();
  g_vparams[av].trig_length_pct    = g_trig_length_item->value();
  g_vparams[av].number_of_steps    = g_steps_item->value();
  g_vparams[av].fire_pct           = g_fire_item->value();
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
  g_vparams[av].retrigger_mode     = static_cast<seq::RetriggerMode>(
      g_retrig_item->selected_index());
  g_vparams[av].glide_pct          = g_glide_item->value();
  g_vparams[av].euclid_pulses      = g_euclid_item->value();
  g_vparams[av].euclid_rotate      = g_euclid_rot_item->value();
  g_vparams[av].cv_reach           = g_cv_reach_item->value();
  g_vparams[av].cv_lock_mask       = g_cv_lock_item->mask();
  g_vparams[av].trig_lock_mask     = g_trig_lock_item->mask();
  g_sequencer.voice(av).SetParams(g_vparams[av]);

  // Shared params — applied on every commit.
  g_scale_idx                  = g_scale_item->selected_index();
  g_octaves                    = g_octaves_item->value();
  g_starting_note              = g_start_note_item->value();
  g_sparams.enabled            = g_run_item->value();
  g_sparams.digital_in_mode    = static_cast<seq::DigitalInMode>(
      g_dig_in_item->selected_index());
  g_sparams.swing_pct          = g_swing_item->value();
  g_sparams.density_pct        = g_density_item->value();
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
  SaveStateLocked();        // host persists after every menu commit
}

// ============================================================
//  Menu setup — called once at host startup
// ============================================================

// ============================================================
//  DrawTightText — proportional bitmap text renderer
// ============================================================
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
//  Header / playback icons
// ============================================================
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
//  MainMenuView — the OLED home menu (PLAY banner + tiles)
// ============================================================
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
//  PlaybackView — the OLED home / engine-in-motion screen
// ============================================================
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
  // Up = next layout, as before Up/Down became view-aware.
  int UpDelta() const override { return +1; }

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

  // ---- Layout 0: step grid. 8x2 with note+trig per cell when steps<=16;
  //               8x4 with just fill/outline+trig icon when steps>16. ----
  void DrawGrid(seq::FakeOled& oled) const {
    const int  step  = g_disp_step.load();
    const int  steps = g_steps_item ? g_steps_item->value() : 16;
    const bool dense = (steps > 16);

    // Pulse-age comes from step_pulse_started_ms_, which is updated by
    // UpdateTrailAndScope() at top of Draw() on every step change.
    const uint32_t pulse_age = NowMs() - step_pulse_started_ms_;

    const int kCellW   = 16;
    const int kCellH   = dense ? 11 : 26;
    const int kGridTop = dense ? 18 : 11;
    const int draw_max = dense ? seq::kMaxSteps : 16;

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
      const int leg = (t == 1) ? (dense ? 2 : 3) : (dense ? 1 : 2);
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

    for (int i = 0; i < draw_max; ++i) {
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
          const int outset = dense
              ? ((pulse_age < 75) ? 1 : 0)
              : ((pulse_age < 50) ? 2 : (pulse_age < 100) ? 1 : 0);
          if (outset > 0) {
            oled.Rect(x - outset, y - outset,
                      kCellW + outset * 2, kCellH + outset * 2);
          }
        }
      } else if (dense) {
        // Sparse grid auto-outlines via the step's empty-cell behaviour
        // (the playhead cell is filled). In the dense layout every active
        // cell needs an explicit outline so the grid reads at all.
        oled.Rect(x, y, kCellW, kCellH);
      }

      if (dense) {
        // No room for the note letter. Trig icon centred vertically.
        const int trig_x = x + (kCellW - 6) / 2;
        const int trig_y = y + (kCellH - 8) / 2;
        if (trig) {
          icons::Draw(oled, icons::kTrig, trig_x, trig_y, !is_cur);
        } else {
          oled.Px(trig_x + 3, trig_y + 4, !is_cur);
        }
        continue;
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
// Title-bar right label callback — returns "Vn" for the active voice.
// Static buffer (single caller, single thread, never freed); the menu
// library only dereferences this between calls.
static const char* TitleRightLabel() {
  static char buf[8];
  std::snprintf(buf, sizeof(buf), "V%d", g_active_voice.load() + 1);
  return buf;
}

void BuildMenu() {
  // Wire the active-voice tag into every menu / edit-view title bar.
  seq::g_title_right_label_fn = &TitleRightLabel;

  g_scale_idx = seq::FindScaleIndex("major");
  if (g_scale_idx < 0) g_scale_idx = 0;

  g_scale_names.reserve(seq::kNumScales);
  for (int i = 0; i < seq::kNumScales; ++i)
    g_scale_names.push_back(seq::kScales[i].name);

  g_run_item          = new seq::ToggleItem("Play", true);
  g_scale_item        = new seq::SingleSelectItem(
      "Scale", g_scale_names.data(), seq::kNumScales, g_scale_idx);
  g_scale_item->SetSectionForIndex(&seq::ScaleSectionForIndex);
  // Per-scale preview that paints the 12 semitones of the scale as a
  // tiny piano-roll bar (lit cell = "scale contains this semitone").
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
    const int cell_w = w / 12;
    for (int i = 0; i < 12; ++i) {
      const int cx = x + i * cell_w;
      if (in_scale[i]) {
        oled.FillRect(cx + 1, y + 1, cell_w - 2, h - 2);
      } else {
        oled.Px(cx + cell_w / 2, y + h / 2, true);
      }
    }
  });
  g_cv_prob_item      = new seq::NumericalItem("CVProb",    0,  0, 100, 5);
  g_trig_prob_item    = new seq::NumericalItem("TrigProb",  0,  0, 100, 5);
  // Internally still % of clock period (0-800 = 0x..8x). Displayed as
  // a fractional multiplier so values above 1.0x read sensibly — 400
  // shows as "4.00x" instead of "400%". Combined with Retrig=Skip
  // (Rhythm menu) and a long-release synth, this is the structural
  // arpeggio->ambient lever.
  g_trig_length_item  = new seq::NumericalItem("Gate",    50,  0, 800, 25);
  g_trig_length_item->set_display(/*divisor=*/100, /*decimals=*/2, "x");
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
      /*cols=*/4);
  g_clear_cv_item     = new seq::ActionItem(
      "Clear CV",   &ActionClearCv,       nullptr,
      /*confirm=*/true, "Clear all CVs?");
  g_clear_trig_item   = new seq::ActionItem(
      "Clear Trig", &ActionClearTriggers, nullptr,
      /*confirm=*/true, "Clear all trigs?");
  g_rotate_fwd_item   = new seq::ActionItem(
      "Rotate Fwd",  &ActionRotateFwd,  nullptr);
  g_rotate_back_item  = new seq::ActionItem(
      "Rotate Back", &ActionRotateBack, nullptr);
  g_randomize_item    = new seq::ActionItem(
      "Randomize",   &ActionRandomize,  nullptr,
      /*confirm=*/true, "Randomize pattern?");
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
  // Pairs with TrgLngth% > 100. Kill = arpeggio-shaped (today's
  // behaviour); Skip = ambient-friendly (long gates absorb new
  // triggers → silence proportional to gate length).
  g_retrig_item       = new seq::GridSelectItem(
      "Retrig", kRetriggerNames, kRetriggerCount,
      static_cast<int>(seq::RetriggerMode::KillRestart),
      /*cols=*/2);
  g_clock_src_item    = new seq::GridSelectItem(
      "Clock Src", kClockSrcNames, kClockSrcCount, 0, /*cols=*/2);
  g_bpm_item          = new seq::NumericalItem("BPM", 120, 20, 300, 1);
  g_euclid_item       = new seq::NumericalItem("Euclid",  0, 0,
                                               seq::kMaxSteps, 1);
  g_euclid_rot_item   = new seq::NumericalItem("EuclRot", 0, 0,
                                               seq::kMaxSteps - 1, 1);
  g_swing_item        = new seq::NumericalItem("Swing%", 50, 0, 100, 1);
  // Per-voice fire-time probability gate. Default 35 = ambient-corner
  // density; users dial up to 100 for arpeggio character. Pairs with
  // the global Density macro below.
  g_fire_item         = new seq::NumericalItem("Fire",   35, 0, 100, 5);
  // Global density macro. 100 = unity (each voice uses its own
  // fire_pct unchanged); 0 = silent. One knob takes the whole patch
  // from sparse to busy.
  g_density_item      = new seq::NumericalItem("Density",100, 0, 100, 5);
  g_cv_lock_item      = new seq::StepLockItem("CV Lock");
  g_trig_lock_item    = new seq::StepLockItem("Trig Lock");
  g_font_item         = new seq::GridSelectItem(
      "OLED Font", kFontNames, kFontCount,
      static_cast<int>(seq::FakeOled::Font()),
      /*cols=*/1);

  // Each category opens with Back, then a GLOBAL section (module-wide
  // params) and a VOICE section (per-voice params) divided by header
  // rows. The active voice itself is shown right-aligned in every
  // title bar (via the Menu.h title-right-label callback) and cycled
  // via the dedicated Voice button — no in-menu voice selector row.
  g_clock_items = {
    &g_back_item,
    &g_global_header, g_clock_src_item, g_bpm_item, g_dig_in_item,
    &g_voice_header,  g_steps_item, g_step_rate_item, g_step_dir_item,
  };
  g_pitch_items = {
    &g_back_item,
    &g_global_header, g_scale_item, g_octaves_item, g_start_note_item,
    &g_voice_header,  g_glide_item, g_cv_prob_item, g_cv_reach_item,
    g_cv_lock_item,
  };
  g_rhythm_items = {
    &g_back_item,
    &g_global_header, g_swing_item, g_density_item,
    &g_voice_header,  g_euclid_item, g_euclid_rot_item,
    g_trig_prob_item, g_fire_item, g_trig_length_item, g_retrig_item,
    g_trig_lock_item,
  };
  g_actions_items = {
    &g_back_item,
    &g_voice_header, g_clear_cv_item, g_clear_trig_item,
    g_rotate_fwd_item, g_rotate_back_item, g_randomize_item,
  };
  g_settings_items = {
    &g_back_item,
    &g_global_header, g_font_item,
    &g_voice_header,  g_cv_source_item,
  };
  UpdateMenuTitles();
  g_clock_menu   .SetTitle(g_menu_title[0]);
  g_pitch_menu   .SetTitle(g_menu_title[1]);
  g_rhythm_menu  .SetTitle(g_menu_title[2]);
  g_actions_menu .SetTitle(g_menu_title[3]);
  g_settings_menu.SetTitle(g_menu_title[4]);
  g_clock_menu   .SetItems(g_clock_items.data(),    static_cast<int>(g_clock_items.size()));
  g_pitch_menu   .SetItems(g_pitch_items.data(),    static_cast<int>(g_pitch_items.size()));
  g_rhythm_menu  .SetItems(g_rhythm_items.data(),   static_cast<int>(g_rhythm_items.size()));
  g_actions_menu .SetItems(g_actions_items.data(),  static_cast<int>(g_actions_items.size()));
  g_settings_menu.SetItems(g_settings_items.data(), static_cast<int>(g_settings_items.size()));
  g_clock_menu   .SetCommitCallback(&OnMenuCommit, nullptr);
  g_pitch_menu   .SetCommitCallback(&OnMenuCommit, nullptr);
  g_rhythm_menu  .SetCommitCallback(&OnMenuCommit, nullptr);
  g_actions_menu .SetCommitCallback(&OnMenuCommit, nullptr);
  g_settings_menu.SetCommitCallback(&OnMenuCommit, nullptr);

  // PlaybackView is the root of the view stack — the OLED "home"
  // screen the user sees with no menu open.
  g_views.Push(&g_playback_view);

  // Suppress persistence while the initial sync + load runs.
  g_state_loading = true;
  OnMenuCommit(nullptr);
  g_sequencer.Init();
  LoadStateLocked();
  OnMenuCommit(nullptr);
  g_state_loading = false;
}

// ============================================================
//  PlaybackView / MainMenuView wrappers
// ============================================================
void CyclePlaybackLayout(bool forward) { g_playback_view.CycleLayout(forward); }
int  PlaybackLayoutIdx()   { return static_cast<int>(g_playback_view.layout()); }
int  PlaybackLayoutCount() { return static_cast<int>(PlaybackView::Layout::Count); }
void SetPlaybackLayout(int target) {
  for (int n = 0; n < 8 && PlaybackLayoutIdx() != target; ++n)
    g_playback_view.CycleLayout();
}

void OpenMainMenu() {
  while (g_views.can_pop()) g_views.Pop();
  g_views.Push(&g_main_view);
}
bool IsMainMenuOnTop()         { return g_views.top() == &g_main_view; }
void MainMenuJumpTo(int idx)   { g_main_view.JumpTo(idx); }

// ============================================================
//  Input action helpers — wrap the mutex + dispatch on encoder
//  events, transport, voice cycle, navigation. Hosts call these
//  from their button / keyboard handlers.
// ============================================================
// ============================================================
//  Input action helpers — shared by keyboard handler and the
//  "Encoder & Inputs" ImGui window's clickable buttons.
// ============================================================
void DoEncoderRotate(int delta) {
  AppLock lk(g_mutex);
  g_views.OnRotate(delta);
}
void DoUpDown(int up) {
  AppLock lk(g_mutex);
  g_views.OnUpDown(up);
}
void DoEncoderPress() {
  AppLock lk(g_mutex);
  g_views.OnPress();
}
void DoEncoderLongPress() {
  AppLock lk(g_mutex);
  g_views.OnLongPress();
}
void DoCyclePlaybackLayout() {
  AppLock lk(g_mutex);
  CyclePlaybackLayout();
}

// Switch the active voice. Re-targets the per-voice menu items and
// flashes a "VOICE n" overlay.
void DoSetVoice(int v) {
  if (v < 0 || v >= seq::Sequencer::kVoiceCount) return;
  AppLock lk(g_mutex);
  if (v == g_active_voice.load()) return;
  g_active_voice.store(v);
  LoadMenuItemsFromActiveVoice();
  g_voice_flash_until_ms.store(NowMs() + 900);
}
// Cycle the active voice V1 -> V2 -> V3 -> V4 -> V1. Bound to the Tab
// key and a Hardware-window button.
void DoCycleVoice() {
  DoSetVoice((g_active_voice.load() + 1) % seq::Sequencer::kVoiceCount);
}

// Transport toggle — flips engine "Play" param via the menu item, which
// also fires OnMenuCommit so the engine and all other surfaces see the
// change. Bound to P key + big PLAY/STOP banner button.
void DoTogglePlay() {
  AppLock lk(g_mutex);
  if (g_run_item) {
    g_run_item->set_value(!g_run_item->value());
    OnMenuCommit(nullptr);
  }
}
// Direct navigation — the sim doesn't have to play the "encoder dance"
// to get into the menu. These helpers manipulate the view stack
// directly so a mouse-driven user can jump anywhere in one click.
void DoGoHome() {
  AppLock lk(g_mutex);
  while (g_views.can_pop()) g_views.Pop();   // pop to PlaybackView (depth 1)
}
void DoOpenMainMenu() {
  AppLock lk(g_mutex);
  OpenMainMenu();
}
void DoOpenSubmenu(seq::MenuListView* sub) {
  AppLock lk(g_mutex);
  OpenMainMenu();
  g_views.Push(sub);
}
void DoBack() {
  // Pop one level. Already what long-press does — wrapper for clarity.
  DoEncoderLongPress();
}
void DoRandomize() {
  AppLock lk(g_mutex);
  ActionRandomize(nullptr);
}
