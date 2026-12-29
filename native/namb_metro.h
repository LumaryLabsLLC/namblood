// The metronome: a click on every beat, the first of each 4/4 bar higher. It keeps time with the
// drums while they play, with a DAW's transport in a plugin, and with a clock of its own otherwise.
// It joins the output beside the drums, after the master volume, and plays through the tuner's mute.
#pragma once

#include <atomic>
#include <climits>
#include <cmath>

namespace namb_metro {

struct Metronome
{
  double beat = 0;               // its own clock, in beats
  bool was_on = false;
  long long last_k = LLONG_MIN;  // the last beat it clicked
  // The click playing: a sine burst that dies away in a few milliseconds.
  double t = 1.0, freq = 1000.0, amp = 0.0;
  double level_s = 0.0;
  std::atomic<int> beat_meter{-1}; // the beat in the bar (0..3) it last clicked, -1 when off

  // Adds the clicks for one block to L and R. `b0` is the beat at the block's start when the
  // drums or a DAW keep the time (`locked`), and `running` says whether that time is moving.
  void process(double* L, double* R, int n, double rate, bool on, double bpm, double level_db, bool locked,
               bool running, double b0)
  {
    bpm = std::clamp(bpm, 20.0, 400.0);
    const double target = std::pow(10.0, std::clamp(level_db, -60.0, 12.0) / 20.0);
    if (!on)
    {
      was_on = false;
      beat_meter.store(-1, std::memory_order_relaxed);
    }
    else if (!was_on)
    {
      was_on = true;
      beat = 0;            // its own clock starts on beat 1
      last_k = LLONG_MIN;
      level_s = target;    // and the first click is at full level
    }
    const bool moving = on && (locked ? running : true);
    double start = locked ? b0 : beat;
    const double per = bpm / (60.0 * rate);
    const double b1 = start + n * per;
    // A jump (the DAW moved its playhead): click again from where it is.
    if (last_k != LLONG_MIN && (double(last_k) > b1 + 0.5 || double(last_k) < start - 2.0))
      last_k = LLONG_MIN;
    const double smooth = std::exp(-1.0 / (0.010 * rate));
    long long k = (long long)std::ceil(start - 1e-9);
    int next = moving && double(k) < b1 ? std::clamp(int((double(k) - start) / per), 0, n - 1) : n;
    for (int i = 0; i < n; ++i)
    {
      if (i == next)
      {
        if (k > last_k)
        {
          const bool down = ((k % 4) + 4) % 4 == 0;
          t = 0.0;
          freq = down ? 1650.0 : 1100.0;
          amp = down ? 0.55 : 0.36;
          last_k = k;
          beat_meter.store(int(((k % 4) + 4) % 4), std::memory_order_relaxed);
        }
        ++k;
        next = double(k) < b1 ? std::clamp(int((double(k) - start) / per), i + 1, n) : n;
      }
      level_s = smooth * level_s + (1 - smooth) * target;
      if (t < 0.045)
      {
        const double env = std::exp(-t / 0.006) * std::min(1.0, t / 0.0004);
        const double s = amp * env * std::sin(2.0 * M_PI * freq * t) * level_s;
        L[i] += s;
        R[i] += s;
        t += 1.0 / rate;
      }
    }
    if (!locked && moving)
      beat = b1;
  }
};

} // namespace namb_metro
