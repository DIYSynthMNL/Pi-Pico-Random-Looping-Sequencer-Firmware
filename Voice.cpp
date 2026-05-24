// Voice.cpp — see Voice.h.

#include "Voice.h"

namespace seq {

void Voice::Init(const uint16_t* scale, int scale_length) {
  const uint16_t root = ScaleRoot(scale, scale_length);
  for (int i = 0; i < kMaxSteps; ++i) {
    cv_sequence_[i]      = root;
    trigger_sequence_[i] = 1;
  }
  next_step_           = 0;
  last_played_step_    = 0;
  pendulum_dir_        = 1;
  trigger_active_      = false;
  trigger_start_ticks_ = 0;
  trig_length_ms_      = 0;
  ticks_to_trigger_off_ = 0;
  last_dac_            = root;
  glide_value_         = static_cast<float>(root);
  glide_target_        = static_cast<float>(root);
  glide_rate_          = 0.0f;
  glide_ms_left_       = 0;
  glide_last_ms_       = 0;
  glide_ms_total_      = 0;
  last_advance_ms_     = 0;
  last_test_scale_ptr_ = nullptr;
  last_test_scale_len_ = 0;
  last_euclid_pulses_  = -1;
  last_euclid_rotate_  = -1;
  last_euclid_steps_   = -1;
  // test_cv_sequence_ filled lazily on first scale-aware Advance.
}

void Voice::Reset() {
  next_step_        = 0;
  last_played_step_ = 0;
  pendulum_dir_     = 1;
}

void Voice::ClearCv(const uint16_t* scale, int scale_length) {
  const uint16_t root = ScaleRoot(scale, scale_length);
  for (int i = 0; i < kMaxSteps; ++i) cv_sequence_[i] = root;
}

void Voice::ClearTriggers() {
  for (int i = 0; i < kMaxSteps; ++i) trigger_sequence_[i] = 1;
  // If Euclidean mode is on, force it to reassert on the next Advance
  // (otherwise the all-on sequence we just wrote would stick).
  last_euclid_pulses_ = -1;
}

void Voice::RotatePattern(int dir) {
  int steps = params_.number_of_steps;
  if (steps < kMinSteps) steps = kMinSteps;
  if (steps > kMaxSteps) steps = kMaxSteps;
  if (steps < 2) return;

  if (dir >= 0) {
    const uint16_t cv = cv_sequence_[steps - 1];
    const uint8_t  tr = trigger_sequence_[steps - 1];
    for (int i = steps - 1; i > 0; --i) {
      cv_sequence_[i]      = cv_sequence_[i - 1];
      trigger_sequence_[i] = trigger_sequence_[i - 1];
    }
    cv_sequence_[0]      = cv;
    trigger_sequence_[0] = tr;
  } else {
    const uint16_t cv = cv_sequence_[0];
    const uint8_t  tr = trigger_sequence_[0];
    for (int i = 0; i < steps - 1; ++i) {
      cv_sequence_[i]      = cv_sequence_[i + 1];
      trigger_sequence_[i] = trigger_sequence_[i + 1];
    }
    cv_sequence_[steps - 1]      = cv;
    trigger_sequence_[steps - 1] = tr;
  }
  // If Euclidean owns the triggers, force it to reassert so the rotate
  // doesn't fight a stale generated pattern.
  last_euclid_pulses_ = -1;
}

void Voice::Randomize(const uint16_t* scale, int scale_length) {
  if (!scale || scale_length <= 0) return;
  int steps = params_.number_of_steps;
  if (steps < kMinSteps) steps = kMinSteps;
  if (steps > kMaxSteps) steps = kMaxSteps;
  std::uniform_int_distribution<int> scale_dist(0, scale_length - 1);
  std::uniform_int_distribution<int> coin(0, 1);
  for (int i = 0; i < steps; ++i) {
    if (!(params_.cv_lock_mask & (1u << i))) {
      cv_sequence_[i] = scale[scale_dist(rng_)];
    }
    if (!(params_.trig_lock_mask & (1u << i))) {
      trigger_sequence_[i] = static_cast<uint8_t>(coin(rng_));
    }
  }
  // If Euclidean is on it'll otherwise overwrite our random triggers on
  // the next Advance — force it to reassert from the new state.
  last_euclid_pulses_ = -1;
}

void Voice::SetSequences(const uint16_t* cv, const uint8_t* trig) {
  if (cv) {
    for (int i = 0; i < kMaxSteps; ++i) cv_sequence_[i] = cv[i];
  }
  if (trig) {
    for (int i = 0; i < kMaxSteps; ++i) trigger_sequence_[i] = trig[i] ? 1 : 0;
  }
}

uint16_t Voice::ScaleRoot(const uint16_t* scale, int len) const {
  return (scale && len > 0) ? scale[0] : 0;
}

bool Voice::ProbabilityRoll(int pct) {
  if (pct <= 0)   return false;
  if (pct >= 100) return true;
  std::uniform_int_distribution<int> dist(1, 100);
  return dist(rng_) <= pct;
}

void Voice::RebuildTestSequenceIfNeeded(const uint16_t* scale, int len) {
  // Phase A: shape only. Phase B (audit 2c) will *prove* this saves work
  // by skipping the rebuild when the scale pointer/length haven't changed.
  if (scale == last_test_scale_ptr_ && len == last_test_scale_len_) return;
  last_test_scale_ptr_ = scale;
  last_test_scale_len_ = len;
  if (!scale || len <= 0) {
    for (int i = 0; i < kMaxSteps; ++i) test_cv_sequence_[i] = 0;
    return;
  }
  int idx = 0;
  for (int i = 0; i < kMaxSteps; ++i) {
    test_cv_sequence_[i] = scale[idx];
    idx = (idx + 1) % len;
  }
}

void Voice::RandomlyChangeCurrentStepCv(const uint16_t* scale, int len) {
  if (!scale || len <= 0) return;
  if (params_.cv_lock_mask & (1u << next_step_)) return;   // step CV frozen
  if (!ProbabilityRoll(params_.cv_change_pct)) return;

  // Neighbour-weighted random walk. Find the current note's scale index
  // (nearest match — the stored CV may not be exact after a scale
  // change), then move by a triangular delta in ±cv_reach so small
  // intervals dominate. Clamp at the scale ends so the line bounces off
  // the extremes rather than leaping across.
  const uint16_t cur = cv_sequence_[next_step_];
  int cur_idx = 0, best = 0x7FFFFFFF;
  for (int j = 0; j < len; ++j) {
    int d = static_cast<int>(scale[j]) - static_cast<int>(cur);
    if (d < 0) d = -d;
    if (d < best) { best = d; cur_idx = j; }
  }
  int reach = params_.cv_reach;
  if (reach < 1) reach = 1;
  std::uniform_int_distribution<int> dd(-reach, reach);
  const int delta = (dd(rng_) + dd(rng_)) / 2;   // triangular → small steps
  int idx = cur_idx + delta;
  if (idx < 0)        idx = 0;
  if (idx >= len)     idx = len - 1;
  cv_sequence_[next_step_] = scale[idx];
}

void Voice::RebuildEuclideanIfNeeded() {
  int steps = params_.number_of_steps;
  if (steps < kMinSteps) steps = kMinSteps;
  if (steps > kMaxSteps) steps = kMaxSteps;

  int pulses = params_.euclid_pulses;
  if (pulses <= 0) return;                 // Euclidean off
  if (pulses > steps) pulses = steps;

  int rotate = params_.euclid_rotate % steps;
  if (rotate < 0) rotate += steps;

  // Only regenerate when one of the inputs actually changed.
  if (pulses == last_euclid_pulses_ && rotate == last_euclid_rotate_ &&
      steps  == last_euclid_steps_) {
    return;
  }
  last_euclid_pulses_ = pulses;
  last_euclid_rotate_ = rotate;
  last_euclid_steps_  = steps;

  // Bresenham-Euclidean spread: step s carries a pulse when the running
  // count floor(s*pulses/steps) ticks over between s and s+1. Rotated
  // right by `rotate` so the user can shift where the pattern starts.
  for (int i = 0; i < kMaxSteps; ++i) {
    if (i >= steps) { trigger_sequence_[i] = 0; continue; }
    int s = i - rotate;
    if (s < 0) s += steps;
    const int prev = (s       * pulses) / steps;
    const int curr = ((s + 1) * pulses) / steps;
    trigger_sequence_[i] = (curr != prev) ? 1 : 0;
  }
}

void Voice::RandomlyChangeCurrentStepTrigger() {
  if (params_.trig_lock_mask & (1u << next_step_)) return;   // step trig frozen
  if (!ProbabilityRoll(params_.trig_change_pct)) return;
  std::uniform_int_distribution<int> coin(0, 1);
  trigger_sequence_[next_step_] = static_cast<uint8_t>(coin(rng_));
}

bool Voice::Advance(uint32_t now_ms, uint32_t gate_ms, int global_density_pct,
                    const uint16_t* scale, int scale_length) {
  int steps = params_.number_of_steps;
  if (steps < kMinSteps) steps = kMinSteps;
  if (steps > kMaxSteps) steps = kMaxSteps;
  if (next_step_ >= steps) next_step_ = 0;

  last_advance_ms_ = now_ms;

  RebuildTestSequenceIfNeeded(scale, scale_length);
  RebuildEuclideanIfNeeded();
  RandomlyChangeCurrentStepCv(scale, scale_length);
  // Euclidean owns the rhythm when it's on — skip the random trigger
  // mutation so the pattern stays stable instead of eroding.
  if (params_.euclid_pulses <= 0) RandomlyChangeCurrentStepTrigger();

  switch (params_.cv_source) {
    case CvSource::Test:
      last_dac_ = test_cv_sequence_[next_step_];
      break;
    case CvSource::Tuning:
      last_dac_ = kTuningCvSequence[next_step_];
      break;
    case CvSource::Normal:
    default:
      last_dac_ = cv_sequence_[next_step_];
      break;
  }

  const uint32_t gate_basis = (gate_ms < kMinClockMsForTrig)
                              ? kDefaultClockMs
                              : gate_ms;

  // Glide setup — slew the output toward the new note over glide_pct %
  // of the step period. glide_pct == 0 snaps instantly.
  glide_target_ = static_cast<float>(last_dac_);
  const uint32_t glide_ms = (gate_basis * params_.glide_pct) / 100;
  glide_ms_total_ = glide_ms;
  if (glide_ms == 0) {
    glide_value_   = glide_target_;
    glide_rate_    = 0.0f;
    glide_ms_left_ = 0;
  } else {
    glide_rate_    = (glide_target_ - glide_value_) /
                     static_cast<float>(glide_ms);
    glide_ms_left_ = glide_ms;
  }

  trig_length_ms_ = (gate_basis * params_.trig_length_pct) / 100;
  // Skip-retrigger mode: while a previous gate is still high, *don't*
  // refresh the trigger. CV + playhead still advance above; the gate
  // drops naturally at the original ticks_to_trigger_off_. The next
  // fire after that point starts a new note. With trig_length_pct >
  // 100 this produces silences proportional to gate length — the
  // cheap path to ambient density.
  const bool already_gating = trigger_active_;
  const bool can_arm        = !already_gating ||
                              params_.retrigger_mode == RetriggerMode::KillRestart;
  // Fire-time density gate. Voice's own fire_pct multiplied with the
  // global Sequencer density macro. A pattern with trig=1 only actually
  // fires when this roll succeeds.
  int density = global_density_pct;
  if (density < 0)   density = 0;
  if (density > 100) density = 100;
  const int effective_fire_pct = (params_.fire_pct * density) / 100;
  if (trigger_sequence_[next_step_] == 1 && can_arm &&
      ProbabilityRoll(effective_fire_pct)) {
    trigger_active_       = true;
    trigger_start_ticks_  = now_ms;
    ticks_to_trigger_off_ = now_ms + trig_length_ms_;
  }

  last_played_step_ = next_step_;

  // Pick the *next* step based on direction. The step we just played is
  // last_played_step_; this advances next_step_ for the upcoming Advance().
  switch (params_.step_direction) {
    case StepDirection::Reverse: {
      next_step_ = (next_step_ - 1 + steps) % steps;
      break;
    }
    case StepDirection::Pendulum: {
      // Bounce off endpoints without playing them twice in a row.
      // With steps=1 (degenerate) just stay put.
      if (steps <= 1) { next_step_ = 0; break; }
      int n = next_step_ + pendulum_dir_;
      if (n >= steps) { pendulum_dir_ = -1; n = steps - 2; }
      else if (n < 0) { pendulum_dir_ =  1; n = 1; }
      next_step_ = n;
      break;
    }
    case StepDirection::Random: {
      if (steps <= 1) { next_step_ = 0; break; }
      std::uniform_int_distribution<int> dist(0, steps - 1);
      next_step_ = dist(rng_);
      break;
    }
    case StepDirection::Forward:
    default:
      next_step_ = (next_step_ + 1) % steps;
      break;
  }
  return true;
}

bool Voice::Tick(uint32_t now_ms) {
  // Glide slew — advance glide_value_ toward glide_target_ by the
  // elapsed time since the last Tick. glide_last_ms_ == 0 means the
  // first Tick after Init/Reset, so skip (no valid delta yet).
  if (glide_last_ms_ != 0 && glide_ms_left_ > 0) {
    uint32_t dt = now_ms - glide_last_ms_;
    if (dt > glide_ms_left_) dt = glide_ms_left_;
    glide_value_   += glide_rate_ * static_cast<float>(dt);
    glide_ms_left_ -= dt;
    if (glide_ms_left_ == 0) glide_value_ = glide_target_;
  }
  glide_last_ms_ = now_ms;

  if (trigger_active_ && now_ms >= ticks_to_trigger_off_) {
    trigger_active_ = false;
    return true;
  }
  return false;
}

}  // namespace seq
