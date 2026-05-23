// App.cpp — see App.h. Owns the engine + shared menu state + display
// snapshots. Host-specific code stays in the host's own .cpp.

#include "App.h"
#include <cstdio>
#include "Scales.h"
#include "FakeOled.h"

std::mutex             g_mutex;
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
seq::ToggleItem*             g_run_item          = nullptr;
seq::GridSelectItem*         g_cv_source_item    = nullptr;
seq::GridSelectItem*         g_dig_in_item       = nullptr;
seq::GridSelectItem*         g_step_dir_item     = nullptr;
seq::GridSelectItem*         g_clock_src_item    = nullptr;
seq::NumericalItem*          g_bpm_item          = nullptr;
seq::GridSelectItem*         g_font_item         = nullptr;
seq::GridSelectItem*         g_voice_item        = nullptr;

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

// ============================================================
//  Active-voice menu helpers
// ============================================================
void UpdateMenuTitles() {
  static const char* kBase[5] = {
    "Main > Clock", "Main > Pitch", "Main > Rhythm",
    "Main > Actions", "Main > Settings",
  };
  const int v = g_active_voice.load() + 1;
  for (int m = 0; m < 5; ++m)
    std::snprintf(g_menu_title[m], sizeof(g_menu_title[m]),
                  "%-17s V%d", kBase[m], v);
}

void LoadMenuItemsFromActiveVoice() {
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
void OnMenuCommit(void* /*user*/) {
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
  SaveStateLocked();        // host persists after every menu commit
}

// ============================================================
//  Menu setup — called once at host startup
// ============================================================
void BuildMenu() {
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
  g_voice_item        = new seq::GridSelectItem(
      "Voice", kVoiceNames, kVoiceCount, 0, /*cols=*/kVoiceCount);

  // Back + the active-voice selector sit at the top of every category;
  // then a GLOBAL section and a VOICE section divided by header rows.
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

  // Host pushes the playback view onto g_views after BuildMenu() — App
  // doesn't own that root view (sim vs firmware differ here).

  // Suppress persistence while the initial sync + load runs.
  g_state_loading = true;
  OnMenuCommit(nullptr);
  g_sequencer.Init();
  LoadStateLocked();
  OnMenuCommit(nullptr);
  g_state_loading = false;
}
