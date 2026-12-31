// What goes into the pedal on the board and what comes out of it, as it plays: the audio thread
// writes both down, and the window makes a picture of the latest of it, about 30 times a second.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace namb_scope
{
constexpr int kRing = 16384;  // a power of two
constexpr int kLook = 4096;   // the latest samples a picture is made of
constexpr int kPoints = 120;  // of each wave
constexpr int kBands = 60;    // of the spectrum, 30 Hz to 15 kHz as in the circuit's curve
constexpr double kQuiet = 0.004; // volts in and out below which there is nothing to show

class Scope
{
public:
  // The block it listens to, by its id; 0 for none. Any thread.
  std::atomic<uint64_t> uid{0};

  // Audio thread.
  void push(const double* in, const double* out, int n)
  {
    uint64_t at = count_.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i, ++at)
    {
      in_[size_t(at % kRing)].store(float(in[i]), std::memory_order_relaxed);
      out_[size_t(at % kRing)].store(float(out[i]), std::memory_order_relaxed);
    }
    count_.store(at, std::memory_order_release);
  }

  // Audio thread: where the oscillator that is part `part` is, -1..1; the `n`th of the pedal.
  void sway(int n, int part, double at)
  {
    if (n < kSways)
    {
      part_[size_t(n)].store(part, std::memory_order_relaxed);
      sway_[size_t(n)].store(float(at), std::memory_order_relaxed);
    }
  }
  void sways(int n) { sways_.store(std::min(n, kSways), std::memory_order_relaxed); }

  // One other thread. `volts` are a full-scale sample's. Lines of tab-separated numbers: level, the
  // loudest volts in and out; in and out, two periods of the note; spec, the output's loudness in
  // each band in dB. Only "level 0 0" when nothing plays. And always, while the engine runs, a line
  // for each oscillator: sway, its part and where it is.
  std::string read(double rate, double volts)
  {
    std::string text = look(rate, volts);
    if (uid.load(std::memory_order_relaxed) != 0 && still_ <= 5)
      for (int i = 0; i < sways_.load(std::memory_order_relaxed); ++i)
      {
        text += "sway\t" + std::to_string(part_[size_t(i)].load(std::memory_order_relaxed));
        add(text, sway_[size_t(i)].load(std::memory_order_relaxed), 3);
        text += "\n";
      }
    return text;
  }

private:
  static constexpr int kSways = 8;

  std::string look(double rate, double volts)
  {
    const uint64_t now = count_.load(std::memory_order_acquire);
    // A large buffer may leave a turn or two without anything new.
    still_ = now == last_ ? still_ + 1 : 0;
    last_ = now;
    if (uid.load(std::memory_order_relaxed) == 0 || now < uint64_t(kLook) || still_ > 5)
      return "level\t0\t0\n";
    std::vector<double> x(kLook), y(kLook);
    for (int i = 0; i < kLook; ++i)
    {
      const size_t k = size_t((now - uint64_t(kLook) + uint64_t(i)) % kRing);
      x[size_t(i)] = double(in_[k].load(std::memory_order_relaxed)) * volts;
      y[size_t(i)] = double(out_[k].load(std::memory_order_relaxed)) * volts;
    }
    double in = 0, out = 0;
    for (int i = kLook - 2048; i < kLook; ++i)
    {
      in = std::max(in, std::abs(x[size_t(i)]));
      out = std::max(out, std::abs(y[size_t(i)]));
    }
    if (!std::isfinite(in) || !std::isfinite(out) || (in < kQuiet && out < kQuiet))
      return "level\t0\t0\n";
    std::string text = "level";
    add(text, in, 4);
    add(text, out, 4);
    // Two periods of the note, begun where its ground wave rises through zero: so the picture
    // stands still while the note holds.
    const std::vector<double>& lead = in >= kQuiet ? x : y;
    const double period = pitch(lead, rate);
    double re = 0, im = 0;
    const int span = std::min(int(period * std::floor(2048.0 / period)), 2048);
    const int from = kLook - span;
    for (int i = 0; i < span; ++i)
    {
      const double a = 2.0 * M_PI * i / period;
      re += lead[size_t(from + i)] * std::cos(a);
      im += lead[size_t(from + i)] * std::sin(a);
    }
    double start = from + std::atan2(-re, im) / (2.0 * M_PI) * period;
    while (start + 3.0 * period < kLook - 2)
      start += period;
    while (start + 2.0 * period > kLook - 2)
      start -= period;
    while (start < 1.0)
      start += period;
    for (const auto* w : {&x, &y})
    {
      text += w == &x ? "\nin" : "\nout";
      for (int k = 0; k < kPoints; ++k)
      {
        const double at = std::clamp(start + 2.0 * period * k / (kPoints - 1), 0.0, double(kLook - 2));
        const size_t i = size_t(at);
        add(text, (*w)[i] + ((*w)[i + 1] - (*w)[i]) * (at - double(i)), 4);
      }
    }
    text += "\nspec";
    spectrum(y);
    for (int b = 0; b < kBands; ++b)
    {
      auto bin = [&](double k) { return 30.0 * std::pow(500.0, k / (kBands - 1)) / rate * kLook; };
      const double lo = bin(b - 0.5), hi = bin(b + 0.5);
      double top = 0;
      for (int i = int(std::ceil(lo)); i <= int(hi); ++i)
        top = std::max(top, size_[size_t(std::min(i, kLook / 2 - 1))]);
      // Down low a band is narrower than a bin: between the two beside it.
      const double mid = bin(b);
      const size_t i = size_t(std::min(mid, kLook / 2 - 2.0));
      top = std::max(top, size_[i] + (size_[i + 1] - size_[i]) * (mid - double(i)));
      add(text, 20.0 * std::log10(top + 1e-6), 1);
    }
    text += "\n";
    return text;
  }

  static void add(std::string& text, double v, int places)
  {
    char buf[32];
    snprintf(buf, sizeof(buf), "\t%.*f", places, v);
    text += buf;
  }

  // The note's period in samples, 50 to 1000 Hz; for a chord, or no note at all, some length that
  // suits it.
  static double pitch(const std::vector<double>& x, double rate)
  {
    constexpr int step = 8;
    const int n = kLook / step;
    std::vector<double> s(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i)
    {
      double sum = 0;
      for (int k = 0; k < step; ++k)
        sum += x[size_t(i * step + k)];
      s[size_t(i)] = sum / step;
    }
    const int lo = int(rate / step / 1000.0), hi = std::min(int(rate / step / 50.0), n / 2);
    std::vector<double> like(size_t(hi) + 2, 0.0);
    double most = 0;
    for (int lag = lo; lag <= hi + 1; ++lag)
    {
      double ab = 0, aa = 1e-12, bb = 1e-12;
      for (int i = 0; i + hi + 1 < n; ++i)
      {
        const double a = s[size_t(i)], b = s[size_t(i + lag)];
        ab += a * b;
        aa += a * a;
        bb += b * b;
      }
      like[size_t(lag)] = ab / std::sqrt(aa * bb);
      if (lag > lo)
        most = std::max(most, like[size_t(lag)]);
    }
    // The first peak that is nearly the best: the best itself may be two periods long.
    for (int lag = lo + 1; lag <= hi; ++lag)
    {
      const double a = like[size_t(lag - 1)], b = like[size_t(lag)], c = like[size_t(lag + 1)];
      if (b >= a && b >= c && b > 0.9 * most && b > 0.0)
      {
        const double bend = a - 2 * b + c;
        const double off = bend < -1e-12 ? std::clamp(0.5 * (a - c) / bend, -0.5, 0.5) : 0.0;
        return (lag + off) * step;
      }
    }
    return rate / 110.0;
  }

  // Leaves in `size_` how large a sine there is at each bin, in volts.
  void spectrum(const std::vector<double>& y)
  {
    static const int bits = 12; // of kLook
    static_assert(kLook == 1 << 12);
    if (window_.empty())
    {
      window_.resize(kLook);
      turn_.resize(kLook / 2);
      bins_.resize(kLook);
      size_.resize(kLook / 2);
      for (int i = 0; i < kLook; ++i)
        window_[size_t(i)] = 0.5 - 0.5 * std::cos(2.0 * M_PI * i / kLook);
      for (int i = 0; i < kLook / 2; ++i)
        turn_[size_t(i)] = std::polar(1.0, -2.0 * M_PI * i / kLook);
    }
    for (int i = 0; i < kLook; ++i)
    {
      int r = 0;
      for (int b = 0; b < bits; ++b)
        r |= ((i >> b) & 1) << (bits - 1 - b);
      bins_[size_t(r)] = y[size_t(i)] * window_[size_t(i)];
    }
    for (int half = 1; half < kLook; half *= 2)
      for (int at = 0; at < kLook; at += 2 * half)
        for (int k = 0; k < half; ++k)
        {
          const auto t = turn_[size_t(k * (kLook / (2 * half)))] * bins_[size_t(at + k + half)];
          bins_[size_t(at + k + half)] = bins_[size_t(at + k)] - t;
          bins_[size_t(at + k)] += t;
        }
    for (int i = 0; i < kLook / 2; ++i)
      size_[size_t(i)] = std::abs(bins_[size_t(i)]) * 4.0 / kLook;
  }

  std::array<std::atomic<float>, kRing> in_{}, out_{};
  std::atomic<uint64_t> count_{0};
  std::array<std::atomic<float>, kSways> sway_{};
  std::array<std::atomic<int>, kSways> part_{};
  std::atomic<int> sways_{0};
  // The reader's own.
  uint64_t last_ = 0;
  int still_ = 0;
  std::vector<double> window_, size_;
  std::vector<std::complex<double>> turn_, bins_;
};
} // namespace namb_scope
