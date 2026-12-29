// The tuner: the pitch of the input, found with YIN (de Cheveigné and Kawahara, 2002) on the
// signal decimated to 24 kHz. It runs on the audio thread, only while the tuner is open, and
// covers 27 Hz (a 5-string bass's low B, with room) to 1.4 kHz (a guitar's 24th fret).
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>

namespace namb_tuner
{

constexpr double kInRate = 48000.0;
constexpr int kDecim = 2;
constexpr double kRate = kInRate / kDecim; // 24 kHz
constexpr int kWindow = 1024;              // samples compared at each lag (43 ms)
constexpr int kMaxLag = int(kRate / 27.0); // the lowest note's period
constexpr int kMinLag = int(kRate / 1400.0);
constexpr int kRing = 2048;                // >= kWindow + kMaxLag
constexpr int kHop = 1024;                 // a new reading every 43 ms
constexpr double kThreshold = 0.12;        // YIN's dip threshold: lower is stricter
constexpr double kQuietDb = -54.0;         // below this the string has stopped ringing

// A second-order low-pass (RBJ), run twice before decimating so nothing above 9 kHz folds down.
struct Lowpass
{
  double b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
  void set(double fc, double fs, double q)
  {
    const double w = 2.0 * M_PI * fc / fs, c = std::cos(w), al = std::sin(w) / (2.0 * q);
    const double a0 = 1.0 + al;
    b0 = (1.0 - c) / 2.0 / a0;
    b1 = (1.0 - c) / a0;
    b2 = b0;
    a1 = -2.0 * c / a0;
    a2 = (1.0 - al) / a0;
  }
  double tick(double x)
  {
    const double y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
  }
};

struct Tuner
{
  std::atomic<double> hz{0.0};    // the pitch, 0 when there is none
  std::atomic<double> level{-120}; // the input level the reading came from, dBFS

  Lowpass lp1, lp2;
  std::array<float, kRing> ring{};
  int write = 0, phase = 0, since = 0;
  bool was_on = false;
  double smooth_hz = 0.0;
  int misses = 0;
  std::array<double, kMaxLag + 2> d{};
  std::array<float, kWindow + kMaxLag> s{}; // the samples one reading looks at

  Tuner()
  {
    lp1.set(9000.0, kInRate, 0.54);
    lp2.set(9000.0, kInRate, 1.31);
  }

  // Audio thread: n samples of the input at 48 kHz.
  void process(const double* x, int n, bool on)
  {
    if (!on)
    {
      if (was_on)
      {
        hz.store(0.0, std::memory_order_relaxed);
        smooth_hz = 0.0;
      }
      was_on = false;
      return;
    }
    was_on = true;
    for (int i = 0; i < n; ++i)
    {
      const double y = lp2.tick(lp1.tick(x[i]));
      if (++phase < kDecim)
        continue;
      phase = 0;
      ring[size_t(write)] = float(y);
      write = (write + 1) % kRing;
      if (++since >= kHop)
      {
        since = 0;
        detect();
      }
    }
  }

  float at(int back) const { return ring[size_t((write - back + kRing * 2) % kRing)]; }

  void detect()
  {
    // The newest kWindow + kMaxLag samples, oldest first.
    constexpr int N = kWindow + kMaxLag;
    double sum = 0.0;
    for (int i = 0; i < N; ++i)
    {
      s[size_t(i)] = at(N - i);
      if (i >= N - kWindow)
        sum += double(s[size_t(i)]) * s[size_t(i)];
    }
    const double db = 10.0 * std::log10(sum / kWindow + 1e-12);
    level.store(db, std::memory_order_relaxed);
    if (db < kQuietDb)
    {
      miss();
      return;
    }
    // The difference function and its cumulative mean normalization; stop at the first dip
    // under the threshold once it has bottomed out.
    const float* w = s.data();
    double running = 0.0;
    int best = -1;
    d[0] = 1.0;
    for (int tau = 1; tau <= kMaxLag; ++tau)
    {
      double acc = 0.0;
      for (int j = 0; j < kWindow; ++j)
      {
        const double diff = double(w[j]) - double(w[j + tau]);
        acc += diff * diff;
      }
      running += acc;
      d[size_t(tau)] = running > 0.0 ? acc * tau / running : 1.0;
      if (tau > kMinLag + 1 && best < 0 && d[size_t(tau - 1)] < kThreshold && d[size_t(tau - 1)] <= d[size_t(tau)])
      {
        best = tau - 1;
        break;
      }
    }
    if (best < 0)
    {
      miss();
      return;
    }
    // A parabola through the dip and its neighbours finds the period between samples.
    const double a = d[size_t(best - 1)], b = d[size_t(best)], c = d[size_t(best + 1)];
    const double den = a - 2.0 * b + c;
    const double off = std::fabs(den) > 1e-12 ? std::clamp(0.5 * (a - c) / den, -0.5, 0.5) : 0.0;
    double period = double(best) + off;
    // Sharpen it several periods out: the same dip, m periods along, pins the period down m times
    // as finely (a high note's period is only a few samples long at this rate).
    const int m = int((kMaxLag - 2) / period);
    if (m >= 2)
    {
      const int c0 = int(std::lround(m * period));
      constexpr int kSpan = 3; // the guess can be a sample or two off after m periods
      double e[2 * kSpan + 1];
      for (int k = 0; k <= 2 * kSpan; ++k)
      {
        const int tau = std::clamp(c0 - kSpan + k, 1, kMaxLag);
        double acc = 0.0;
        for (int j = 0; j < kWindow; ++j)
        {
          const double diff = double(w[j]) - double(w[j + tau]);
          acc += diff * diff;
        }
        e[k] = acc;
      }
      int lo = 1;
      for (int k = 2; k < 2 * kSpan; ++k)
        if (e[k] < e[lo])
          lo = k;
      const double den2 = e[lo - 1] - 2.0 * e[lo] + e[lo + 1];
      if (e[lo] <= e[lo - 1] && e[lo] <= e[lo + 1] && den2 > 1e-12 && c0 - kSpan + lo + 1 <= kMaxLag)
        period = (double(c0 - kSpan + lo) + std::clamp(0.5 * (e[lo - 1] - e[lo + 1]) / den2, -0.5, 0.5)) / m;
    }
    const double f = kRate / period;
    // Smooth readings of one note (within a semitone), jump to a new one.
    if (smooth_hz > 0.0 && std::fabs(12.0 * std::log2(f / smooth_hz)) < 1.0)
      smooth_hz = 0.6 * smooth_hz + 0.4 * f;
    else
      smooth_hz = f;
    misses = 0;
    hz.store(smooth_hz, std::memory_order_relaxed);
  }

  // No pitch this time: hold the last reading briefly (a string's attack is noisy), then clear.
  void miss()
  {
    if (++misses >= 4)
    {
      smooth_hz = 0.0;
      hz.store(0.0, std::memory_order_relaxed);
    }
  }
};

} // namespace namb_tuner
