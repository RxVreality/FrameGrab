#include "pacing.h"

#include <algorithm>
#include <cmath>

namespace pacing {

void SourceClock::reset(double nominalPeriod) {
  nominal_ = period_ = nominalPeriod > 0 ? nominalPeriod : 1 / 60.0;
  started_ = false;
}

double SourceClock::add(double arrived) {
  double gap = arrived - last_;
  // First frame, or the card stalled or jumped: start the beat again from here.
  if (!started_ || gap < -period_ || gap > 0.25) {
    started_ = true;
    last_ = arrived;
    return last_;
  }
  long n = std::max(1L, std::lround(gap / period_));
  double predicted = last_ + double(n) * period_;
  double err = arrived - predicted;
  // The beat's length learns slowly (a "60 Hz" card often runs at 59.94); its phase follows a tenth of each error, so
  // jitter of a few milliseconds turns into a few tenths.
  period_ += 0.02 * err / double(n);
  period_ = std::min(nominal_ * 1.03, std::max(nominal_ * 0.97, period_));
  last_ = predicted + 0.1 * err;
  return last_;
}

void Timeline::clear(double nominalPeriod) {
  pics_.clear();
  nominal_ = gap_ = nominalPeriod > 0 ? nominalPeriod : 1 / 60.0;
}

void Timeline::add(int slot, double time, bool cut) {
  Pic p{slot, time, time, cut};
  if (!pics_.empty()) {
    const Pic& last = pics_.back();
    double g = time - last.time;
    // After a still spell (a menu, a pause) the next picture is drawn towards over one usual gap, not the whole
    // spell, which would play the first moment of motion in slow motion and late.
    p.start = std::max(last.time, time - 1.5 * gap_);
    if (g > 0) gap_ += 0.2 * (std::min(std::max(g, nominal_), 3 * nominal_) - gap_);
  }
  pics_.push_back(p);
  while (int(pics_.size()) > kKeep) pics_.pop_front();
}

Shot Timeline::at(double c, bool ahead) const {
  Shot s;
  if (pics_.empty()) return s;
  const Pic& newest = pics_.back();
  s.kind = Shot::Hold;
  s.a = newest.slot;
  if (c >= newest.time) {
    // Past the newest picture. Holding it is always right; guessing forward is the low-delay mode, and stops after
    // one gap so a card that stops sending doesn't drag the picture off.
    if (!ahead || pics_.size() < 2 || newest.cut) return s;
    double span = newest.time - newest.start;
    if (span <= 0) return s;
    double past = (c - newest.time) / span;
    if (past > 1.5) return s;
    s.kind = Shot::Ahead;
    s.a = pics_[pics_.size() - 2].slot;
    s.b = newest.slot;
    s.t = float(std::min(past, 1.0));
    return s;
  }
  for (int i = int(pics_.size()) - 1; i >= 1; --i) {
    const Pic& to = pics_[i];
    const Pic& from = pics_[i - 1];
    if (c >= to.time) continue;  // only for i = newest, already handled
    if (c < from.time) continue;
    if (c < to.start || to.cut) {
      // Waiting through a still spell, or across a scene change: show whole pictures, switching halfway.
      bool second = to.cut && c >= (to.start + to.time) / 2;
      s.kind = Shot::Hold;
      s.a = second ? to.slot : from.slot;
      return s;
    }
    s.kind = Shot::Between;
    s.a = from.slot;
    s.b = to.slot;
    s.t = float((c - to.start) / (to.time - to.start));
    return s;
  }
  s.a = pics_.front().slot;  // earlier than anything kept
  return s;
}

double Delay::step(double target) {
  double d = target - value_;
  // Far too much delay (after a hitch) comes off quickly; the last bit slowly, so nobody sees the motion hurry.
  if (d < -0.02) value_ += std::max(d, -0.002);
  else value_ += d > 0 ? std::min(d, 0.001) : std::max(d, -0.0001);
  return value_;
}

void PeakHold::add(double sample) {
  // A one-off hitch (the GPU starting up, the system busy) mustn't set the delay for the next minute.
  sample = std::min(sample, 0.05);
  value_ = std::max(sample, value_ - 0.0005);
}

}  // namespace pacing
