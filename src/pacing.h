// When the in-between pictures happen. Smooth motion draws new pictures between the capture card's frames, timed to
// the headset's refresh: this file says which two frames to draw from, and how far between them, at any moment.
// Pure arithmetic in seconds on the steady clock, tested offline in tests/test_core.cpp.
#pragma once
#include <deque>

namespace pacing {

// A card sends frames on a fixed beat (60 a second, say), but they come off USB with a few milliseconds of jitter, and
// now and then one goes missing. This puts each frame back on the beat, so the in-betweens move evenly.
class SourceClock {
 public:
  void reset(double nominalPeriod);
  // Every frame the card sends, in order (repeats too), with when it arrived. Returns its time on the beat.
  double add(double arrived);
  double period() const { return period_; }

 private:
  double nominal_ = 1 / 60.0, period_ = 1 / 60.0, last_ = 0;
  bool started_ = false;
};

// What the screen shows at one moment.
struct Shot {
  enum Kind { Nothing, Hold, Between, Ahead };
  Kind kind = Nothing;
  int a = -1, b = -1;  // picture slots: Hold shows a; Between and Ahead use the pair a -> b
  float t = 0;         // Between: 0 is a, 1 is b. Ahead: how far past b, in gaps between a and b (0 to 1).
};

// The last few different pictures on the card's timeline. A game that runs at 30 on a 60 Hz signal sends every
// picture twice; the repeats never reach this, so the in-betweens span the real gap.
class Timeline {
 public:
  explicit Timeline(double nominalPeriod = 1 / 60.0) { clear(nominalPeriod); }
  void clear(double nominalPeriod);
  // A new picture at time (from SourceClock). cut: it's a different scene, so don't draw between it and the last one.
  void add(int slot, double time, bool cut);
  // What to show for the moment c on the card's timeline. ahead: past the newest picture, guess forward instead of
  // holding it (the low-delay mode).
  Shot at(double c, bool ahead) const;

  bool empty() const { return pics_.empty(); }
  double newest() const { return pics_.empty() ? 0 : pics_.back().time; }
  // The usual time between different pictures: 1/60 s for a 60 fps game, 1/30 for a 30 fps one.
  double gap() const { return gap_; }
  static constexpr int kKeep = 3;  // pictures kept, so slots older than this can be reused

 private:
  struct Pic {
    int slot;
    double time;
    double start;  // when drawing towards this picture starts: the one before, or later after a long still spell
    bool cut;
  };
  std::deque<Pic> pics_;  // oldest first
  double nominal_ = 1 / 60.0, gap_ = 1 / 60.0;
};

// How far behind the card the screen runs. Smooth motion needs the next picture before it can draw towards it, so it
// runs one gap (plus the time to unpack and send a picture) behind. This moves that delay gently, so the motion never
// visibly speeds up or slows down: up fast when pictures come late, down slowly (quickly only when far too high).
class Delay {
 public:
  void reset(double seconds) { value_ = seconds; }
  double step(double target);  // once per picture shown
  double value() const { return value_; }

 private:
  double value_ = 0.04;
};

// The longest a picture recently took from the card to the GPU, falling slowly when things get quicker (half a
// millisecond a frame). Samples over 50 ms count as 50: those are hitches, not how long it takes.
class PeakHold {
 public:
  void reset(double v) { value_ = v; }
  void add(double sample);
  double value() const { return value_; }

 private:
  double value_ = 0.01;
};

}  // namespace pacing
