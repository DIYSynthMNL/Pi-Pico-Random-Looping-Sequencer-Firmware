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
#include <mutex>
#include "Voice.h"
#include "Sequencer.h"
#include "FakeOled.h"
#include "Scales.h"

// ============================================================
//  Shared state — owned by App, referenced from every host
// ============================================================

// Serialises engine + menu-item + scale-buffer mutation. The sim host
// uses it from the clock / UI / audio threads; on single-core firmware
// it just never contends.
extern std::mutex             g_mutex;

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
