// Sequencer.h
// Top-level orchestrator: owns N voices, distributes clock edges to them
// according to each voice's clock divider, and holds the shared transport
// state + quantizer scale.
//
// kVoiceCount is the polyphony. The engine loops over it everywhere, so
// the count is a single constant; the host supplies a per-voice menu
// page and picks which voice the UI currently edits.
//
// Host responsibilities (unchanged from the v0.2 engine API):
//   - measure `now_ms` somehow
//   - call OnClockEdge() on each rising/falling edge of the external clock
//   - call OnDigitalEdge() on each edge of the digital-input jack
//   - call Tick() regularly (~every loop iteration)
//   - own the 12-bit DAC scale buffer
//   - read each voice's DAC value + trigger state, push to hardware

#pragma once
#include <cstdint>
#include "Voice.h"

namespace seq {

enum class DigitalInMode : uint8_t {
  None    = 0,
  Reset   = 1,   // rising edge → all voices Reset()
  RunStop = 2,   // rising edge → toggle transport enabled
  Freeze  = 3,   // while high → ignore clock edges (transient stop)
};

struct SequencerParams {
  bool          enabled         = true;
  DigitalInMode digital_in_mode = DigitalInMode::Reset;

  // Swing / shuffle, 0..100, 50 = straight. >50 delays the off-beats
  // (laid-back shuffle); <50 delays the on-beats instead so the
  // off-beats land relatively early (rushed feel — a step can't be
  // fired before its clock edge, so the other half is delayed). Delay
  // magnitude = |swing-50|% of the step period; ±50 → half a step.
  int           swing_pct       = 50;

  // Global density macro, 0..100. Multiplied with each voice's
  // fire_pct at fire time → effective fire probability. Lets one knob
  // take the whole patch from sparse to busy. 100 = unity (voices use
  // their own fire_pct unchanged); 0 = silent.
  int           density_pct     = 100;

  // Clock source. false = external — the Sequencer only advances on
  // OnClockEdge() calls from the clock jack. true = internal — the
  // Sequencer self-clocks at `bpm` (free-running: edges keep ticking
  // even while transport is stopped, so the tempo stays in phase).
  bool          clock_internal  = false;
  int           bpm             = 120;   // internal-clock tempo, 20..300

  // Shared quantizer scale (host owns the buffer).
  const uint16_t* scale         = nullptr;
  int             scale_length  = 0;
};

class Sequencer {
 public:
  static constexpr int kVoiceCount = 4;

  void Init();
  void Reset();        // resets all voices to step 0
  void Tick(uint32_t now_ms);   // forwards to each voice's trigger-off timer

  void SetParams(const SequencerParams& p) { params_ = p; }

  void OnClockEdge(bool rising, uint32_t now_ms);
  void OnDigitalEdge(bool rising, uint32_t now_ms);

  // Tap tempo — call on each tap of a tap button. The second and later
  // taps set the internal `bpm` from the inter-tap interval (clamped to
  // the 20..300 musical range). Returns the resulting bpm.
  int  Tap(uint32_t now_ms);
  int  bpm() const { return params_.bpm; }

  // Voice access — host sets per-voice params and reads per-voice state.
  Voice& voice(int i) { return voices_[i]; }
  const Voice& voice(int i) const { return voices_[i]; }
  static constexpr int voice_count() { return kVoiceCount; }

  // Measured clock period (rising-to-rising). Used for both trigger-
  // length calculation and clock-multiplier sub-edge spacing. Floored
  // to kMinClockMsForTrig at use-time in Voice::Advance.
  uint32_t clock_period_ms() const { return clock_period_ms_; }

  // Timestamp of the most recent clock edge (rising OR falling, internal
  // or external) — updated even while transport is disabled so the host
  // can blink a clock indicator whenever the clock is ticking.
  uint32_t last_clock_edge_ms() const { return last_clock_edge_ms_; }

 private:
  Voice           voices_[kVoiceCount];
  SequencerParams params_{};

  // Clock edge debounce + period measurement (rising-to-rising).
  // Note: in v0.5.1 this field measured *gate width* (rising-to-falling),
  // which caused the multiplier to cluster sub-edges in the high half of
  // a 50%-duty square clock instead of spacing them across the period.
  bool      step_changed_on_clock_pulse_ = false;
  bool      have_clock_period_           = false;
  // True after the *second* rising edge — i.e. we've actually measured
  // a real period between two consecutive edges. Multiplier sub-edges
  // are gated on this so the very first edge doesn't fire bogus sub-
  // edges using the kDefaultClockMs guess.
  bool      has_measured_period_         = false;
  uint32_t  last_rising_ms_              = 0;
  uint32_t  clock_period_ms_             = kDefaultClockMs;

  // Per-voice edge counter — increments on each accepted (external + sub-)
  // edge. Voice advances when counter % divider == 0. The clock multiplier
  // schedules sub-edges that count just like external ones.
  uint32_t  divider_count_[kVoiceCount]  = {0};

  // Sub-edge scheduler state (one slot per voice). When clock_multiplier
  // is > 1, OnClockEdge sets up `sub_edges_remaining_` advances spaced by
  // `sub_edge_interval_ms_`; Tick() fires them as they come due.
  int       sub_edges_remaining_[kVoiceCount] = {0};
  uint32_t  sub_edge_interval_ms_[kVoiceCount] = {0};
  uint32_t  next_sub_edge_ms_[kVoiceCount]     = {0};

  // Swing scheduler. step_fire_count_ counts voice advances; odd ones
  // are the off-beats. When swing > 0 an off-beat advance is deferred:
  // swing_pending_ holds it until Tick() sees now_ms >= swing_due_ms_.
  uint32_t  step_fire_count_[kVoiceCount] = {0};
  bool      swing_pending_[kVoiceCount]   = {false};
  uint32_t  swing_due_ms_[kVoiceCount]    = {0};
  uint32_t  swing_period_[kVoiceCount]    = {0};

  // All voice advances (external edge + sub-edge) route through here so
  // swing is applied uniformly: fires immediately on-beat, defers the
  // off-beat by the swing delay.
  void RequestAdvance(int i, uint32_t now_ms, uint32_t voice_period);

  // Internal clock generator. Called every Tick(); when clock_internal
  // is set it emits rising/falling edges into OnClockEdge() at the bpm
  // tempo. Free-running — edges are produced even while the transport
  // is disabled (OnClockEdge no-ops them) so the clock stays in phase.
  void GenerateInternalClock(uint32_t now_ms);

  bool      internal_running_      = false;   // generator initialised?
  bool      internal_high_         = false;   // current edge phase
  uint32_t  next_internal_edge_ms_ = 0;
  uint32_t  tap_last_ms_           = 0;       // previous Tap() timestamp
  uint32_t  last_clock_edge_ms_    = 0;       // for the clock-pulse indicator
};

}  // namespace seq
