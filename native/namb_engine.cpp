// namb_engine.cpp: real-time NAM amp-sim engine behind the C ABI in namb.h.
//
// Signal chain (mono until a stereo IR at the end):
//   input gain -> noise gate detector -> blocks... -> output gain -> soft limiter -> out
// Each block is a NAM capture or a cab IR with its own input/output gain, wet mix and
// loudness normalize. The gate gain and the bass/mid/treble EQ run right after the last
// enabled NAM block (with none, right after the input).
//
// Threading: the UI thread owns every namb_* call. The audio thread only reads the
// "active" objects and atomics. Blocks, chains and DI files are built and Reset() on the
// UI thread, then handed to the audio thread through a flag it checks at block start, so
// the audio thread never allocates, locks or frees. A chain is an immutable list of shared
// blocks: editing builds a new list, so blocks that stay keep their state.

#include "namb.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "NAM/dsp.h"
#include "NAM/get_dsp.h"
#include "NAM/wav.h"
#include "json.hpp"

#include "../third_party/miniaudio/miniaudio.h"

namespace
{

constexpr double kRate = 48000.0;  // engine rate; miniaudio converts to and from the device
constexpr int kMaxBlock = 4096;    // largest chunk handed to the models
constexpr double kTargetLoudnessDb = -18.0;
// IRs are first scaled to unit energy (never boosted, at most -48 dB), then a cab-length IR
// gets a further -18 dB so it sits like a speaker cabinet: the TONE3000 plugin's rule.
constexpr double kIrGainDb = -18.0;
constexpr double kIrMaxNormDb = -48.0;
constexpr double kShortIrSeconds = 1.0;
// TONE3000 plugin presets store levels as 0..1; this is the dB at each end (0.5 = 0 dB).
constexpr double kT3kLevelRangeDb = 24.0;

double db_to_gain(double db) { return std::pow(10.0, db / 20.0); }
double gain_to_db(double g) { return g > 1e-9 ? 20.0 * std::log10(g) : -180.0; }

// ---------------------------------------------------------------------------
// Small DSP blocks

// RBJ cookbook biquad, transposed direct form II.
struct Biquad
{
  double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
  double z1 = 0, z2 = 0;

  void set_low_shelf(double fs, double f0, double gain_db, double q = 0.707)
  {
    const double A = std::pow(10.0, gain_db / 40.0);
    const double w = 2.0 * M_PI * f0 / fs;
    const double cw = std::cos(w), sw = std::sin(w);
    const double alpha = sw / (2.0 * q);
    const double sa = 2.0 * std::sqrt(A) * alpha;
    const double a0 = (A + 1) + (A - 1) * cw + sa;
    b0 = A * ((A + 1) - (A - 1) * cw + sa) / a0;
    b1 = 2 * A * ((A - 1) - (A + 1) * cw) / a0;
    b2 = A * ((A + 1) - (A - 1) * cw - sa) / a0;
    a1 = -2 * ((A - 1) + (A + 1) * cw) / a0;
    a2 = ((A + 1) + (A - 1) * cw - sa) / a0;
  }
  void set_high_shelf(double fs, double f0, double gain_db, double q = 0.707)
  {
    const double A = std::pow(10.0, gain_db / 40.0);
    const double w = 2.0 * M_PI * f0 / fs;
    const double cw = std::cos(w), sw = std::sin(w);
    const double alpha = sw / (2.0 * q);
    const double sa = 2.0 * std::sqrt(A) * alpha;
    const double a0 = (A + 1) - (A - 1) * cw + sa;
    b0 = A * ((A + 1) + (A - 1) * cw + sa) / a0;
    b1 = -2 * A * ((A - 1) + (A + 1) * cw) / a0;
    b2 = A * ((A + 1) + (A - 1) * cw - sa) / a0;
    a1 = 2 * ((A - 1) - (A + 1) * cw) / a0;
    a2 = ((A + 1) - (A - 1) * cw - sa) / a0;
  }
  void set_peak(double fs, double f0, double gain_db, double q)
  {
    const double A = std::pow(10.0, gain_db / 40.0);
    const double w = 2.0 * M_PI * f0 / fs;
    const double cw = std::cos(w), sw = std::sin(w);
    const double alpha = sw / (2.0 * q);
    const double a0 = 1 + alpha / A;
    b0 = (1 + alpha * A) / a0;
    b1 = -2 * cw / a0;
    b2 = (1 - alpha * A) / a0;
    a1 = -2 * cw / a0;
    a2 = (1 - alpha / A) / a0;
  }
  inline double tick(double x)
  {
    const double y = b0 * x + z1;
    z1 = b1 * x - a1 * y + z2;
    z2 = b2 * x - a2 * y;
    return y;
  }
  void reset() { z1 = z2 = 0; }
};

// Bass / mid / treble, each knob 0..10 with 5 flat.
struct ToneStack
{
  Biquad bass, mid, treble;
  double last[3] = {-1, -1, -1};

  // The TONE3000 plugin's voicing, so its presets sound the same here: bass +-20 dB shelf at
  // 150 Hz, mid +-15 dB peak at 425 Hz (wider when boosting), treble +-10 dB shelf at 1.8 kHz.
  void update(double fs, double b, double m, double t)
  {
    if (b != last[0])
      bass.set_low_shelf(fs, 150.0, (b - 5.0) * 4.0);
    if (m != last[1])
      mid.set_peak(fs, 425.0, (m - 5.0) * 3.0, m >= 5.0 ? 0.7 : 1.5);
    if (t != last[2])
      treble.set_high_shelf(fs, 1800.0, (t - 5.0) * 2.0);
    last[0] = b;
    last[1] = m;
    last[2] = t;
  }
  inline double tick(double x) { return treble.tick(mid.tick(bass.tick(x))); }
  void reset()
  {
    bass.reset();
    mid.reset();
    treble.reset();
  }
};

// Noise gate: the level is read before the amp (where hiss is quiet relative to the
// note) and the gain is applied after it, like a pedal in the amp's effects loop.
struct Gate
{
  double env = 0.0;        // squared-level follower
  double gain = 1.0;       // current linear gain
  double held = 0.0;       // seconds the level has been under the threshold
  double reduction_db = 0; // for the meter

  inline double trigger(double x, double fs, double threshold_db)
  {
    if (threshold_db <= -100.0)
    {
      gain = 1.0;
      reduction_db = 0.0;
      return 1.0;
    }
    const double att = std::exp(-1.0 / (0.001 * fs));
    const double rel = std::exp(-1.0 / (0.040 * fs));
    const double p = x * x;
    env = p > env ? att * env + (1 - att) * p : rel * env + (1 - rel) * p;
    const double level_db = 10.0 * std::log10(env + 1e-20);
    const bool open = level_db > threshold_db;
    if (open)
      held = 0.0;
    else
      held += 1.0 / fs;
    const double target = (open || held < 0.050) ? 1.0 : db_to_gain(-70.0);
    const double coef = target > gain ? std::exp(-1.0 / (0.0005 * fs)) : std::exp(-1.0 / (0.080 * fs));
    gain = coef * gain + (1 - coef) * target;
    return gain;
  }
};

// A DI recording decoded to engine-rate mono floats.
struct DiBuffer
{
  std::vector<float> samples;
  std::string name;
};

// One link of the signal chain.
struct Block
{
  enum Kind
  {
    Nam,
    Ir
  };
  Kind kind = Nam;
  std::shared_ptr<nam::DSP> dsp;
  std::string file, name, title, gear;
  std::string meta; // "key=value\n" lines from the file
  bool has_loudness = false;
  double loudness_db = 0.0;
  double ir_norm_db = 0.0;  // unit-energy scaling of an IR
  double ir_seconds = 0.0;

  // Written by the UI thread, read by the audio thread.
  std::atomic<double> params[NAMB_B_COUNT];
  std::atomic<bool> ir_long{false}; // a room or reverb IR: no cab pad

  // Audio thread: smoothed gains.
  double in_s = 1.0, wet_s = 1.0, out_s = 1.0, mix_s = 1.0;

  Block()
  {
    params[NAMB_B_ENABLED] = 1.0;
    params[NAMB_B_INPUT_DB] = 0.0;
    params[NAMB_B_OUTPUT_DB] = 0.0;
    params[NAMB_B_MIX] = 1.0;
    params[NAMB_B_NORMALIZE] = 1.0;
  }
  double p(int id) const { return params[id].load(std::memory_order_relaxed); }
  bool enabled() const { return p(NAMB_B_ENABLED) > 0.5; }
  // Gain on the processed signal only: loudness normalize for a capture, energy and cab pad for an IR.
  double wet_db() const
  {
    if (kind == Nam)
      return has_loudness && p(NAMB_B_NORMALIZE) > 0.5 ? kTargetLoudnessDb - loudness_db : 0.0;
    return ir_norm_db + (ir_long.load(std::memory_order_relaxed) ? 0.0 : kIrGainDb);
  }
  // Starts the smoothers at their targets, so a new block does not ramp in from unity.
  void prime()
  {
    in_s = db_to_gain(p(NAMB_B_INPUT_DB));
    wet_s = db_to_gain(wet_db());
    out_s = db_to_gain(p(NAMB_B_OUTPUT_DB));
    mix_s = std::clamp(p(NAMB_B_MIX), 0.0, 1.0);
  }
};

using BlockPtr = std::shared_ptr<Block>;

// What the audio thread runs: a fixed list, never edited in place.
struct Chain
{
  std::vector<BlockPtr> blocks;
};

// ---------------------------------------------------------------------------
// Hand-off of heavy objects from the UI thread to the audio thread.

template <class T>
struct Hot
{
  T* active = nullptr;                 // audio thread (or UI thread while stopped)
  T* pending = nullptr;                // written by UI before raising `flag`
  T* retired = nullptr;                // written by audio before lowering `flag`
  std::atomic<bool> flag{false};

  // Audio thread, at block start.
  inline void poll()
  {
    if (flag.load(std::memory_order_acquire))
    {
      retired = active;
      active = pending;
      pending = nullptr;
      flag.store(false, std::memory_order_release);
    }
  }
};

struct Engine
{
  ma_context context{};
  bool context_ok = false;
  ma_device device{};
  bool device_ok = false;
  bool running = false;
  bool output_only = false;
  int32_t last_in = -1, last_out = -1;

  std::vector<ma_device_info> inputs, outputs;

  Hot<Chain> chain;
  Hot<DiBuffer> di;

  // UI-thread copy of the chain; edits change it and then publish a new Chain.
  std::vector<BlockPtr> blocks;
  std::string preset_name;

  std::atomic<double> params[NAMB_P_COUNT];

  // Audio-thread state.
  Gate gate;
  ToneStack tone, tone_r;
  std::vector<double> buf_in, buf_amp, buf_l, buf_r, buf_gate;
  uint64_t di_pos = 0;
  double out_gain_smooth = 1.0, in_gain_smooth = 1.0;

  // Meters.
  std::atomic<double> m_in{-180}, m_out{-180}, m_gate{0}, m_cpu{0}, m_di{0};
  std::atomic<uint64_t> xruns{0};
  std::atomic<uint32_t> period{0};

  std::string error;

  Engine()
  {
    for (auto& p : params)
      p.store(0.0);
    params[NAMB_P_BASS] = 5.0;
    params[NAMB_P_MID] = 5.0;
    params[NAMB_P_TREBLE] = 5.0;
    params[NAMB_P_GATE_DB] = -100.0;
    params[NAMB_P_TONE_ON] = 1.0;
    buf_in.assign(kMaxBlock, 0.0);
    buf_amp.assign(kMaxBlock, 0.0);
    buf_gate.assign(kMaxBlock, 0.0);
    buf_l.assign(kMaxBlock, 0.0);
    buf_r.assign(kMaxBlock, 0.0);
  }

  double p(int id) const { return params[id].load(std::memory_order_relaxed); }

  // Runs one block over `cur` (mono, n samples), in place. A stereo IR that ends the chain
  // leaves its two channels in buf_l/buf_r and sets `stereo`; anywhere else it is summed.
  void run_block(Block& b, double* cur, int n, bool last, bool& stereo, double smooth)
  {
    const double in_t = db_to_gain(b.p(NAMB_B_INPUT_DB));
    const double wet_t = db_to_gain(b.wet_db());
    const double out_t = db_to_gain(b.p(NAMB_B_OUTPUT_DB));
    const double mix_t = std::clamp(b.p(NAMB_B_MIX), 0.0, 1.0);

    for (int i = 0; i < n; ++i)
    {
      b.in_s = smooth * b.in_s + (1 - smooth) * in_t;
      buf_amp[i] = cur[i] * b.in_s;
    }
    double* ins[1] = {buf_amp.data()};
    const bool two = b.dsp->NumOutputChannels() >= 2;
    if (two)
    {
      double* outs[2] = {buf_l.data(), buf_r.data()};
      b.dsp->process(ins, outs, n);
    }
    else
    {
      double* outs[1] = {buf_l.data()};
      b.dsp->process(ins, outs, n);
    }
    const bool keep_stereo = two && last;
    for (int i = 0; i < n; ++i)
    {
      b.wet_s = smooth * b.wet_s + (1 - smooth) * wet_t;
      b.out_s = smooth * b.out_s + (1 - smooth) * out_t;
      b.mix_s = smooth * b.mix_s + (1 - smooth) * mix_t;
      // out = (dry * (1 - mix) + wet * mix) * output gain, as in the TONE3000 plugin.
      const double dry = cur[i] * (1.0 - b.mix_s);
      const double wg = b.wet_s * b.mix_s;
      const double wl = buf_l[i] * wg;
      const double wr = two ? buf_r[i] * wg : wl;
      if (keep_stereo)
      {
        buf_l[i] = (dry + wl) * b.out_s;
        buf_r[i] = (dry + wr) * b.out_s;
      }
      else
      {
        cur[i] = (dry + (two ? 0.5 * (wl + wr) : wl)) * b.out_s;
      }
    }
    stereo = keep_stereo;
  }

  // Runs one chunk (n <= kMaxBlock) through the chain. `in` is mono; writes l/r.
  void process_chunk(const float* in_src, int in_stride, int n, float* out, int out_channels)
  {
    const double fs = kRate;
    const double in_target = db_to_gain(p(NAMB_P_INPUT_DB));
    const double out_target = db_to_gain(p(NAMB_P_OUTPUT_DB));
    const double gate_db = p(NAMB_P_GATE_DB);
    const bool bypass = p(NAMB_P_BYPASS) > 0.5;
    const bool tone_on = p(NAMB_P_TONE_ON) > 0.5;
    const bool use_di = p(NAMB_P_SOURCE) > 0.5 || in_src == nullptr;
    const double smooth = std::exp(-1.0 / (0.010 * fs));

    // Source.
    DiBuffer* d = di.active;
    for (int i = 0; i < n; ++i)
    {
      double x = 0.0;
      if (use_di)
      {
        if (d != nullptr && !d->samples.empty())
        {
          x = d->samples[di_pos];
          if (++di_pos >= d->samples.size())
            di_pos = 0;
        }
      }
      else
      {
        x = in_src[i * in_stride];
      }
      in_gain_smooth = smooth * in_gain_smooth + (1 - smooth) * in_target;
      buf_in[i] = x * in_gain_smooth;
    }
    if (d != nullptr && !d->samples.empty())
      m_di.store(double(di_pos) / double(d->samples.size()), std::memory_order_relaxed);

    // Input meter.
    double peak_in = 0.0;
    for (int i = 0; i < n; ++i)
      peak_in = std::max(peak_in, std::abs(buf_in[i]));

    // Gate detector, on the clean input.
    for (int i = 0; i < n; ++i)
      buf_gate[i] = gate.trigger(buf_in[i], fs, gate_db);
    gate.reduction_db = gain_to_db(gate.gain);

    // The gate gain goes after the last enabled NAM block (hiss comes from the amp); the EQ
    // runs on the chain's output.
    Chain* c = bypass ? nullptr : chain.active;
    int post = -1, last = -1;
    if (c != nullptr)
      for (int i = 0; i < int(c->blocks.size()); ++i)
        if (c->blocks[size_t(i)]->enabled())
        {
          last = i;
          if (c->blocks[size_t(i)]->kind == Block::Nam)
            post = i;
        }

    double* cur = buf_in.data();
    auto post_amp = [&] {
      for (int i = 0; i < n; ++i)
        cur[i] *= buf_gate[i];
    };
    if (post < 0)
      post_amp();

    bool stereo = false;
    if (c != nullptr)
      for (int i = 0; i < int(c->blocks.size()); ++i)
      {
        Block& b = *c->blocks[size_t(i)];
        if (!b.enabled())
          continue;
        run_block(b, cur, n, i == last, stereo, smooth);
        if (i == post)
          post_amp();
      }

    // EQ (a second set of filters runs the right side of a stereo IR).
    if (tone_on)
    {
      tone.update(fs, p(NAMB_P_BASS), p(NAMB_P_MID), p(NAMB_P_TREBLE));
      double* first = stereo ? buf_l.data() : cur;
      for (int i = 0; i < n; ++i)
        first[i] = tone.tick(first[i]);
      if (stereo)
      {
        tone_r.update(fs, p(NAMB_P_BASS), p(NAMB_P_MID), p(NAMB_P_TREBLE));
        for (int i = 0; i < n; ++i)
          buf_r[i] = tone_r.tick(buf_r[i]);
      }
    }

    // Output.
    const double* L = stereo ? buf_l.data() : cur;
    const double* R = stereo ? buf_r.data() : cur;
    double peak_out = 0.0;
    for (int i = 0; i < n; ++i)
    {
      out_gain_smooth = smooth * out_gain_smooth + (1 - smooth) * out_target;
      // Soft safety limit so a hot chain cannot hit the speakers at full scale.
      const double l = std::tanh(L[i] * out_gain_smooth);
      const double r = std::tanh(R[i] * out_gain_smooth);
      peak_out = std::max(peak_out, std::max(std::abs(l), std::abs(r)));
      if (out_channels == 1)
        out[i] = float(0.5 * (l + r));
      else
      {
        out[i * out_channels + 0] = float(l);
        out[i * out_channels + 1] = float(r);
        for (int ch = 2; ch < out_channels; ++ch)
          out[i * out_channels + ch] = 0.0f;
      }
    }

    // Peak meters fall at about 30 dB/s.
    const double fall = 30.0 * n / fs;
    m_in.store(std::max(gain_to_db(peak_in), m_in.load(std::memory_order_relaxed) - fall), std::memory_order_relaxed);
    m_out.store(std::max(gain_to_db(peak_out), m_out.load(std::memory_order_relaxed) - fall), std::memory_order_relaxed);
    m_gate.store(gate.reduction_db, std::memory_order_relaxed);
  }

  void render(const float* in, int in_channels, float* out, int out_channels, int frames)
  {
    chain.poll();
    di.poll();
    if (di.retired != nullptr || di_pos >= (di.active ? di.active->samples.size() : 0))
      di_pos = 0;

    const auto t0 = std::chrono::steady_clock::now();
    const int ch = std::min<int>(int(p(NAMB_P_IN_CHANNEL)), std::max(0, in_channels - 1));
    int done = 0;
    while (done < frames)
    {
      const int n = std::min(kMaxBlock, frames - done);
      const float* src = in ? in + size_t(done) * in_channels + ch : nullptr;
      process_chunk(src, in_channels, n, out + size_t(done) * out_channels, out_channels);
      done += n;
    }
    const double used = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const double budget = frames / kRate;
    const double load = budget > 0 ? 100.0 * used / budget : 0.0;
    if (load > 100.0)
      xruns.fetch_add(1, std::memory_order_relaxed);
    m_cpu.store(0.9 * m_cpu.load(std::memory_order_relaxed) + 0.1 * load, std::memory_order_relaxed);
    period.store(uint32_t(frames), std::memory_order_relaxed);
  }

  // UI thread: hand `next` to the audio thread and free whatever it replaced.
  template <class T>
  void publish(Hot<T>& slot, T* next)
  {
    if (!running)
    {
      delete slot.active;
      slot.active = next;
      return;
    }
    slot.pending = next;
    slot.flag.store(true, std::memory_order_release);
    for (int i = 0; i < 2000 && slot.flag.load(std::memory_order_acquire); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (slot.flag.load(std::memory_order_acquire))
    {
      // The device stopped calling us; take the device down and swap directly.
      ma_device_stop(&device);
      slot.flag.store(false);
      slot.retired = slot.active;
      slot.active = slot.pending;
      slot.pending = nullptr;
      ma_device_start(&device);
    }
    delete slot.retired;
    slot.retired = nullptr;
  }

  void reset_state()
  {
    gate = Gate{};
    tone.reset();
    tone_r.reset();
    di_pos = 0;
    in_gain_smooth = db_to_gain(p(NAMB_P_INPUT_DB));
    out_gain_smooth = db_to_gain(p(NAMB_P_OUTPUT_DB));
    for (auto& b : blocks)
      b->prime();
    xruns = 0;
  }

  // UI thread: hand the current block list to the audio thread.
  void publish_chain()
  {
    auto next = new Chain();
    next->blocks = blocks;
    publish(chain, next);
  }
};

Engine* g = nullptr;

void set_error(const std::string& msg)
{
  if (g)
    g->error = msg;
}

std::string to_string(const uint8_t* p, size_t n) { return std::string(reinterpret_cast<const char*>(p), n); }

uint64_t copy_out(const std::string& s, uint8_t* buf, size_t cap)
{
  if (buf != nullptr && cap > 0)
    std::memcpy(buf, s.data(), std::min(cap, s.size()));
  return s.size();
}

void enable_ftz()
{
#if defined(__aarch64__)
  uint64_t fpcr;
  __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
  fpcr |= (1ull << 24);
  __asm__ __volatile__("msr fpcr, %0" : : "r"(fpcr));
#endif
}

void data_callback(ma_device* dev, void* out, const void* in, ma_uint32 frames)
{
  thread_local bool ftz = false;
  if (!ftz)
  {
    enable_ftz();
    ftz = true;
  }
  Engine* e = static_cast<Engine*>(dev->pUserData);
  const int in_ch = in ? int(dev->capture.channels) : 0;
  e->render(static_cast<const float*>(in), in_ch, static_cast<float*>(out), int(dev->playback.channels), int(frames));
}

std::string json_str(const nlohmann::json& j, const char* key)
{
  if (!j.is_object() || !j.contains(key))
    return "";
  const auto& v = j[key];
  if (v.is_string())
    return v.get<std::string>();
  if (v.is_number_integer())
    return std::to_string(v.get<long long>());
  if (v.is_number())
  {
    char b[64];
    std::snprintf(b, sizeof b, "%.2f", v.get<double>());
    return b;
  }
  return "";
}

std::string clean(std::string s)
{
  for (auto& c : s)
    if (c == '\n' || c == '\r' || c == '=')
      c = ' ';
  return s;
}

std::string base_name(const std::string& path)
{
  const auto slash = path.find_last_of('/');
  std::string b = slash == std::string::npos ? path : path.substr(slash + 1);
  const auto dot = b.find_last_of('.');
  return dot == std::string::npos ? b : b.substr(0, dot);
}

std::unique_ptr<nam::DSP> load_dsp(const std::string& path, nam::dspData& data)
{
  auto dsp = nam::get_dsp(std::filesystem::path(path), data);
  if (!dsp)
    throw std::runtime_error("the file did not produce a model");
  dsp->Reset(kRate, kMaxBlock); // allocates and prewarms, here on the UI thread
  return dsp;
}

std::unique_ptr<DiBuffer> decode_mono(const std::string& path)
{
  ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 1, ma_uint32(kRate));
  ma_decoder dec;
  if (ma_decoder_init_file(path.c_str(), &cfg, &dec) != MA_SUCCESS)
    throw std::runtime_error("could not decode the audio file (WAV, FLAC or MP3)");
  auto out = std::make_unique<DiBuffer>();
  std::vector<float> chunk(16384);
  for (;;)
  {
    ma_uint64 got = 0;
    if (ma_decoder_read_pcm_frames(&dec, chunk.data(), chunk.size(), &got) != MA_SUCCESS || got == 0)
    {
      out->samples.insert(out->samples.end(), chunk.begin(), chunk.begin() + got);
      break;
    }
    out->samples.insert(out->samples.end(), chunk.begin(), chunk.begin() + got);
    if (out->samples.size() > size_t(kRate) * 60 * 20)
      break; // twenty minutes is plenty for a loop
  }
  ma_decoder_uninit(&dec);
  if (out->samples.empty())
    throw std::runtime_error("the audio file is empty");
  out->name = base_name(path);
  return out;
}

bool scan_devices()
{
  if (!g->context_ok)
    return false;
  ma_device_info* play = nullptr;
  ma_device_info* cap = nullptr;
  ma_uint32 np = 0, nc = 0;
  if (ma_context_get_devices(&g->context, &play, &np, &cap, &nc) != MA_SUCCESS)
  {
    set_error("could not list audio devices");
    return false;
  }
  g->outputs.assign(play, play + np);
  g->inputs.assign(cap, cap + nc);
  return true;
}


std::string lower(std::string s)
{
  for (auto& c : s)
    c = char(std::tolower((unsigned char)c));
  return s;
}

bool ends_with(const std::string& s, const std::string& tail)
{
  return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

std::string home_dir()
{
  const char* h = std::getenv("HOME");
  return h ? h : "/tmp";
}

// Loads a .nam capture or a .wav IR into a ready block.
BlockPtr make_block(const std::string& file)
{
  auto b = std::make_shared<Block>();
  std::error_code ec;
  const auto abs = std::filesystem::absolute(file, ec);
  b->file = ec ? file : abs.lexically_normal().string();
  b->kind = ends_with(lower(file), ".wav") ? Block::Ir : Block::Nam;
  nam::dspData data;
  b->dsp = std::shared_ptr<nam::DSP>(load_dsp(file, data).release());
  if (b->dsp->NumInputChannels() != 1)
    throw std::runtime_error("the file must take one input channel");
  if (b->kind == Block::Nam && b->dsp->NumOutputChannels() != 1)
    throw std::runtime_error("only mono (1 in, 1 out) NAM captures are supported");

  std::string& info = b->meta;
  auto add = [&](const char* k, const std::string& v) {
    if (!v.empty())
      info += std::string(k) + "=" + clean(v) + "\n";
  };
  if (b->kind == Block::Nam)
  {
    const auto& md = data.metadata;
    b->name = json_str(md, "name");
    add("architecture", data.architecture);
    add("version", data.version);
    add("modeled_by", json_str(md, "modeled_by"));
    add("gear_type", json_str(md, "gear_type"));
    add("gear_make", json_str(md, "gear_make"));
    add("gear_model", json_str(md, "gear_model"));
    add("tone_type", json_str(md, "tone_type"));
    if (data.expected_sample_rate > 0)
      add("sample_rate", std::to_string(int(data.expected_sample_rate)));
    b->has_loudness = b->dsp->HasLoudness();
    b->loudness_db = b->has_loudness ? b->dsp->GetLoudness() : 0.0;
    if (b->has_loudness)
    {
      char buf[32];
      std::snprintf(buf, sizeof buf, "%.1f", b->loudness_db);
      add("loudness_db", buf);
    }
  }
  else
  {
    double rate = kRate;
    int channels = 1;
    const std::vector<float> w = nam::detail::load_wav_ir(std::filesystem::path(file), rate, channels);
    double energy = 0.0;
    for (float x : w)
      energy += double(x) * double(x);
    energy *= rate / kRate; // the same IR at 48 kHz has proportionally more taps
    b->ir_norm_db = energy > 0.0 ? std::clamp(gain_to_db(1.0 / std::sqrt(energy)), kIrMaxNormDb, 0.0) : 0.0;
    b->ir_seconds = rate > 0 && channels > 0 ? double(w.size()) / double(channels) / rate : 0.0;
    b->ir_long = b->ir_seconds > kShortIrSeconds;
    add("channels", std::to_string(b->dsp->NumOutputChannels()));
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.2f", b->ir_seconds);
    add("seconds", buf);
  }
  if (b->name.empty())
    b->name = base_name(file);
  b->prime();
  return b;
}

// A TONE3000 "cab" tone is a cabinet whatever its length; a "space" tone is a room or reverb.
void set_ir_length(Block& b)
{
  if (b.kind != Block::Ir)
    return;
  if (b.gear == "cab")
    b.ir_long = false;
  else if (b.gear == "space")
    b.ir_long = true;
  else
    b.ir_long = b.ir_seconds > kShortIrSeconds;
}

std::string block_info(const Block& b)
{
  std::string s;
  s += std::string("kind=") + (b.kind == Block::Ir ? "ir" : "nam") + "\n";
  s += "name=" + clean(b.name) + "\n";
  if (!b.title.empty())
    s += "title=" + clean(b.title) + "\n";
  if (!b.gear.empty())
    s += "gear=" + clean(b.gear) + "\n";
  s += "file=" + clean(b.file) + "\n";
  return s + b.meta;
}

// ---------------------------------------------------------------------------
// TONE3000 plugin presets: JUCE ValueTrees in binary form.

struct VVar
{
  int type = 0; // JUCE var markers: 1 int, 2 true, 3 false, 4 double, 5 string, 6 int64, 8 binary
  double num = 0.0;
  std::string str; // string or binary payload
};

struct VTree
{
  std::string type;
  std::vector<std::pair<std::string, VVar>> props;
  std::vector<VTree> kids;

  const VVar* prop(const std::string& k) const
  {
    for (auto& p : props)
      if (p.first == k)
        return &p.second;
    return nullptr;
  }
  double num(const std::string& k, double def) const
  {
    const VVar* v = prop(k);
    if (!v)
      return def;
    if (v->type == 2)
      return 1.0;
    if (v->type == 3)
      return 0.0;
    return (v->type == 1 || v->type == 4 || v->type == 6) ? v->num : def;
  }
  std::string text(const std::string& k) const
  {
    const VVar* v = prop(k);
    return v && (v->type == 5 || v->type == 8) ? v->str : "";
  }
  const VTree* child(const std::string& t) const
  {
    for (auto& c : kids)
      if (c.type == t)
        return &c;
    return nullptr;
  }
};

struct VReader
{
  const uint8_t* p;
  size_t n, at = 0;
  void need(size_t k)
  {
    if (at + k > n)
      throw std::runtime_error("the preset file is truncated");
  }
  uint8_t byte()
  {
    need(1);
    return p[at++];
  }
  int64_t cint()
  {
    const uint8_t head = byte();
    const int count = head & 0x7f;
    if (count > 8)
      throw std::runtime_error("the preset file is malformed");
    need(size_t(count));
    uint64_t v = 0;
    for (int i = 0; i < count; ++i)
      v |= uint64_t(p[at + size_t(i)]) << (8 * i);
    at += size_t(count);
    return (head & 0x80) ? -int64_t(v) : int64_t(v);
  }
  std::string cstr()
  {
    const size_t start = at;
    while (true)
    {
      need(1);
      if (p[at++] == 0)
        break;
    }
    return std::string(reinterpret_cast<const char*>(p + start), at - start - 1);
  }
  VVar var(size_t size)
  {
    need(size);
    VVar v;
    if (size == 0)
      return v;
    const uint8_t* d = p + at;
    v.type = d[0];
    auto le = [&](int bytes) {
      uint64_t x = 0;
      for (int i = 0; i < bytes && size_t(1 + i) < size; ++i)
        x |= uint64_t(d[1 + i]) << (8 * i);
      return x;
    };
    switch (v.type)
    {
      case 1: v.num = double(int32_t(uint32_t(le(4)))); break;
      case 4:
      {
        uint64_t bits = le(8);
        std::memcpy(&v.num, &bits, 8);
        break;
      }
      case 5:
      {
        size_t len = size - 1;
        while (len > 0 && d[len] == 0)
          --len; // drop the terminator
        v.str.assign(reinterpret_cast<const char*>(d + 1), len);
        break;
      }
      case 6: v.num = double(int64_t(le(8))); break;
      case 8: v.str.assign(reinterpret_cast<const char*>(d + 1), size - 1); break;
      default: break;
    }
    at += size;
    return v;
  }
  VTree tree(int depth = 0)
  {
    if (depth > 64)
      throw std::runtime_error("the preset file is nested too deeply");
    VTree t;
    t.type = cstr();
    const int64_t np = cint();
    if (np < 0 || np > 100000)
      throw std::runtime_error("the preset file is malformed");
    for (int64_t i = 0; i < np; ++i)
    {
      std::string k = cstr();
      const int64_t size = cint();
      if (size < 0)
        throw std::runtime_error("the preset file is malformed");
      t.props.emplace_back(std::move(k), var(size_t(size)));
    }
    const int64_t nk = cint();
    if (nk < 0 || nk > 100000)
      throw std::runtime_error("the preset file is malformed");
    for (int64_t i = 0; i < nk; ++i)
      t.kids.push_back(tree(depth + 1));
    return t;
  }
};

std::string read_file(const std::string& path)
{
  std::ifstream f(path, std::ios::binary);
  if (!f)
    throw std::runtime_error("could not open " + path);
  return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// TONE3000 stores block and master levels as 0..1 with 0.5 at 0 dB.
double t3k_level_db(double norm) { return (std::clamp(norm, 0.0, 1.0) - 0.5) * 2.0 * kT3kLevelRangeDb; }

std::string safe_name(std::string s)
{
  for (auto& c : s)
    if (c == '/' || c == ':' || c == '\\' || c == '\0' || c == '\n' || c == '\r')
      c = '-';
  if (s.size() > 80)
    s.resize(80);
  return s.empty() ? "Untitled" : s;
}

struct PresetBlock
{
  std::string file, title, gear;
  double enabled = 1, in_db = 0, out_db = 0, mix = 1, normalize = 1;
};

struct Preset
{
  std::string name;
  std::vector<PresetBlock> blocks;
  std::vector<std::pair<int, double>> params;
};

Preset parse_t3k_preset(const std::string& path)
{
  const std::string bytes = read_file(path);
  const auto* d = reinterpret_cast<const uint8_t*>(bytes.data());
  if (bytes.size() < 8 || std::memcmp(d, "T3KH", 4) != 0)
    throw std::runtime_error("not a TONE3000 preset (no T3KH header)");
  const uint32_t header_len = uint32_t(d[4]) | uint32_t(d[5]) << 8 | uint32_t(d[6]) << 16 | uint32_t(d[7]) << 24;
  VReader r{d, bytes.size(), size_t(8) + header_len};
  const VTree root = r.tree();
  if (root.type != "T3KPreset")
    throw std::runtime_error("unexpected TONE3000 preset contents (" + root.type + ")");

  Preset out;
  out.name = root.text("name");
  if (out.name.empty())
    out.name = base_name(path);
  const std::string dir = home_dir() + "/Music/NAM Blood/Imported/" + safe_name(out.name);
  std::filesystem::create_directories(dir);

  const VTree* snap = root.child("ChainSnapshot");
  const VTree* list = snap ? snap->child("ChainBlocks") : nullptr;
  if (list)
    for (const VTree& b : list->kids)
    {
      const std::string type = b.text("type");
      if (type != "nam" && type != "ir")
        continue; // empty insert slot
      const double model_id = b.num("activeModelId", -1);
      const VTree* cache = b.child("ModelCache");
      const VTree* model = nullptr;
      if (cache)
        for (const VTree& m : cache->kids)
          if (m.num("modelId", -2) == model_id || model == nullptr)
            model = &m;
      if (!model || model->text("data").empty())
        continue; // TONE3000 would download it; we only take what travels in the file
      std::string blob = model->prop("data")->str;
      const bool wav = blob.size() > 12 && blob.compare(0, 4, "RIFF") == 0;
      if (wav)
      {
        // Some IRs end on an odd-sized chunk without its pad byte, or carry a stale RIFF size.
        // Lenient readers shrug; NAM's checks bounds, so make the header honest.
        const auto* h = reinterpret_cast<const uint8_t*>(blob.data());
        const uint64_t riff_end = uint64_t(h[4] | h[5] << 8 | h[6] << 16 | uint32_t(h[7]) << 24) + 8;
        if (riff_end == blob.size() + 1)
          blob.push_back('\0');
        else if (riff_end != blob.size())
        {
          const uint32_t fixed = uint32_t(blob.size() - 8);
          for (int i = 0; i < 4; ++i)
            blob[size_t(4 + i)] = char((fixed >> (8 * i)) & 0xff);
        }
      }

      PresetBlock pb;
      try
      {
        const auto j = nlohmann::json::parse(b.text("toneJson"));
        pb.title = json_str(j, "title");
        pb.gear = json_str(j, "gear");
      }
      catch (...)
      {
      }
      const std::string stem = safe_name((pb.title.empty() ? type : pb.title) + " " + std::to_string((long long)model_id));
      pb.file = dir + "/" + stem + (wav ? ".wav" : ".nam");
      std::ofstream f(pb.file, std::ios::binary | std::ios::trunc);
      f.write(blob.data(), std::streamsize(blob.size()));
      if (!f)
        throw std::runtime_error("could not write " + pb.file);
      pb.enabled = b.num("enabled", 1);
      pb.normalize = b.num("normalize", 1);
      pb.in_db = t3k_level_db(b.num("inputGain", 0.5));
      pb.out_db = t3k_level_db(b.num("outputGain", 0.5));
      pb.mix = b.num("mix", 1);
      out.blocks.push_back(pb);
      if (out.blocks.size() == NAMB_MAX_BLOCKS)
        break;
    }

  if (const VTree* params = root.child("Params"))
  {
    double gate_on = 0, gate_db = -100;
    for (const VTree& p : params->kids)
    {
      const std::string id = p.text("id");
      const double v = p.num("value", 0);
      if (id == "toneBass") out.params.push_back({NAMB_P_BASS, v});
      else if (id == "toneMid") out.params.push_back({NAMB_P_MID, v});
      else if (id == "toneTreble") out.params.push_back({NAMB_P_TREBLE, v});
      else if (id == "toneEqEnabled") out.params.push_back({NAMB_P_TONE_ON, v});
      else if (id == "inputLevel") out.params.push_back({NAMB_P_INPUT_DB, t3k_level_db(v)});
      else if (id == "outputLevel") out.params.push_back({NAMB_P_OUTPUT_DB, t3k_level_db(v)});
      else if (id == "gateEnabled") gate_on = v;
      else if (id == "gateThreshold") gate_db = v;
    }
    out.params.push_back({NAMB_P_GATE_DB, gate_on > 0.5 ? std::max(gate_db, -99.0) : -100.0});
  }
  return out;
}

const struct
{
  const char* key;
  int id;
} kPresetParams[] = {
  {"input_db", NAMB_P_INPUT_DB}, {"output_db", NAMB_P_OUTPUT_DB}, {"gate_db", NAMB_P_GATE_DB},
  {"bass", NAMB_P_BASS},         {"mid", NAMB_P_MID},             {"treble", NAMB_P_TREBLE},
  {"tone_on", NAMB_P_TONE_ON},   {"bypass", NAMB_P_BYPASS},
};

const struct
{
  const char* key;
  int id;
} kBlockParams[] = {
  {"enabled", NAMB_B_ENABLED}, {"input_db", NAMB_B_INPUT_DB}, {"output_db", NAMB_B_OUTPUT_DB},
  {"mix", NAMB_B_MIX},         {"normalize", NAMB_B_NORMALIZE},
};

Preset parse_json_preset(const std::string& path)
{
  const auto j = nlohmann::json::parse(read_file(path));
  if (!j.is_object() || j.value("format", "") != "namblood-preset")
    throw std::runtime_error("not a NAM Blood preset");
  Preset out;
  out.name = j.value("name", base_name(path));
  if (j.contains("params") && j["params"].is_object())
    for (const auto& kp : kPresetParams)
      if (j["params"].contains(kp.key) && j["params"][kp.key].is_number())
        out.params.push_back({kp.id, j["params"][kp.key].get<double>()});
  if (j.contains("blocks") && j["blocks"].is_array())
    for (const auto& jb : j["blocks"])
    {
      PresetBlock pb;
      pb.file = jb.value("file", "");
      pb.title = jb.value("title", "");
      pb.gear = jb.value("gear", "");
      pb.enabled = jb.value("enabled", 1.0);
      pb.in_db = jb.value("input_db", 0.0);
      pb.out_db = jb.value("output_db", 0.0);
      pb.mix = jb.value("mix", 1.0);
      pb.normalize = jb.value("normalize", 1.0);
      if (!pb.file.empty() && out.blocks.size() < NAMB_MAX_BLOCKS)
        out.blocks.push_back(pb);
    }
  return out;
}

void find_presets(const std::string& dir, std::vector<std::pair<std::string, std::string>>& out)
{
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec))
    return;
  for (auto it = std::filesystem::recursive_directory_iterator(dir, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
    if (it->is_regular_file(ec) && lower(it->path().extension().string()) == ".t3kpreset")
      out.push_back({it->path().stem().string(), it->path().string()});
}

} // namespace

// ---------------------------------------------------------------------------
// C ABI

extern "C" {

int32_t namb_init(void)
{
  if (g != nullptr)
    return 0;
  g = new Engine();
  g->context_ok = ma_context_init(nullptr, 0, nullptr, &g->context) == MA_SUCCESS;
  if (!g->context_ok)
  {
    set_error("could not open the audio system");
    return -1;
  }
  scan_devices();
  return 0;
}

void namb_shutdown(void)
{
  if (g == nullptr)
    return;
  namb_audio_stop();
  if (g->context_ok)
    ma_context_uninit(&g->context);
  delete g->chain.active;
  delete g->di.active;
  delete g;
  g = nullptr;
}

uint64_t namb_last_error(uint8_t* buf, size_t cap) { return g ? copy_out(g->error, buf, cap) : 0; }

int32_t namb_chain_count(void) { return g ? int32_t(g->blocks.size()) : 0; }

int32_t namb_chain_insert(int32_t index, const uint8_t* path, size_t len)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  if (g->blocks.size() >= NAMB_MAX_BLOCKS)
  {
    set_error("The chain is full: remove a block first.");
    return -1;
  }
  try
  {
    BlockPtr b = make_block(to_string(path, len));
    const size_t at = (index < 0 || size_t(index) > g->blocks.size()) ? g->blocks.size() : size_t(index);
    g->blocks.insert(g->blocks.begin() + long(at), b);
    g->publish_chain();
    return int32_t(at);
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not load: ") + ex.what());
    return -1;
  }
}

int32_t namb_chain_replace(int32_t index, const uint8_t* path, size_t len)
{
  if (!g || index < 0 || size_t(index) >= g->blocks.size())
  {
    set_error("No such block.");
    return -1;
  }
  try
  {
    BlockPtr b = make_block(to_string(path, len));
    const Block& old = *g->blocks[size_t(index)];
    for (int i = 0; i < NAMB_B_COUNT; ++i)
      b->params[i] = old.p(i);
    b->prime();
    g->blocks[size_t(index)] = b;
    g->publish_chain();
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not load: ") + ex.what());
    return -1;
  }
}

void namb_chain_remove(int32_t index)
{
  if (!g || index < 0 || size_t(index) >= g->blocks.size())
    return;
  g->blocks.erase(g->blocks.begin() + index);
  g->publish_chain();
}

int32_t namb_chain_move(int32_t from, int32_t to)
{
  if (!g || from < 0 || to < 0 || size_t(from) >= g->blocks.size() || size_t(to) >= g->blocks.size())
    return -1;
  BlockPtr b = g->blocks[size_t(from)];
  g->blocks.erase(g->blocks.begin() + from);
  g->blocks.insert(g->blocks.begin() + to, b);
  g->publish_chain();
  return 0;
}

void namb_chain_clear(void)
{
  if (!g)
    return;
  g->blocks.clear();
  g->publish_chain();
}

void namb_block_set(int32_t index, int32_t param, double value)
{
  if (!g || index < 0 || size_t(index) >= g->blocks.size() || param < 0 || param >= NAMB_B_COUNT || !std::isfinite(value))
    return;
  g->blocks[size_t(index)]->params[param].store(value, std::memory_order_relaxed);
}

double namb_block_get(int32_t index, int32_t param)
{
  if (!g || index < 0 || size_t(index) >= g->blocks.size() || param < 0 || param >= NAMB_B_COUNT)
    return 0.0;
  return g->blocks[size_t(index)]->p(param);
}

void namb_block_label(int32_t index, const uint8_t* title, size_t title_len, const uint8_t* gear, size_t gear_len)
{
  if (!g || index < 0 || size_t(index) >= g->blocks.size())
    return;
  Block& b = *g->blocks[size_t(index)];
  b.title = to_string(title, title_len);
  b.gear = to_string(gear, gear_len);
  set_ir_length(b);
}

uint64_t namb_block_info(int32_t index, uint8_t* buf, size_t cap)
{
  if (!g || index < 0 || size_t(index) >= g->blocks.size())
    return 0;
  return copy_out(block_info(*g->blocks[size_t(index)]), buf, cap);
}

int32_t namb_preset_save(const uint8_t* path, size_t len, const uint8_t* name, size_t name_len)
{
  if (!g)
    return -1;
  try
  {
    nlohmann::json j;
    j["format"] = "namblood-preset";
    j["version"] = 1;
    j["name"] = to_string(name, name_len);
    for (const auto& kp : kPresetParams)
      j["params"][kp.key] = g->p(kp.id);
    j["blocks"] = nlohmann::json::array();
    for (const auto& b : g->blocks)
    {
      nlohmann::json jb;
      jb["file"] = b->file;
      jb["kind"] = b->kind == Block::Ir ? "ir" : "nam";
      jb["title"] = b->title;
      jb["gear"] = b->gear;
      for (const auto& kp : kBlockParams)
        jb[kp.key] = b->p(kp.id);
      j["blocks"].push_back(jb);
    }
    const std::string out = to_string(path, len);
    std::ofstream f(out, std::ios::trunc);
    f << j.dump(2) << "\n";
    if (!f)
      throw std::runtime_error("could not write " + out);
    g->preset_name = to_string(name, name_len);
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not save the preset: ") + ex.what());
    return -1;
  }
}

int32_t namb_preset_load(const uint8_t* path, size_t len)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  const std::string file = to_string(path, len);
  try
  {
    const bool t3k = ends_with(lower(file), ".t3kpreset") || read_file(file).compare(0, 4, "T3KH") == 0;
    const Preset pr = t3k ? parse_t3k_preset(file) : parse_json_preset(file);
    std::vector<BlockPtr> next;
    for (const auto& pb : pr.blocks)
    {
      BlockPtr b;
      try
      {
        b = make_block(pb.file);
      }
      catch (const std::exception& ex)
      {
        throw std::runtime_error(base_name(pb.file) + ": " + ex.what());
      }
      b->title = pb.title;
      b->gear = pb.gear;
      set_ir_length(*b);
      b->params[NAMB_B_ENABLED] = pb.enabled;
      b->params[NAMB_B_INPUT_DB] = std::clamp(pb.in_db, -24.0, 24.0);
      b->params[NAMB_B_OUTPUT_DB] = std::clamp(pb.out_db, -24.0, 24.0);
      b->params[NAMB_B_MIX] = std::clamp(pb.mix, 0.0, 1.0);
      b->params[NAMB_B_NORMALIZE] = pb.normalize;
      b->prime();
      next.push_back(b);
    }
    for (const auto& [id, v] : pr.params)
      if (std::isfinite(v))
        g->params[id].store(v, std::memory_order_relaxed);
    g->blocks = std::move(next);
    g->publish_chain();
    g->preset_name = pr.name;
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not load the preset: ") + ex.what());
    return -1;
  }
}

uint64_t namb_preset_name(uint8_t* buf, size_t cap) { return g ? copy_out(g->preset_name, buf, cap) : 0; }

uint64_t namb_t3k_presets(uint8_t* buf, size_t cap)
{
  std::vector<std::pair<std::string, std::string>> found;
  find_presets("/Library/Application Support/TONE3000/Presets", found);
  find_presets(home_dir() + "/Library/Application Support/TONE3000/Presets", found);
  std::sort(found.begin(), found.end());
  std::string s;
  for (const auto& [name, path] : found)
    s += clean(name) + "\t" + path + "\n";
  return copy_out(s, buf, cap);
}

int32_t namb_load_di(const uint8_t* path, size_t len)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  try
  {
    auto buf = decode_mono(to_string(path, len));
    g->publish(g->di, buf.release());
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not load DI: ") + ex.what());
    return -1;
  }
}

int32_t namb_has_di(void) { return g && g->di.active ? 1 : 0; }

int32_t namb_refresh_devices(void)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  return scan_devices() ? 0 : -1;
}

int32_t namb_device_count(int32_t capture)
{
  if (!g)
    return 0;
  return int32_t(capture ? g->inputs.size() : g->outputs.size());
}

uint64_t namb_device_name(int32_t capture, int32_t index, uint8_t* buf, size_t cap)
{
  if (!g)
    return 0;
  const auto& list = capture ? g->inputs : g->outputs;
  if (index < 0 || size_t(index) >= list.size())
    return 0;
  return copy_out(list[size_t(index)].name, buf, cap);
}

int32_t namb_audio_start(int32_t in_index, int32_t out_index)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  namb_audio_stop();
  g->last_in = in_index;
  g->last_out = out_index;

  auto make = [&](ma_device_type type) {
    ma_device_config cfg = ma_device_config_init(type);
    cfg.sampleRate = ma_uint32(kRate);
    cfg.periodSizeInFrames = 128;
    cfg.performanceProfile = ma_performance_profile_low_latency;
    cfg.dataCallback = data_callback;
    cfg.pUserData = g;
    cfg.playback.format = ma_format_f32;
    cfg.playback.channels = 2;
    cfg.capture.format = ma_format_f32;
    cfg.capture.channels = 2;
    if (out_index >= 0 && size_t(out_index) < g->outputs.size())
      cfg.playback.pDeviceID = &g->outputs[size_t(out_index)].id;
    if (in_index >= 0 && size_t(in_index) < g->inputs.size())
      cfg.capture.pDeviceID = &g->inputs[size_t(in_index)].id;
    return cfg;
  };

  g->reset_state();
  ma_device_config cfg = make(ma_device_type_duplex);
  g->output_only = false;
  if (ma_device_init(&g->context, &cfg, &g->device) != MA_SUCCESS)
  {
    // No usable input (or no permission): play the DI loop only.
    cfg = make(ma_device_type_playback);
    if (ma_device_init(&g->context, &cfg, &g->device) != MA_SUCCESS)
    {
      set_error("Could not open the audio device");
      return -1;
    }
    g->output_only = true;
  }
  g->device_ok = true;
  g->running = true;
  if (ma_device_start(&g->device) != MA_SUCCESS)
  {
    g->running = false;
    ma_device_uninit(&g->device);
    g->device_ok = false;
    set_error("Could not start the audio device");
    return -1;
  }
  return 0;
}

void namb_audio_stop(void)
{
  if (!g || !g->device_ok)
    return;
  ma_device_uninit(&g->device); // stops and waits for the callback to finish
  g->device_ok = false;
  g->running = false;
  // Nothing is in flight now: settle any hand-off the callback did not pick up.
  g->chain.poll();
  g->di.poll();
  delete g->chain.retired;
  delete g->di.retired;
  g->chain.retired = nullptr;
  g->di.retired = nullptr;
  g->m_in = -180;
  g->m_out = -180;
  g->m_gate = 0;
  g->m_cpu = 0;
}

int32_t namb_audio_running(void) { return g && g->running ? 1 : 0; }
int32_t namb_audio_output_only(void) { return g && g->running && g->output_only ? 1 : 0; }

void namb_set_param(int32_t id, double value)
{
  if (namb_init() != 0 && g == nullptr)
    return;
  if (id >= 0 && id < NAMB_P_COUNT && std::isfinite(value))
    g->params[id].store(value, std::memory_order_relaxed);
}

double namb_get_param(int32_t id)
{
  if (!g || id < 0 || id >= NAMB_P_COUNT)
    return 0.0;
  return g->params[id].load(std::memory_order_relaxed);
}

double namb_meter(int32_t id)
{
  if (!g)
    return 0.0;
  switch (id)
  {
    case NAMB_M_IN_DB: return g->m_in.load();
    case NAMB_M_OUT_DB: return g->m_out.load();
    case NAMB_M_GATE_DB: return g->m_gate.load();
    case NAMB_M_CPU: return g->m_cpu.load();
    case NAMB_M_RATE: return g->running ? kRate : 0.0;
    case NAMB_M_BLOCK: return g->running ? double(g->period.load()) : 0.0;
    case NAMB_M_DI_POS: return g->m_di.load();
    case NAMB_M_XRUNS: return double(g->xruns.load());
    default: return 0.0;
  }
}

int32_t namb_render_file(const uint8_t* in_path, size_t in_len, const uint8_t* out_path, size_t out_len)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  const bool was_running = g->running;
  if (was_running)
    namb_audio_stop();
  int32_t rc = 0;
  try
  {
    auto src = decode_mono(to_string(in_path, in_len));
    const std::string out = to_string(out_path, out_len);
    ma_encoder_config ecfg = ma_encoder_config_init(ma_encoding_format_wav, ma_format_f32, 2, ma_uint32(kRate));
    ma_encoder enc;
    if (ma_encoder_init_file(out.c_str(), &ecfg, &enc) != MA_SUCCESS)
      throw std::runtime_error("could not create the output file");

    // Run with live settings but the file as the source.
    const double saved_source = g->p(NAMB_P_SOURCE);
    g->params[NAMB_P_SOURCE] = 0.0;
    g->reset_state();
    std::vector<float> outbuf(size_t(kMaxBlock) * 2);
    size_t pos = 0;
    while (pos < src->samples.size())
    {
      const int n = int(std::min<size_t>(kMaxBlock, src->samples.size() - pos));
      g->process_chunk(src->samples.data() + pos, 1, n, outbuf.data(), 2);
      ma_encoder_write_pcm_frames(&enc, outbuf.data(), ma_uint64(n), nullptr);
      pos += size_t(n);
    }
    ma_encoder_uninit(&enc);
    g->params[NAMB_P_SOURCE] = saved_source;
    g->reset_state();
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not render: ") + ex.what());
    rc = -1;
  }
  if (was_running)
    namb_audio_start(g->last_in, g->last_out);
  return rc;
}

} // extern "C"
