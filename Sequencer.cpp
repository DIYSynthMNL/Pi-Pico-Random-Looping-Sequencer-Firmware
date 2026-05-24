// Sequencer.cpp — see Sequencer.h.

#include "Sequencer.h"

namespace seq {

void Sequencer::Init() {
  for (int i = 0; i < kVoiceCount; ++i) {
    voices_[i].Init(params_.scale, params_.scale_length);
    divider_count_[i]        = 0;
    sub_edges_remaining_[i]  = 0;
    sub_edge_interval_ms_[i] = 0;
    next_sub_edge_ms_[i]     = 0;
    step_fire_count_[i]      = 0;
    swing_pending_[i]        = false;
    swing_due_ms_[i]         = 0;
    swing_period_[i]         = 0;
  }
  step_changed_on_clock_pulse_ = false;
  have_clock_period_           = false;
  has_measured_period_         = false;
  last_rising_ms_              = 0;
  clock_period_ms_             = kDefaultClockMs;
  internal_running_            = false;
  internal_high_               = false;
  next_internal_edge_ms_       = 0;
  tap_last_ms_                 = 0;
}

// Internal clock generator — emits edges into OnClockEdge() at the bpm
// tempo when params_.clock_internal is set. Free-running so the tempo
// keeps phase even while transport is stopped.
void Sequencer::GenerateInternalClock(uint32_t now_ms) {
  if (!params_.clock_internal) {
    internal_running_ = false;   // re-arm so re-enabling restarts cleanly
    return;
  }
  int bpm = params_.bpm;
  if (bpm < 20)  bpm = 20;
  if (bpm > 300) bpm = 300;
  const uint32_t half = 30000u / static_cast<uint32_t>(bpm);  // half a cycle

  if (!internal_running_) {
    internal_running_      = true;
    internal_high_         = false;
    next_internal_edge_ms_ = now_ms + half;
    // Seed the period so multiplier sub-edges work from the first edge
    // (OnClockEdge re-measures it rising-to-rising thereafter).
    clock_period_ms_       = 60000u / static_cast<uint32_t>(bpm);
    has_measured_period_   = true;
  }
  while (now_ms >= next_internal_edge_ms_) {
    internal_high_ = !internal_high_;
    OnClockEdge(internal_high_, next_internal_edge_ms_);
    next_internal_edge_ms_ += half;
  }
}

int Sequencer::Tap(uint32_t now_ms) {
  if (tap_last_ms_ != 0) {
    const uint32_t interval = now_ms - tap_last_ms_;
    if (interval >= 200 && interval <= 3000) {   // 20..300 BPM musical range
      int b = static_cast<int>(60000u / interval);
      if (b < 20)  b = 20;
      if (b > 300) b = 300;
      params_.bpm = b;
    }
  }
  tap_last_ms_ = now_ms;
  return params_.bpm;
}

void Sequencer::Reset() {
  for (int i = 0; i < kVoiceCount; ++i) {
    voices_[i].Reset();
    divider_count_[i]       = 0;
    sub_edges_remaining_[i] = 0;   // cancel any in-flight sub-edges
    step_fire_count_[i]     = 0;   // step 0 is on-beat again
    swing_pending_[i]       = false;
  }
}

// Route every voice advance through here so swing is applied uniformly.
// Even fire counts are on-beats, odd counts are off-beats. swing_pct is
// 0..100 with 50 = straight: >50 delays the off-beat, <50 delays the
// on-beat (which makes the off-beat land relatively early). Delay =
// |swing-50|% of the step period.
void Sequencer::RequestAdvance(int i, uint32_t now_ms, uint32_t voice_period) {
  // If a previous off-beat is still pending, flush it first so a step
  // is never silently dropped (shouldn't happen — delay < period — but
  // cheap insurance).
  if (swing_pending_[i]) {
    voices_[i].Advance(swing_due_ms_[i], swing_period_[i],
                       params_.density_pct,
                       params_.scale, params_.scale_length);
    swing_pending_[i] = false;
  }

  const bool off_beat = (step_fire_count_[i] & 1u) != 0u;
  ++step_fire_count_[i];

  uint32_t delay = 0;
  const int s = params_.swing_pct;
  if (s > 50 && off_beat) {
    delay = (static_cast<uint32_t>(s - 50) * voice_period) / 100u;
  } else if (s < 50 && !off_beat) {
    delay = (static_cast<uint32_t>(50 - s) * voice_period) / 100u;
  }
  if (delay == 0) {
    voices_[i].Advance(now_ms, voice_period,
                       params_.density_pct,
                       params_.scale, params_.scale_length);
  } else {
    swing_pending_[i] = true;
    swing_due_ms_[i]  = now_ms + delay;
    swing_period_[i]  = voice_period;
  }
}

void Sequencer::Tick(uint32_t now_ms) {
  // Self-clock first (free-running — edges no-op'd by OnClockEdge while
  // disabled, but the generator keeps phase).
  GenerateInternalClock(now_ms);

  if (!params_.enabled) {
    // Transport disabled — drop any pending sub-edges + swing advances
    // so they don't burst-fire when transport re-enables. Trigger-off
    // timers still run so an in-flight gate can close cleanly.
    for (int i = 0; i < kVoiceCount; ++i) {
      sub_edges_remaining_[i] = 0;
      swing_pending_[i]       = false;
    }
    for (int i = 0; i < kVoiceCount; ++i) voices_[i].Tick(now_ms);
    return;
  }

  for (int i = 0; i < kVoiceCount; ++i) {
    // Fire a deferred (swung) off-beat advance that has come due.
    if (swing_pending_[i] && now_ms >= swing_due_ms_[i]) {
      voices_[i].Advance(swing_due_ms_[i], swing_period_[i],
                         params_.density_pct,
                         params_.scale, params_.scale_length);
      swing_pending_[i] = false;
    }

    // Fire scheduled sub-edges that have come due. Each accepted sub-edge
    // increments the divider counter just like a real external edge.
    while (sub_edges_remaining_[i] > 0 && now_ms >= next_sub_edge_ms_[i]) {
      int div  = voices_[i].clock_divider();
      int mult = voices_[i].clock_multiplier();
      if (div  < 1) div  = 1;
      if (mult < 1) mult = 1;
      const uint32_t voice_period =
          (clock_period_ms_ * static_cast<uint32_t>(div))
          / static_cast<uint32_t>(mult);
      if (divider_count_[i] % static_cast<uint32_t>(div) == 0) {
        RequestAdvance(i, next_sub_edge_ms_[i], voice_period);
      }
      ++divider_count_[i];
      --sub_edges_remaining_[i];
      next_sub_edge_ms_[i] += sub_edge_interval_ms_[i];
    }
    voices_[i].Tick(now_ms);
  }
}


void Sequencer::OnClockEdge(bool rising, uint32_t now_ms) {
  // Note the edge even while disabled — drives the host clock indicator.
  last_clock_edge_ms_ = now_ms;

  if (rising && !step_changed_on_clock_pulse_) {
    step_changed_on_clock_pulse_ = true;

    // Measure period (rising-to-rising). This runs regardless of the
    // transport state: a clock that has been ticking for a few pulses
    // before the user presses play is then already fully measured, so
    // the first step fires in time — with the right trig length and
    // multiplier sub-edges — instead of spending two edges re-learning
    // the tempo from scratch. On the very first rising edge we have no
    // previous edge to subtract from, so keep the default.
    if (have_clock_period_) {
      const uint32_t p = now_ms - last_rising_ms_;
      if (p > 0) {
        clock_period_ms_     = p;
        has_measured_period_ = true;
      }
    }
    have_clock_period_ = true;
    last_rising_ms_    = now_ms;

    // Step advancing is gated on the transport — period measurement
    // above is not. Each voice advances when its accepted-edge counter
    // is divisible by its clock_divider. Counter wraps naturally on
    // overflow. When multiplier > 1 the voice fires immediately on this
    // edge and schedules (mult-1) additional sub-edges spaced evenly
    // across the measured *period* (rising-to-rising).
    if (params_.enabled) {
      for (int i = 0; i < kVoiceCount; ++i) {
        int div  = voices_[i].clock_divider();
        int mult = voices_[i].clock_multiplier();
        if (div  < 1) div  = 1;
        if (mult < 1) mult = 1;

        const uint32_t sub_interval =
            clock_period_ms_ / static_cast<uint32_t>(mult);
        // Voice's effective step period: shared period × divider /
        // multiplier. This becomes the basis for trig length in
        // Voice::Advance.
        const uint32_t voice_period =
            (clock_period_ms_ * static_cast<uint32_t>(div))
            / static_cast<uint32_t>(mult);

        if (divider_count_[i] % static_cast<uint32_t>(div) == 0) {
          RequestAdvance(i, now_ms, voice_period);
        }
        ++divider_count_[i];

        // (Re-)set the sub-edge schedule for this period. Skip when we
        // don't yet have a measured period (first edge after Init/Reset
        // with a cold clock).
        if (mult > 1 && has_measured_period_) {
          sub_edges_remaining_[i]  = mult - 1;
          sub_edge_interval_ms_[i] = sub_interval;
          next_sub_edge_ms_[i]     = now_ms + sub_interval;
        } else {
          sub_edges_remaining_[i]  = 0;
        }
      }
    }
  }

  if (!rising && step_changed_on_clock_pulse_) {
    // Falling edge — just clear the debounce. Period (not gate width) is
    // enough for both trig length and sub-edge spacing.
    step_changed_on_clock_pulse_ = false;
  }
}

void Sequencer::OnDigitalEdge(bool rising, uint32_t now_ms) {
  (void)now_ms;
  if (!rising) return;
  switch (params_.digital_in_mode) {
    case DigitalInMode::Reset:
      Reset();
      break;
    case DigitalInMode::RunStop:
      params_.enabled = !params_.enabled;
      break;
    case DigitalInMode::Freeze:
      // Phase B will wire the held-while-high semantic.
      break;
    case DigitalInMode::None:
    default:
      break;
  }
}

}  // namespace seq
