// App.cpp — see App.h. Owns the engine + shared menu state + display
// snapshots. Host-specific code stays in the host's own .cpp.

#include "App.h"
#include <cstdio>
#include "Scales.h"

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
