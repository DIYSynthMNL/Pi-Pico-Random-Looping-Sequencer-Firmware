// Voice.h
// One voice of the generative ambient sequencer. The polyphonic version of
// the module (see project_generative_ambient_sequencer in Claude memory)
// will instantiate N of these; the v0.3 codebase ships with N=1 wired
// through Sequencer::kVoiceCount, but the engine is shaped so that growing
// to 4 is a parameter change, not a rewrite.
//
// A Voice owns:
//   - its own 16-step CV and trigger sequences
//   - its own probability / step-count / trigger-length parameters
//   - its own RNG state
//   - its own trigger-off timer
//
// The Voice does NOT own:
//   - the clock (Sequencer does — it distributes ticks)
//   - the quantizer scale buffer (Sequencer holds the pointer, passes it in)
//   - transport state (Sequencer)
//   - any GPIO / DAC / display (host)

#pragma once
#include <cstdint>
#include <random>

namespace seq {

constexpr int      kMaxSteps        = 32;
constexpr int      kMinSteps        = 2;
constexpr int      kMaxOctaves      = 5;
constexpr int      kMinOctaves      = 1;

constexpr uint32_t kDefaultClockMs    = 250;   // ≈ 240 BPM
constexpr uint32_t kMinClockMsForTrig = 50;

inline constexpr uint16_t kTuningCvSequence[kMaxSteps] = {
  816, 1632, 816, 1632, 816, 1632, 816, 1632,
  816, 1632, 816, 1632, 816, 1632, 816, 1632,
  816, 1632, 816, 1632, 816, 1632, 816, 1632,
  816, 1632, 816, 1632, 816, 1632, 816, 1632,
};

enum class CvSource : uint8_t {
  Normal = 0,
  Test   = 1,
  Tuning = 2,
};

// How the playhead walks the step buffer each Advance().
//   Forward  — 0, 1, 2, ..., N-1, 0, 1, ...
//   Reverse  — N-1, N-2, ..., 0, N-1, ...
//   Pendulum — 0, 1, 2, ..., N-1, N-2, ..., 1, 0, 1, ... (no double endpoints)
//   Random   — uniform over [0, N-1]
enum class StepDirection : uint8_t {
  Forward  = 0,
  Reverse  = 1,
  Pendulum = 2,
  Random   = 3,
};

// What happens when a step fires while a previous trigger is still
// gating (only possible once trig_length_pct can exceed 100% of the
// clock period).
//   KillRestart — re-arm the gate timer from now_ms; gate stays high
//                 continuously while steps keep firing. Today's
//                 implicit behaviour, arpeggio-shaped.
//   Skip        — leave the gate timer alone. CV + playhead still
//                 advance, but the trigger isn't refreshed. The gate
//                 drops naturally at the original ticks_to_trigger_off_
//                 and the *next* fire after that is the next "new
//                 note." Produces silences proportional to gate
//                 length — the cheap path to ambient density.
enum class RetriggerMode : uint8_t {
  KillRestart = 0,
  Skip        = 1,
};

struct VoiceParams {
  int  number_of_steps    = 16;
  int  cv_change_pct      = 0;
  int  trig_change_pct    = 0;
  int  trig_length_pct    = 50;

  // Fire-time probability gate. A step with trigger_sequence_[i]==1
  // *would* fire, but only does so when a roll against this percent
  // succeeds. Compounds with the global Sequencer density_pct macro:
  //   effective = (voice.fire_pct * global.density_pct) / 100
  // 100 = always fire when the pattern says so (legacy behaviour).
  // 35 = ~one in three pattern-triggers actually fire — the ambient
  //      default. Marbles' bias / Pamela's probability per output.
  int  fire_pct           = 35;

  // How far a CV mutation may move, in scale degrees. The new note is a
  // neighbour-weighted random walk from the current one — a triangular
  // delta in ±cv_reach, so small steps dominate and big leaps are rare.
  // 1 = strictly stepwise; large = wide, ≈ fully-random jumpiness.
  int  cv_reach           = 4;

  // Per-voice clock rate. Effective rate = clock_multiplier / clock_divider.
  //   divider only:           1/2, 1/3, 1/4 … (slower than the master clock)
  //   multiplier only:        x2, x3, x4 …    (faster — Sequencer fires
  //                           sub-edges between external clock edges)
  //   both > 1:               any rational ratio, e.g. mult=3 div=2 → 3:2
  // Sequencer's sub-edge scheduler is the source of truth for the
  // multiplier; this struct just carries the params for it to read.
  int  clock_divider      = 1;
  int  clock_multiplier   = 1;

  CvSource      cv_source      = CvSource::Normal;
  StepDirection step_direction = StepDirection::Forward;
  RetriggerMode retrigger_mode = RetriggerMode::KillRestart;

  // Glide / portamento. 0 = off (CV jumps instantly on each step).
  // 1..100 = the fraction of the step period the output CV takes to
  // slew linearly from the previous note to the new one.
  int  glide_pct          = 0;

  // Euclidean rhythm. euclid_pulses == 0 → off (triggers come from the
  // stored/edited sequence). > 0 → trigger_sequence_ is regenerated as
  // an even (Bresenham-Euclidean) spread of that many pulses across
  // number_of_steps, rotated right by euclid_rotate steps.
  int  euclid_pulses      = 0;
  int  euclid_rotate      = 0;

  // Per-step mutation locks, one mask per domain. Bit i set → step i is
  // frozen against that kind of random mutation: cv_lock_mask blocks
  // cv_change, trig_lock_mask blocks trig_change. Independent, so you
  // can anchor the melody while the rhythm drifts (or vice versa).
  // 32-bit so it covers all kMaxSteps.
  uint32_t cv_lock_mask   = 0;
  uint32_t trig_lock_mask = 0;
};

class Voice {
 public:
  // Initialize per-voice state. Pass the current scale + length so the
  // initial cv_sequence is filled with the scale's root note (not 0).
  // Both args default to nullptr/0 for callers that don't have a scale
  // yet — degrades to root=0 in that case.
  void Init(const uint16_t* scale = nullptr, int scale_length = 0);
  // Reset the playhead to step 0 without clearing the sequences themselves.
  void Reset();

  // One-shot clears, replacing the v0.2 destructive "erase" toggles.
  // ClearCv() forces every CV step to the supplied scale's root note.
  // ClearTriggers() forces every trigger to ON.
  // Called by the host (or a menu ActionItem) when the user asks.
  void ClearCv(const uint16_t* scale, int scale_length);
  void ClearTriggers();

  // Rotate the live pattern (CV + trigger) by one step within the
  // active number_of_steps window. dir >= 0 shifts each step's data
  // later (step i → i+1, last wraps to 0); dir < 0 shifts earlier.
  void RotatePattern(int dir);

  // Replace cv_sequence + trigger_sequence within the active
  // number_of_steps window with a fresh random pattern — uniform-random
  // scale degree per step, 50% trigger density. Locked steps
  // (cv_lock_mask / trig_lock_mask bits) are left untouched.
  void Randomize(const uint16_t* scale, int scale_length);

  // Bulk-load both per-step arrays. Used by the sim's persistence
  // layer to restore the live mutated state after restart. `cv` and
  // `trig` must each point to kMaxSteps entries. Pass nullptr to skip
  // either side.
  void SetSequences(const uint16_t* cv, const uint8_t* trig);

  void SetParams(const VoiceParams& p) { params_ = p; }
  void Seed(uint64_t s) { rng_.seed(static_cast<uint32_t>(s)); }

  // Advance one step. Called by Sequencer when the voice's clock divider
  // says "this edge is yours." `now_ms` is the millisecond clock; `gate_ms`
  // is the current clock gate width (Sequencer's measurement, with the
  // kMinClockMsForTrig floor applied so the first/manual pulse still emits
  // a visible gate). `global_density_pct` is the Sequencer's master
  // density macro (0..100), multiplied with voice.fire_pct at fire time.
  // `scale` + `scale_length` are the shared quantizer scale, owned by
  // Sequencer/host.
  // Returns true if a step actually fired.
  bool Advance(uint32_t now_ms, uint32_t gate_ms, int global_density_pct,
               const uint16_t* scale, int scale_length);

  // Trigger-off timer. Sequencer calls this regularly. Returns true if the
  // trigger transitioned off this call.
  bool Tick(uint32_t now_ms);

  // ---- Read-only state ----
  int       last_played_step() const { return last_played_step_; }
  uint16_t  last_dac()         const { return last_dac_; }
  // NOTE: glide_output()/glide_output16() and the glide_value_ slew
  // (Init/Advance/Tick) are intentionally kept though the sim doesn't
  // call them — the sim audition runs its own per-sample glide. This is
  // the engine's DAC-output model: the slewed CV a future Pico-SDK
  // hardware host (#33) writes to the DAC for portamento. Kept on
  // purpose; not dead code to prune.
  //
  // Glided output — slews toward last_dac() per the glide_pct param.
  // Equals last_dac() exactly when glide is off. 12-bit native (0..4095).
  uint16_t  glide_output()     const {
    return static_cast<uint16_t>(glide_value_ + 0.5f);
  }

  // Glide output expressed in 16-bit DAC space (0..65535), so the sim
  // can model either a 12-bit or a 16-bit DAC. With dac_bits == 12 the
  // value is snapped to the 12-bit grid (multiples of 16) — the coarse
  // quantization is what makes a slow glide audibly step. dac_bits == 16
  // keeps full float precision for a smooth glide. The engine itself
  // stays 12-bit-native; only this output stage is resolution-aware.
  uint16_t  glide_output16(int dac_bits) const {
    if (dac_bits <= 12) {
      int v = static_cast<int>(glide_value_ + 0.5f);
      if (v < 0) v = 0; else if (v > 4095) v = 4095;
      return static_cast<uint16_t>(v << 4);
    }
    float v = glide_value_ * 16.0f;
    if (v < 0.0f) v = 0.0f; else if (v > 65535.0f) v = 65535.0f;
    return static_cast<uint16_t>(v + 0.5f);
  }
  bool      trig_active()      const { return trigger_active_; }
  // Glide duration of the most recent step, in ms (0 = glide off).
  uint32_t  glide_ms_total()   const { return glide_ms_total_; }
  // Host-ms timestamp of the most recent Advance() — i.e. when the last
  // step fired. 0 until the first step. Lets the host show a "waiting
  // for the first clock edge" state after the transport starts.
  uint32_t  last_advance_ms()  const { return last_advance_ms_; }
  int       clock_divider()    const { return params_.clock_divider; }
  int       clock_multiplier() const { return params_.clock_multiplier; }
  const uint16_t* cv_sequence()      const { return cv_sequence_; }
  const uint8_t*  trigger_sequence() const { return trigger_sequence_; }

 private:
  VoiceParams params_{};

  uint16_t cv_sequence_[kMaxSteps]      = {0};
  uint8_t  trigger_sequence_[kMaxSteps] = {0};
  uint16_t test_cv_sequence_[kMaxSteps] = {0};

  // The scale pointer the test sequence was last built against. Lets us
  // skip RebuildTestSequence on every step (audit 2c, lands in Phase B,
  // shape is here in Phase A).
  const uint16_t* last_test_scale_ptr_ = nullptr;
  int             last_test_scale_len_ = 0;

  // Cache for RebuildEuclideanIfNeeded — the euclid params the trigger
  // pattern was last generated for. -1 forces a rebuild.
  int last_euclid_pulses_ = -1;
  int last_euclid_rotate_ = -1;
  int last_euclid_steps_  = -1;

  int   next_step_                = 0;
  int   last_played_step_         = 0;

  // Pendulum direction (+1 or -1). Flips when next_step_ hits the
  // endpoints. Forward/Reverse/Random ignore this. Reset to +1 on
  // Init/Reset so a paused-and-resumed voice doesn't carry a stale
  // direction from a previous mode.
  int   pendulum_dir_             = 1;

  bool     trigger_active_        = false;
  uint32_t trigger_start_ticks_   = 0;
  uint32_t trig_length_ms_        = 0;
  uint32_t ticks_to_trigger_off_  = 0;

  uint16_t last_dac_              = 0;

  // Glide state. glide_value_ is the live slewed output; it chases
  // glide_target_ (the step's CV) at glide_rate_ DAC-units/ms for
  // glide_ms_left_ more milliseconds. Advanced in Tick().
  float    glide_value_           = 0.0f;
  float    glide_target_          = 0.0f;
  float    glide_rate_            = 0.0f;
  uint32_t glide_ms_left_         = 0;
  uint32_t glide_last_ms_         = 0;
  uint32_t glide_ms_total_        = 0;   // glide duration set at last Advance
  uint32_t last_advance_ms_       = 0;   // host-ms timestamp of last Advance

  std::mt19937 rng_{std::random_device{}()};

  bool     ProbabilityRoll(int pct);
  void     RebuildTestSequenceIfNeeded(const uint16_t* scale, int len);
  void     RebuildEuclideanIfNeeded();
  void     RandomlyChangeCurrentStepCv(const uint16_t* scale, int len);
  void     RandomlyChangeCurrentStepTrigger();
  uint16_t ScaleRoot(const uint16_t* scale, int len) const;
};

}  // namespace seq
