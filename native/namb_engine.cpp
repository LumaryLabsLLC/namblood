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

#include <condition_variable>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <memory>
#include <string>
#include <mutex>
#include <thread>
#include <vector>

#include "NAM/dsp.h"
#include "NAM/get_dsp.h"
#include "NAM/wav.h"
#include "json.hpp"

#include "../third_party/miniaudio/miniaudio.h"
#include "namb_circuit.h"
#include "namb_drums.h"
#include "namb_synth.h"
#include "namb_logo.h"
#include "namb_metro.h"
#include "namb_midi.h"
#include "namb_paths.h"
#include "namb_pedals.h"
#include "namb_scope.h"
#include "namb_tuner.h"

#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#endif
#if defined(__APPLE__)
#include <CoreAudio/CoreAudio.h>
#include <CoreMIDI/CoreMIDI.h>
#elif defined(__linux__)
#include <alsa/asoundlib.h>
#elif defined(_WIN32)
#include <windows.h>
#include <mmsystem.h>
#endif

#ifdef _WIN32
#include "NAM/container.h"
#include "NAM/convnet.h"
#include "NAM/linear.h"
#include "NAM/lstm.h"
#include "NAM/sequential.h"
#include "NAM/wavenet/model.h"
// A Windows static library brings in only the objects something refers to, and NAM's model
// types register themselves from their own objects: these references keep every one.
[[maybe_unused]] __attribute__((used)) static const void* const kKeepNamModels[] = {
  reinterpret_cast<const void*>(&nam::linear::create_config),    reinterpret_cast<const void*>(&nam::lstm::create_config),
  reinterpret_cast<const void*>(&nam::convnet::create_config),   reinterpret_cast<const void*>(&nam::wavenet::create_config),
  reinterpret_cast<const void*>(&nam::container::create_config), reinterpret_cast<const void*>(&nam::sequential::create_config),
};
#endif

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
  void set_lowpass(double fs, double f0, double q = 0.7071)
  {
    const double w = 2.0 * M_PI * f0 / fs;
    const double cw = std::cos(w), alpha = std::sin(w) / (2.0 * q), a0 = 1 + alpha;
    b0 = (1 - cw) / 2 / a0;
    b1 = (1 - cw) / a0;
    b2 = b0;
    a1 = -2 * cw / a0;
    a2 = (1 - alpha) / a0;
  }
  void set_highpass(double fs, double f0, double q = 0.7071)
  {
    const double w = 2.0 * M_PI * f0 / fs;
    const double cw = std::cos(w), alpha = std::sin(w) / (2.0 * q), a0 = 1 + alpha;
    b0 = (1 + cw) / 2 / a0;
    b1 = -(1 + cw) / a0;
    b2 = b0;
    a1 = -2 * cw / a0;
    a2 = (1 - alpha) / a0;
  }
  void set_notch(double fs, double f0, double q)
  {
    const double w = 2.0 * M_PI * f0 / fs;
    const double cw = std::cos(w), alpha = std::sin(w) / (2.0 * q), a0 = 1 + alpha;
    b0 = 1 / a0;
    b1 = -2 * cw / a0;
    b2 = 1 / a0;
    a1 = -2 * cw / a0;
    a2 = (1 - alpha) / a0;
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

// The parametric EQ: up to NAMB_EQ_BANDS bands, each of any type. A band at 0 dB, one switched
// off, or an unused slot costs nothing.
// Each slot's starting point: on, Hz, dB, Q, type.
constexpr double kEqDefault[NAMB_EQ_BANDS][NAMB_EQ_FIELDS] = {
  {0, 40, 0, 0.71, NAMB_EQ_T_LOW_CUT},   {1, 80, 0, 0.71, NAMB_EQ_T_LOW_SHELF},  {1, 200, 0, 1.0, NAMB_EQ_T_BELL},
  {1, 400, 0, 1.0, NAMB_EQ_T_BELL},      {1, 800, 0, 1.0, NAMB_EQ_T_BELL},       {1, 1600, 0, 1.0, NAMB_EQ_T_BELL},
  {1, 3200, 0, 1.0, NAMB_EQ_T_BELL},     {1, 6400, 0, 1.0, NAMB_EQ_T_BELL},      {1, 10000, 0, 0.71, NAMB_EQ_T_HIGH_SHELF},
  {0, 16000, 0, 0.71, NAMB_EQ_T_HIGH_CUT}, {1, 1000, 0, 1.0, 0}, {1, 1000, 0, 1.0, 0}, {1, 1000, 0, 1.0, 0},
  {1, 1000, 0, 1.0, 0}, {1, 1000, 0, 1.0, 0}, {1, 1000, 0, 1.0, 0}, {1, 1000, 0, 1.0, 0}, {1, 1000, 0, 1.0, 0},
  {1, 1000, 0, 1.0, 0}, {1, 1000, 0, 1.0, 0},
};

struct ParamEq
{
  Biquad f[NAMB_EQ_BANDS];
  bool active[NAMB_EQ_BANDS] = {};
  double last[NAMB_EQ_BANDS][NAMB_EQ_FIELDS];

  ParamEq()
  {
    for (auto& b : last)
      for (auto& x : b)
        x = -1e9;
  }

  // `v` holds the bands' parameters, NAMB_EQ_FIELDS per band.
  void update(double fs, const double* v)
  {
    for (int b = 0; b < NAMB_EQ_BANDS; ++b)
    {
      const double* p = v + b * NAMB_EQ_FIELDS;
      const bool on = p[NAMB_EQ_ON] > 0.5;
      const double hz = std::clamp(p[NAMB_EQ_HZ], 20.0, std::min(20000.0, fs * 0.45));
      const double db = std::clamp(p[NAMB_EQ_DB], -18.0, 18.0);
      const double q = std::clamp(p[NAMB_EQ_Q], 0.1, 18.0);
      const int k = int(std::lround(p[NAMB_EQ_TYPE]));
      const bool gainless = k == NAMB_EQ_T_LOW_CUT || k == NAMB_EQ_T_HIGH_CUT || k == NAMB_EQ_T_NOTCH;
      const bool want = on && k > NAMB_EQ_T_NONE && k <= NAMB_EQ_T_NOTCH && (gainless || std::fabs(db) > 0.01);
      double* l = last[b];
      if (want && (l[0] != (on ? 1 : 0) || l[1] != hz || l[2] != db || l[3] != q || l[4] != k))
      {
        switch (k)
        {
          case NAMB_EQ_T_LOW_CUT: f[b].set_highpass(fs, hz, q); break;
          case NAMB_EQ_T_LOW_SHELF: f[b].set_low_shelf(fs, hz, db, std::min(q, 2.0)); break;
          case NAMB_EQ_T_HIGH_SHELF: f[b].set_high_shelf(fs, hz, db, std::min(q, 2.0)); break;
          case NAMB_EQ_T_HIGH_CUT: f[b].set_lowpass(fs, hz, q); break;
          case NAMB_EQ_T_NOTCH: f[b].set_notch(fs, hz, q); break;
          default: f[b].set_peak(fs, hz, db, q); break;
        }
        l[0] = on ? 1 : 0;
        l[1] = hz;
        l[2] = db;
        l[3] = q;
        l[4] = k;
      }
      if (want && !active[b])
        f[b].reset();
      active[b] = want;
    }
  }
  inline double tick(double x)
  {
    for (int b = 0; b < NAMB_EQ_BANDS; ++b)
      if (active[b])
        x = f[b].tick(x);
    return x;
  }
  void reset()
  {
    for (auto& b : f)
      b.reset();
  }
};

// A block's voicing on its wet signal, one filter set per channel. Coefficients are
// recomputed on the audio thread only when a setting changes, and a flat setting costs nothing.
struct Voice
{
  static constexpr int kFilters = 8; // bass, mid, treble, presence, tilt low, tilt high, low cut, high cut
  Biquad f[2][kFilters];
  bool on[kFilters] = {};
  double last[kFilters] = {-1, -1, -1, -1, -1, -1, -1, -1};

  void update(double fs, double bass, double mid, double treble, double presence, double tone, double low_hz,
              double high_hz)
  {
    const double v[kFilters] = {bass, mid, treble, presence, tone, tone, low_hz, high_hz};
    for (int k = 0; k < kFilters; ++k)
    {
      if (v[k] == last[k])
        continue;
      last[k] = v[k];
      const double x = v[k];
      bool active = k < 6 ? std::abs(x - 5.0) > 0.01 : (k == 6 ? x > 20.5 : x < 19500.0);
      on[k] = active;
      if (!active)
        continue;
      for (int c = 0; c < 2; ++c)
      {
        Biquad& b = f[c][k];
        switch (k)
        {
        case 0: b.set_low_shelf(fs, 120.0, (x - 5.0) * 2.4); break;
        case 1: b.set_peak(fs, 650.0, (x - 5.0) * 2.0, 0.8); break;
        case 2: b.set_high_shelf(fs, 2500.0, (x - 5.0) * 2.0); break;
        case 3: b.set_high_shelf(fs, 5000.0, (x - 5.0) * 2.0); break;
        case 4: b.set_low_shelf(fs, 700.0, -(x - 5.0) * 1.6); break;
        case 5: b.set_high_shelf(fs, 2200.0, (x - 5.0) * 2.0); break;
        case 6: b.set_highpass(fs, std::clamp(x, 20.0, 1000.0)); break;
        case 7: b.set_lowpass(fs, std::clamp(x, 1000.0, 20000.0)); break;
        }
      }
    }
  }
  bool any() const
  {
    for (bool o : on)
      if (o)
        return true;
    return false;
  }
  void run(int c, double* x, int n)
  {
    for (int k = 0; k < kFilters; ++k)
      if (on[k])
      {
        Biquad& b = f[c][k];
        for (int i = 0; i < n; ++i)
          x[i] = b.tick(x[i]);
      }
  }
};

constexpr double kMaxPredelayMs = 250.0;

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

constexpr double kRiffFade = 0.002; // seconds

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
    Ir,
    Pedal // wired up by the player: `design` is its schematic
  };
  Kind kind = Nam;
  std::string design; // namb_circuit.h's text, a knob's place in it only where it started
  bool echoes = false; // a Pedal with a delay chip or a reverb unit
  std::shared_ptr<nam::DSP> dsp;
  std::string file, name, title, gear;
  std::string image; // the TONE3000 tone's photo (https URL), when known
  long long tone_id = 0; // the TONE3000 tone it came from, when known
  std::string creator;   // that tone's uploader (a TONE3000 username)
  std::string meta;  // "key=value\n" lines from the file
  bool has_loudness = false;
  double loudness_db = 0.0;
  double ir_norm_db = 0.0;  // unit-energy scaling of an IR
  double ir_seconds = 0.0;

  // Written by the UI thread, read by the audio thread.
  std::atomic<double> params[NAMB_B_COUNT];
  std::atomic<bool> ir_long{false}; // a room or reverb IR: no cab pad

  // Audio thread: smoothed gains, voicing and the pre-delay line.
  double in_s = 1.0, wet_s = 1.0, out_s = 1.0, mix_s = 1.0;
  Voice voice;
  std::vector<double> delay; // allocated here, never on the audio thread
  size_t delay_pos = 0;

  // An id that stays with the block as it moves, for the UI.
  uint64_t uid = 0;

  // UI thread: where the block sits in the grid, and whether the signal reaches it.
  int row = 0, col = 0;
  bool live = true;
  // UI thread: a second model instance for the right channel, loaded the first time the block
  // gets a stereo signal. The audio thread only sees it through a Chain, which keeps it alive.
  std::shared_ptr<nam::DSP> dsp_r;
  // Audio thread: the right channel's pre-delay line.
  std::vector<double> delay_r;
  size_t delay_pos_r = 0;

  Block()
  {
    static std::atomic<uint64_t> next{1};
    uid = next++;
    params[NAMB_B_ENABLED] = 1.0;
    params[NAMB_B_INPUT_DB] = 0.0;
    params[NAMB_B_OUTPUT_DB] = 0.0;
    params[NAMB_B_MIX] = 1.0;
    params[NAMB_B_NORMALIZE] = 1.0;
    params[NAMB_B_BASS] = 5.0;
    params[NAMB_B_MID] = 5.0;
    params[NAMB_B_TREBLE] = 5.0;
    params[NAMB_B_PRESENCE] = 5.0;
    params[NAMB_B_TONE] = 5.0;
    params[NAMB_B_LOW_CUT_HZ] = 20.0;
    params[NAMB_B_HIGH_CUT_HZ] = 20000.0;
    params[NAMB_B_PREDELAY_MS] = 0.0;
    for (int i = 0; i < NAMB_PEDAL_KNOBS; ++i)
      params[NAMB_B_KNOB + i] = 5.0;
    delay.assign(size_t(kMaxPredelayMs / 1000.0 * kRate) + 1, 0.0);
    delay_r.assign(delay.size(), 0.0);
  }
  double p(int id) const { return params[id].load(std::memory_order_relaxed); }
  bool enabled() const { return p(NAMB_B_ENABLED) > 0.5; }
  // Gain on the processed signal only: loudness normalize for a capture, energy and cab pad for an IR.
  double wet_db() const
  {
    if (kind == Pedal)
      return 0.0;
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
using namb_paths::to_path;
using namb_paths::to_utf8;

// A designed pedal's circuit, run where a capture's model would be. It follows the block's knobs.
class PedalDsp : public nam::DSP
{
public:
  // `knobs` are the block's; the block (or the plan that keeps it) outlives this.
  PedalDsp(const namb_circuit::Design& d, const std::atomic<double>* knobs) : nam::DSP(1, 1, kRate), circuit_(d, kRate), knobs_(knobs)
  {
    follow();
    if (circuit_.playable)
      circuit_.reset();
  }
  void process(NAM_SAMPLE** input, NAM_SAMPLE** output, const int n) override
  {
    follow();
    circuit_.process(input[0], output[0], n);
  }

  void sway_with(const PedalDsp& left) { circuit_.sway_with(left.circuit_); }
  void show(namb_scope::Scope& scope) const
  {
    int n = 0;
    for (const auto& c : circuit_.chips())
      if (c.lfo())
        scope.sway(n++, c.part, c.sway());
    scope.sways(n);
  }

private:
  void follow()
  {
    for (int i = 0; i < NAMB_PEDAL_KNOBS; ++i)
      circuit_.set_knob(i, knobs_[i].load(std::memory_order_relaxed));
  }
  namb_circuit::Circuit circuit_;
  const std::atomic<double>* knobs_;
};
static_assert(namb_circuit::kKnobs == NAMB_PEDAL_KNOBS);

// What the audio thread runs: a routing plan over four lanes (one per grid row), compiled on
// the UI thread and never edited in place.
//   In    lane a = the input (mono)
//   Copy  lane b = lane a (a split)
//   Run   run a block over lane a
//   Gate  lane a *= the noise gate's gain
//   Pan   lane a = row a's level and pan applied (becomes stereo)
//   Mix   lane b = lane b and lane a, each with its row's level and pan (a merge)
//   Sum   lane b += lane a (two parallel paths meeting at the output)
//   Drums lane a = the drum machine (stereo), for the drums' own chain
struct Op
{
  enum Kind
  {
    In,
    Drums,
    Synth, // lane a = the synth, in stereo
    Copy,
    Run,
    Gate,
    Pan,
    Mix,
    Sum
  };
  Kind k = In;
  int a = 0, b = 0;
  Block* blk = nullptr;
  nam::DSP* dl = nullptr; // the block's model for the left (or only) channel
  nam::DSP* dr = nullptr; // its right-channel instance, when the lane is stereo here
};

struct Chain
{
  std::vector<BlockPtr> blocks;                // keeps every block alive while this plan runs
  std::vector<std::shared_ptr<nam::DSP>> keep; // and the right-channel instances it uses
  std::vector<Op> ops;
  int out = 0;       // the lane that reaches the output
  int drum_out = -1; // the lane that carries the drums back after their chain, or -1
  int synth_out = -1; // the same for the synth's
};

constexpr int kLanes = NAMB_ROWS + 2; // the grid's rows, then the drums' chain and the synth's
constexpr int kDrumLane = NAMB_DRUM_ROW;
constexpr int kSynthLane = NAMB_SYNTH_ROW;

// The drums' and the synth's chains are their own: a preset is the guitar's rig and leaves them be.
constexpr bool own_chain(int row) { return row == NAMB_DRUM_ROW || row == NAMB_SYNTH_ROW; }

bool valid_slot(int row, int col) { return row >= 0 && row < kLanes && col >= 0 && col < NAMB_COLS; }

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

std::unique_ptr<nam::DSP> load_dsp(const std::string& path, nam::dspData& data);

// Audio from a plugin host at the host's rate: resampled to the engine rate and back, through a
// short FIFO so every host block gets exactly the frames it asks for.
struct HostIO
{
  double rate = kRate;
  bool resample = false;
  bool ok = false;
  int max_frames = 0;
  ma_resampler up{}, down{}; // host -> engine (mono), engine -> host (stereo)
  std::vector<float> in48, out48, fifo, host_out;
  size_t fifo_frames = 0;
  int latency = 0; // host frames
  static constexpr int kPrime = 64; // engine frames queued ahead of the output resampler

  void close()
  {
    if (ok && resample)
    {
      ma_resampler_uninit(&up, nullptr);
      ma_resampler_uninit(&down, nullptr);
    }
    ok = false;
  }

  bool open(double host_rate, int frames)
  {
    close();
    rate = host_rate > 0 ? host_rate : kRate;
    max_frames = std::max(frames, 16);
    resample = std::fabs(rate - kRate) > 0.5;
    const size_t cap48 = size_t(std::ceil(double(max_frames) * kRate / rate)) + 64;
    host_out.assign(size_t(max_frames) * 2, 0.0f);
    in48.assign(cap48, 0.0f);
    out48.assign(cap48 * 2, 0.0f);
    fifo.assign((cap48 * 2 + kPrime * 2 + 256) * 2, 0.0f);
    latency = 0;
    if (resample)
    {
      auto cu = ma_resampler_config_init(ma_format_f32, 1, ma_uint32(rate), ma_uint32(kRate), ma_resample_algorithm_linear);
      cu.linear.lpfOrder = 8;
      auto cd = ma_resampler_config_init(ma_format_f32, 2, ma_uint32(kRate), ma_uint32(rate), ma_resample_algorithm_linear);
      cd.linear.lpfOrder = 8;
      if (ma_resampler_init(&cu, nullptr, &up) != MA_SUCCESS)
        return false;
      if (ma_resampler_init(&cd, nullptr, &down) != MA_SUCCESS)
      {
        ma_resampler_uninit(&up, nullptr);
        return false;
      }
      fifo_frames = kPrime;
      std::fill(fifo.begin(), fifo.end(), 0.0f);
      const double l48 = double(kPrime) + double(ma_resampler_get_output_latency(&up)) + double(ma_resampler_get_input_latency(&down));
      latency = int(std::lround(l48 * rate / kRate));
    }
    ok = true;
    return true;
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
  // The player's audio settings (audio.json): the rate to set the interface to (0 leaves it as
  // it is) and the buffer size in frames. The engine itself always runs at kRate.
  int32_t want_rate = 0, want_frames = 128;

  std::vector<ma_device_info> inputs, outputs;

  Hot<Chain> chain;
  Hot<DiBuffer> di;
  // A riff of the pedal designer's: while it is on, it stands in for whatever the source is.
  Hot<DiBuffer> riff;
  int riff_loaded = -1; // UI thread: which one `riff` holds
  std::atomic<bool> riff_on{false}, riff_restart{false};
  double riff_mix = 0.0; // audio thread: 0 the source, 1 the riff
  size_t riff_pos = 0;

  // UI-thread copy of the chain; edits change it and then publish a new Chain.
  std::vector<BlockPtr> blocks;
  std::string preset_name;

  std::atomic<double> params[NAMB_P_COUNT];
  // Routing (namb_route_set): row levels and pans are read live; splits, merges and the
  // path mode are structural and recompile the plan.
  std::atomic<double> route[NAMB_R_COUNT];

  // Audio-thread state.
  Gate gate;
  ToneStack tone, tone_r;
  ParamEq peq, peq_r;
  std::vector<double> buf_in, buf_amp, buf_l, buf_r, buf_gate;
  std::vector<double> lane_l[kLanes], lane_r[kLanes];
  bool lane_st[kLanes] = {};
  std::vector<double> g_in, g_wet, g_dry, g_out; // per-sample block gains
  double row_l_s[kLanes] = {1, 1, 1, 1, 1, 1}, row_r_s[kLanes] = {1, 1, 1, 1, 1, 1};
  // Splits, per row pair: smoothed balance gains, and Linkwitz-Riley crossovers ([pair][channel][stage]).
  double split_ga_s[2] = {1, 1}, split_gb_s[2] = {1, 1};
  Biquad xo_lp[2][2][2], xo_hp[2][2][2];
  double xo_hz_now[2] = {0, 0};
  uint64_t di_pos = 0;
  double out_gain_smooth = 1.0, in_gain_smooth = 1.0;

  // Meters.
  std::atomic<double> m_in{-180}, m_out{-180}, m_gate{0}, m_cpu{0}, m_di{0};
  std::atomic<uint64_t> xruns{0};
  std::atomic<uint32_t> period{0};

  std::string error;

  // Undo history: whole-rig snapshots; `h_committed` is the state after the last change.
  std::vector<std::string> h_undo, h_redo;
  std::string h_committed, h_saved;
  std::string h_saved_rig; // the rig as saved, without the drums' chain (what "Edited" compares)
  bool h_dirty = false;
  bool h_started = false;

  // The drum machine; its output joins after the output stage.
  namb_drums::Machine drums;
  std::vector<double> drum_l, drum_r;
  // The looping synth's parts join there too, after a chain of their own, or go in with the guitar.
  namb_synth::Machine synths[namb_synth::kParts];
  int synth_part = 0; // UI thread: the one the window shows
  std::string synth_set = "New set";
  bool synth_set_edited = false, synth_dirty = false;
  double synth_gain = 0.5;
  std::vector<double> part_l, part_r;
  std::vector<double> synth_l, synth_r;
  namb_tuner::Tuner tuner;
  namb_scope::Scope scope; // on the pedal that is open on the board
  namb_metro::Metronome metro;
  namb_midi::Table midi;
  // The DAW's playhead for the metronome: set from each transport report, run on between them.
  std::atomic<bool> metro_sync{false};
  double metro_host_beat = 0;
  double tuner_mute_s = 1.0; // the guitar's gain, faded in and out as the tuner mutes it

  // Plugin hosting (namb_host_*): the host's audio thread renders; edits swap under a light lock.
  bool hosted = false;
  std::atomic<bool> in_render{false}, blocked{false};
  HostIO io;

  Engine()
  {
    for (auto& p : params)
      p.store(0.0);
    params[NAMB_P_BASS] = 5.0;
    params[NAMB_P_MID] = 5.0;
    params[NAMB_P_TREBLE] = 5.0;
    params[NAMB_P_GATE_DB] = -100.0;
    params[NAMB_P_TONE_ON] = 1.0;
    for (int b = 0; b < NAMB_EQ_BANDS; ++b)
      for (int f = 0; f < NAMB_EQ_FIELDS; ++f)
        params[NAMB_EQ_PARAM(b, f)] = kEqDefault[b][f];
    params[NAMB_P_DRUM_LEVEL] = 0.0;
    params[NAMB_P_TUNER_MUTE] = 1.0;
    params[NAMB_P_TUNER_REF] = 440.0;
    params[NAMB_P_METRO_DB] = -6.0;
    drum_l.assign(kMaxBlock, 0.0);
    drum_r.assign(kMaxBlock, 0.0);
    synth_l.assign(kMaxBlock, 0.0);
    synth_r.assign(kMaxBlock, 0.0);
    part_l.assign(kMaxBlock, 0.0);
    part_r.assign(kMaxBlock, 0.0);
    {
      // The first set's parts, with only the first of them on.
      const auto set = namb_synth::set_from(namb_synth::kSets[0]);
      for (int k = 0; k < namb_synth::kParts; ++k)
      {
        const auto& x = set.part[k];
        for (int f = 0; f < namb_synth::kFields; ++f)
          params[int(NAMB_P_SYNTH) + k * NAMB_SY_STRIDE + f] = namb_synth::is_loop(f) ? x.loop.v[f] : namb_synth::is_mix(f) ? x.mix[f] : x.sound.v[f];
        params[int(NAMB_P_SYNTH) + k * NAMB_SY_STRIDE + namb_synth::On] = k == 0;
        synths[k].set_notes(x.loop.notes);
        synths[k].sound_name = x.sound.name;
        synths[k].loop_name = x.loop.name;
      }
      params[int(NAMB_P_SYNTH) + namb_synth::Volume] = 0;
    }
    {
      const auto first = namb_drums::from_def(namb_drums::kBuiltin[0]);
      drums.load(first);
      params[NAMB_P_DRUM_TEMPO] = first.tempo;
      params[NAMB_P_DRUM_SWING] = first.swing;
    }
    buf_in.assign(kMaxBlock, 0.0);
    buf_amp.assign(kMaxBlock, 0.0);
    buf_gate.assign(kMaxBlock, 0.0);
    buf_l.assign(kMaxBlock, 0.0);
    buf_r.assign(kMaxBlock, 0.0);
    for (int i = 0; i < kLanes; ++i)
    {
      lane_l[i].assign(kMaxBlock, 0.0);
      lane_r[i].assign(kMaxBlock, 0.0);
    }
    g_in.assign(kMaxBlock, 0.0);
    g_wet.assign(kMaxBlock, 0.0);
    g_dry.assign(kMaxBlock, 0.0);
    g_out.assign(kMaxBlock, 0.0);
    reset_route();
  }

  void reset_route()
  {
    for (auto& r : route)
      r.store(0.0);
    route[NAMB_R_SPLIT_A] = 0;
    route[NAMB_R_MERGE_A] = NAMB_COLS;
    route[NAMB_R_SPLIT_B] = 0;
    route[NAMB_R_MERGE_B] = NAMB_COLS;
    route[NAMB_R_XOVER_HZ] = 500;
    route[NAMB_R_XOVER_HZ + 1] = 500;
  }

  // Balance law, as for pan: at 0 both sides get the full signal.
  void split_gains(int pair, double& ga, double& gb) const
  {
    const double bal = std::clamp(r(NAMB_R_BALANCE + pair), -1.0, 1.0);
    ga = std::min(1.0, 1.0 - bal);
    gb = std::min(1.0, 1.0 + bal);
  }

  // After lane a was copied to lane b at a split: shape what each side gets.
  void split_apply(int a, int b, int n, double smooth)
  {
    const int pair = a / 2;
    double* AL = lane_l[a].data();
    double* AR = lane_r[a].data();
    double* BL = lane_l[b].data();
    double* BR = lane_r[b].data();
    const int chans = lane_st[a] ? 2 : 1;
    if (r(NAMB_R_SPLIT_TYPE + pair) > 0.5)
    {
      const double hz = std::clamp(r(NAMB_R_XOVER_HZ + pair), 40.0, 8000.0);
      if (hz != xo_hz_now[pair])
      {
        for (int ch = 0; ch < 2; ++ch)
          for (int st = 0; st < 2; ++st)
          {
            xo_lp[pair][ch][st].set_lowpass(kRate, hz);
            xo_hp[pair][ch][st].set_highpass(kRate, hz);
          }
        xo_hz_now[pair] = hz;
      }
      const bool swap = r(NAMB_R_XOVER_SWAP + pair) > 0.5;
      for (int ch = 0; ch < chans; ++ch)
      {
        double* A = ch ? AR : AL;
        double* B = ch ? BR : BL;
        auto& lp = xo_lp[pair][ch];
        auto& hp = xo_hp[pair][ch];
        for (int i = 0; i < n; ++i)
        {
          const double x = A[i];
          const double lo = lp[1].tick(lp[0].tick(x));
          const double hi = hp[1].tick(hp[0].tick(x));
          A[i] = swap ? hi : lo;
          B[i] = swap ? lo : hi;
        }
      }
      return;
    }
    double ta = 1, tb = 1;
    split_gains(pair, ta, tb);
    for (int i = 0; i < n; ++i)
    {
      split_ga_s[pair] = smooth * split_ga_s[pair] + (1 - smooth) * ta;
      split_gb_s[pair] = smooth * split_gb_s[pair] + (1 - smooth) * tb;
      AL[i] *= split_ga_s[pair];
      BL[i] *= split_gb_s[pair];
      if (chans == 2)
      {
        AR[i] *= split_ga_s[pair];
        BR[i] *= split_gb_s[pair];
      }
    }
  }
  double r(int id) const { return route[id].load(std::memory_order_relaxed); }

  // A row's level and pan as left and right gains (balance law: centre is full on both sides).
  void row_gains(int row, double& gl, double& gr) const
  {
    const double lvl = db_to_gain(std::clamp(r(NAMB_R_LEVEL_DB + row), -60.0, 12.0));
    const double pan = std::clamp(r(NAMB_R_PAN + row), -1.0, 1.0);
    gl = lvl * std::min(1.0, 1.0 - pan);
    gr = lvl * std::min(1.0, 1.0 + pan);
  }

  double p(int id) const { return params[id].load(std::memory_order_relaxed); }

  // Runs the model over `x` into o0 (and o1 for a two-channel IR), after the input gain and pre-delay.
  void model_pass(Block& b, nam::DSP* d, const double* x, std::vector<double>& delay, size_t& pos, int n)
  {
    for (int i = 0; i < n; ++i)
      buf_amp[i] = x[i] * g_in[i];
    // Pre-delay: the processed signal starts later; the dry signal does not.
    const size_t dn = delay.size();
    const size_t lag = size_t(std::clamp(b.p(NAMB_B_PREDELAY_MS), 0.0, kMaxPredelayMs) / 1000.0 * kRate);
    if (lag > 0 && lag < dn)
      for (int i = 0; i < n; ++i)
      {
        delay[pos] = buf_amp[i];
        buf_amp[i] = delay[(pos + dn - lag) % dn];
        pos = (pos + 1) % dn;
      }
    double* ins[1] = {buf_amp.data()};
    if (d->NumOutputChannels() >= 2)
    {
      double* outs[2] = {buf_l.data(), buf_r.data()};
      d->process(ins, outs, n);
    }
    else
    {
      double* outs[1] = {buf_l.data()};
      d->process(ins, outs, n);
    }
  }

  // Runs one block over a lane, in place. A mono lane turns stereo after a two-channel IR; a
  // stereo lane runs the left channel through the block's model and the right through its
  // second instance.
  void run_block(const Op& op, int n, double smooth)
  {
    Block& b = *op.blk;
    if (!b.enabled())
      return;
    double* L = lane_l[op.a].data();
    double* R = lane_r[op.a].data();
    const double in_t = db_to_gain(b.p(NAMB_B_INPUT_DB));
    const double wet_t = db_to_gain(b.wet_db());
    const double out_t = db_to_gain(b.p(NAMB_B_OUTPUT_DB));
    const double mix_t = std::clamp(b.p(NAMB_B_MIX), 0.0, 1.0);
    for (int i = 0; i < n; ++i)
    {
      b.in_s = smooth * b.in_s + (1 - smooth) * in_t;
      b.wet_s = smooth * b.wet_s + (1 - smooth) * wet_t;
      b.out_s = smooth * b.out_s + (1 - smooth) * out_t;
      b.mix_s = smooth * b.mix_s + (1 - smooth) * mix_t;
      // out = (dry * (1 - mix) + wet * mix) * output gain, as in the TONE3000 plugin.
      g_in[i] = b.in_s;
      g_wet[i] = b.wet_s * b.mix_s;
      g_dry[i] = 1.0 - b.mix_s;
      g_out[i] = b.out_s;
    }
    b.voice.update(kRate, b.p(NAMB_B_BASS), b.p(NAMB_B_MID), b.p(NAMB_B_TREBLE), b.p(NAMB_B_PRESENCE),
                   b.p(NAMB_B_TONE), b.p(NAMB_B_LOW_CUT_HZ), b.p(NAMB_B_HIGH_CUT_HZ));
    const bool voiced = b.voice.any();
    const bool two = op.dl->NumOutputChannels() >= 2;

    const bool watched = b.uid == scope.uid.load(std::memory_order_relaxed);
    if (watched && b.kind == Block::Pedal)
      static_cast<const PedalDsp*>(op.dl)->show(scope);

    if (!lane_st[op.a])
    {
      model_pass(b, op.dl, L, b.delay, b.delay_pos, n);
      if (watched)
        scope.push(buf_amp.data(), buf_l.data(), n);
      if (voiced)
        b.voice.run(0, buf_l.data(), n);
      if (two)
      {
        if (voiced)
          b.voice.run(1, buf_r.data(), n);
        for (int i = 0; i < n; ++i)
        {
          const double dry = L[i] * g_dry[i];
          R[i] = (dry + buf_r[i] * g_wet[i]) * g_out[i];
          L[i] = (dry + buf_l[i] * g_wet[i]) * g_out[i];
        }
        lane_st[op.a] = true;
      }
      else
        for (int i = 0; i < n; ++i)
          L[i] = (L[i] * g_dry[i] + buf_l[i] * g_wet[i]) * g_out[i];
      return;
    }

    // Stereo: left through the model (a two-channel IR gives its left side) ...
    model_pass(b, op.dl, L, b.delay, b.delay_pos, n);
    if (watched)
      scope.push(buf_amp.data(), buf_l.data(), n);
    if (voiced)
      b.voice.run(0, buf_l.data(), n);
    for (int i = 0; i < n; ++i)
      L[i] = (L[i] * g_dry[i] + buf_l[i] * g_wet[i]) * g_out[i];
    // ... and right through the second instance (its right side).
    if (op.dr == nullptr)
    {
      std::copy(L, L + n, R);
      return;
    }
    if (b.kind == Block::Pedal) // a tremolo or a chorus moves both sides at once
      static_cast<PedalDsp*>(op.dr)->sway_with(*static_cast<const PedalDsp*>(op.dl));
    model_pass(b, op.dr, R, b.delay_r, b.delay_pos_r, n);
    double* wet = op.dr->NumOutputChannels() >= 2 ? buf_r.data() : buf_l.data();
    if (voiced)
      b.voice.run(1, wet, n);
    for (int i = 0; i < n; ++i)
      R[i] = (R[i] * g_dry[i] + wet[i] * g_wet[i]) * g_out[i];
  }

  // Row level and pan, smoothed. `row_l_s`/`row_r_s` follow each row's gains.
  void row_step(int row, double smooth, double& gl, double& gr)
  {
    double tl = 1, tr = 1;
    row_gains(row, tl, tr);
    row_l_s[row] = smooth * row_l_s[row] + (1 - smooth) * tl;
    row_r_s[row] = smooth * row_r_s[row] + (1 - smooth) * tr;
    gl = row_l_s[row];
    gr = row_r_s[row];
  }

  void run_op(const Op& op, int n, double smooth)
  {
    switch (op.k)
    {
    case Op::In:
      std::copy(buf_in.begin(), buf_in.begin() + n, lane_l[op.a].begin());
      lane_st[op.a] = false;
      break;
    case Op::Drums:
      std::copy(drum_l.begin(), drum_l.begin() + n, lane_l[op.a].begin());
      std::copy(drum_r.begin(), drum_r.begin() + n, lane_r[op.a].begin());
      lane_st[op.a] = true;
      break;
    case Op::Synth:
      std::copy(synth_l.begin(), synth_l.begin() + n, lane_l[op.a].begin());
      std::copy(synth_r.begin(), synth_r.begin() + n, lane_r[op.a].begin());
      lane_st[op.a] = true;
      break;
    case Op::Copy:
      std::copy(lane_l[op.a].begin(), lane_l[op.a].begin() + n, lane_l[op.b].begin());
      if (lane_st[op.a])
        std::copy(lane_r[op.a].begin(), lane_r[op.a].begin() + n, lane_r[op.b].begin());
      lane_st[op.b] = lane_st[op.a];
      split_apply(op.a, op.b, n, smooth);
      break;
    case Op::Run:
      run_block(op, n, smooth);
      break;
    case Op::Gate:
      for (int i = 0; i < n; ++i)
        lane_l[op.a][size_t(i)] *= buf_gate[size_t(i)];
      if (lane_st[op.a])
        for (int i = 0; i < n; ++i)
          lane_r[op.a][size_t(i)] *= buf_gate[size_t(i)];
      break;
    case Op::Pan:
    {
      double* L = lane_l[op.a].data();
      double* R = lane_r[op.a].data();
      const bool st = lane_st[op.a];
      for (int i = 0; i < n; ++i)
      {
        double gl, gr;
        row_step(op.a, smooth, gl, gr);
        const double l = L[i], rr = st ? R[i] : L[i];
        L[i] = l * gl;
        R[i] = rr * gr;
      }
      lane_st[op.a] = true;
      break;
    }
    case Op::Mix:
    {
      // Lane b (the main row) and lane a (its branch) meet: b = b * row b + a * row a.
      double* BL = lane_l[op.b].data();
      double* BR = lane_r[op.b].data();
      const double* AL = lane_l[op.a].data();
      const double* AR = lane_r[op.a].data();
      const bool bs = lane_st[op.b], as = lane_st[op.a];
      const double sign = r(NAMB_R_PHASE + op.b / 2) > 0.5 ? -1.0 : 1.0;
      for (int i = 0; i < n; ++i)
      {
        double bl, br, al, ar;
        row_step(op.b, smooth, bl, br);
        row_step(op.a, smooth, al, ar);
        const double b_l = BL[i], b_r = bs ? BR[i] : BL[i];
        const double a_l = AL[i], a_r = as ? AR[i] : AL[i];
        BL[i] = b_l * bl + sign * a_l * al;
        BR[i] = b_r * br + sign * a_r * ar;
      }
      lane_st[op.b] = true;
      break;
    }
    case Op::Sum:
    {
      double* BL = lane_l[op.b].data();
      double* BR = lane_r[op.b].data();
      const double* AL = lane_l[op.a].data();
      const double* AR = lane_r[op.a].data();
      const bool bs = lane_st[op.b], as = lane_st[op.a];
      for (int i = 0; i < n; ++i)
      {
        const double b_r = bs ? BR[i] : BL[i];
        const double a_r = as ? AR[i] : AL[i];
        BL[i] += AL[i];
        BR[i] = b_r + a_r;
      }
      lane_st[op.b] = bs || as;
      break;
    }
    }
  }

  // The synth's level.
  void synth_level(int n)
  {
    const double to = db_to_gain(p(int(NAMB_P_SYNTH) + namb_synth::Level)), c = 1.0 - std::exp(-1.0 / (0.010 * kRate));
    for (int i = 0; i < n; ++i)
    {
      synth_gain += c * (to - synth_gain);
      synth_l[i] *= synth_gain;
      synth_r[i] *= synth_gain;
    }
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
    DiBuffer* rf = riff.active != nullptr && !riff.active->samples.empty() ? riff.active : nullptr;
    const bool rf_on = riff_on.load(std::memory_order_relaxed);
    const double rf_smooth = std::exp(-1.0 / (kRiffFade * fs)); // so it neither starts nor stops with a click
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
      if (rf != nullptr && (rf_on || riff_mix > 0.0))
      {
        riff_mix = rf_smooth * riff_mix + (1 - rf_smooth) * (rf_on ? 1.0 : 0.0);
        if (!rf_on && riff_mix < 1e-4)
          riff_mix = 0.0;
        x += riff_mix * (rf->samples[riff_pos] - x);
        if (++riff_pos >= rf->samples.size())
          riff_pos = 0;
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

    // The tuner listens to the input before anything else touches it.
    const bool tuning = p(NAMB_P_TUNER) > 0.5;
    tuner.process(buf_in.data(), n, tuning);

    // The drums and the synth, before the grid, which holds their effects; the synth may also play
    // through the guitar's rig.
    drums.process(drum_l.data(), drum_r.data(), n, p(NAMB_P_DRUM_PLAY) > 0.5, p(NAMB_P_DRUM_TEMPO),
                  p(NAMB_P_DRUM_SWING), int(p(NAMB_P_DRUM_FILL_EVERY)));
    const bool host = drums.host_state >= 0;
    const bool host_moves = host && drums.host_state == 1;
    const double bpm = host && drums.host_bpm > 0 ? drums.host_bpm : p(NAMB_P_DRUM_TEMPO);
    if (metro_sync.exchange(false))
      metro_host_beat = drums.host_beats;
    const double song_beat = drums.block_run ? drums.block_b0 : metro_host_beat;
    {
      using namespace namb_synth;
      const bool run = p(int(NAMB_P_SYNTH) + Play) > 0.5 && (!host || host_moves);
      const double swing = drums.steps.load(std::memory_order_relaxed) == 16 ? p(NAMB_P_DRUM_SWING) : 50.0;
      std::fill(synth_l.begin(), synth_l.begin() + n, 0.0);
      std::fill(synth_r.begin(), synth_r.begin() + n, 0.0);
      for (int k = 0; k < kParts; ++k)
      {
        double s[kFields];
        for (int f = 0; f < kFields; ++f)
          s[f] = p(int(NAMB_P_SYNTH) + (is_shared(f) ? 0 : k) * NAMB_SY_STRIDE + f);
        s[Level] = 0; // the whole synth's comes after its chain
        synths[k].process(part_l.data(), part_r.data(), n, fs, s, run, bpm, swing, drums.block_run || host, song_beat);
        for (int i = 0; i < n; ++i)
        {
          synth_l[i] += part_l[i];
          synth_r[i] += part_r[i];
        }
      }
      if (p(int(NAMB_P_SYNTH) + Route) > 0.5)
      {
        synth_level(n);
        for (int i = 0; i < n; ++i)
        {
          buf_in[i] += 0.5 * (synth_l[i] + synth_r[i]);
          synth_l[i] = synth_r[i] = 0.0;
        }
      }
    }

    // Gate detector, on the clean input.
    for (int i = 0; i < n; ++i)
      buf_gate[i] = gate.trigger(buf_in[i], fs, gate_db);
    gate.reduction_db = gain_to_db(gate.gain);

    // The routing plan. With no plan (bypass, or an empty grid) the gated input goes straight out.
    Chain* c = bypass ? nullptr : chain.active;
    bool stereo = false;
    double* cur = buf_in.data();
    if (c == nullptr || c->ops.empty())
    {
      for (int i = 0; i < n; ++i)
        cur[i] *= buf_gate[i];
    }
    else
    {
      for (const Op& op : c->ops)
        run_op(op, n, smooth);
      if (c->drum_out >= 0)
      {
        const int dl = c->drum_out;
        std::copy(lane_l[dl].begin(), lane_l[dl].begin() + n, drum_l.begin());
        if (lane_st[dl])
          std::copy(lane_r[dl].begin(), lane_r[dl].begin() + n, drum_r.begin());
        else
          std::copy(lane_l[dl].begin(), lane_l[dl].begin() + n, drum_r.begin());
      }
      if (const int sl = c->synth_out; sl >= 0)
      {
        std::copy(lane_l[sl].begin(), lane_l[sl].begin() + n, synth_l.begin());
        const auto& right = lane_st[sl] ? lane_r[sl] : lane_l[sl];
        std::copy(right.begin(), right.begin() + n, synth_r.begin());
      }
      cur = lane_l[c->out].data();
      stereo = lane_st[c->out];
      if (stereo)
        std::copy(lane_r[c->out].begin(), lane_r[c->out].begin() + n, buf_r.begin());
      std::copy(cur, cur + n, buf_l.begin());
      cur = buf_l.data();
    }

    // EQ (a second set of filters runs the right side of a stereo IR).
    if (tone_on && p(NAMB_P_EQ_MODE) > 0.5)
    {
      double v[NAMB_EQ_BANDS * NAMB_EQ_FIELDS];
      for (int i = 0; i < NAMB_EQ_BANDS * NAMB_EQ_FIELDS; ++i)
        v[i] = p(NAMB_P_EQ_BAND + i);
      peq.update(fs, v);
      double* first = stereo ? buf_l.data() : cur;
      for (int i = 0; i < n; ++i)
        first[i] = peq.tick(first[i]);
      if (stereo)
      {
        peq_r.update(fs, v);
        for (int i = 0; i < n; ++i)
          buf_r[i] = peq_r.tick(buf_r[i]);
      }
    }
    else if (tone_on)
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

    // The drums' level, after their effects; they join after the output gain (the master volume
    // is the guitar's).
    drums.apply_level(drum_l.data(), drum_r.data(), n, p(NAMB_P_DRUM_LEVEL));

    // The synth, unless it went in with the guitar.
    if (p(int(NAMB_P_SYNTH) + namb_synth::Route) < 0.5)
      synth_level(n);
    for (int i = 0; i < n; ++i)
    {
      drum_l[i] += synth_l[i];
      drum_r[i] += synth_r[i];
    }

    // The metronome, on the drums' clock while they play, else the DAW's, else the synth's, else
    // its own.
    {
      const bool locked = drums.block_run || host || synths[0].block_run;
      const bool moving = drums.block_run || host_moves || synths[0].block_run;
      const double b0 = drums.block_run || host ? song_beat : synths[0].block_b0;
      metro.process(drum_l.data(), drum_r.data(), n, fs, p(NAMB_P_METRO) > 0.5, bpm, p(NAMB_P_METRO_DB), locked, moving, b0);
      if (host_moves)
        metro_host_beat += n * bpm / (60.0 * fs);
    }

    // Output. While tuning, the guitar can fade out (about 10 ms) and the drums play on.
    const double* L = stereo ? buf_l.data() : cur;
    const double* R = stereo ? buf_r.data() : cur;
    const double mute_target = tuning && p(NAMB_P_TUNER_MUTE) > 0.5 ? 0.0 : 1.0;
    double peak_out = 0.0;
    for (int i = 0; i < n; ++i)
    {
      tuner_mute_s = smooth * tuner_mute_s + (1 - smooth) * mute_target;
      out_gain_smooth = smooth * out_gain_smooth + (1 - smooth) * out_target * tuner_mute_s;
      // Soft safety limit so a hot chain cannot hit the speakers at full scale.
      const double l = std::tanh(L[i] * out_gain_smooth + drum_l[i]);
      const double r = std::tanh(R[i] * out_gain_smooth + drum_r[i]);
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
    riff.poll();
    if (riff_restart.exchange(false) || riff_pos >= (riff.active ? riff.active->samples.size() : 0))
      riff_pos = 0;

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
    if (hosted)
    {
      // The host's thread skips a block while `blocked` is up, so the swap never meets a render.
      blocked.store(true);
      while (in_render.load())
        std::this_thread::yield();
      delete slot.active;
      slot.active = next;
      blocked.store(false);
      return;
    }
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
    peq.reset();
    peq_r.reset();
    di_pos = 0;
    riff_pos = 0;
    riff_mix = riff_on ? 1.0 : 0.0; // nothing of the input slips out before it
    in_gain_smooth = db_to_gain(p(NAMB_P_INPUT_DB));
    out_gain_smooth = db_to_gain(p(NAMB_P_OUTPUT_DB));
    for (auto& b : blocks)
      b->prime();
    for (int i = 0; i < NAMB_ROWS; ++i)
    {
      double gl = 1, gr = 1;
      row_gains(i, gl, gr);
      row_l_s[i] = gl;
      row_r_s[i] = gr;
    }
    for (int pr = 0; pr < 2; ++pr)
    {
      split_gains(pr, split_ga_s[pr], split_gb_s[pr]);
      for (int ch = 0; ch < 2; ++ch)
        for (int st = 0; st < 2; ++st)
        {
          xo_lp[pr][ch][st].z1 = xo_lp[pr][ch][st].z2 = 0;
          xo_hp[pr][ch][st].z1 = xo_hp[pr][ch][st].z2 = 0;
        }
    }
    xruns = 0;
  }

  // UI thread: keeps blocks ordered by row, then column.
  void sort_blocks()
  {
    std::stable_sort(blocks.begin(), blocks.end(), [](const BlockPtr& x, const BlockPtr& y) {
      return x->row != y->row ? x->row < y->row : x->col < y->col;
    });
  }

  Block* at(int row, int col) const
  {
    for (const auto& b : blocks)
      if (b->row == row && b->col == col)
        return b.get();
    return nullptr;
  }

  bool row_used(int row) const
  {
    for (const auto& b : blocks)
      if (b->row == row)
        return true;
    return false;
  }

  // A pair's split column s (its second row takes the first row's signal before column s) and
  // merge column m (the rows meet before column m; NAMB_COLS means at the end), kept in order.
  void pair_cols(int pair, int& s, int& m) const
  {
    s = std::clamp(int(std::lround(r(pair == 0 ? NAMB_R_SPLIT_A : NAMB_R_SPLIT_B))), 0, NAMB_COLS - 1);
    m = std::clamp(int(std::lround(r(pair == 0 ? NAMB_R_MERGE_A : NAMB_R_MERGE_B))), s + 1, NAMB_COLS);
  }

  // UI thread: compile the grid into a plan for the audio thread.
  Chain* compile()
  {
    auto c = new Chain();
    c->blocks = blocks;
    for (auto& b : blocks)
      b->live = false;
    bool st[kLanes] = {};
    auto push = [&](Op::Kind k, int a, int b = 0) {
      Op o;
      o.k = k;
      o.a = a;
      o.b = b;
      c->ops.push_back(o);
    };
    auto run = [&](int lane, Block* b) {
      b->live = true;
      Op o;
      o.k = Op::Run;
      o.a = lane;
      o.blk = b;
      o.dl = b->dsp.get();
      if (st[lane])
      {
        if (!b->dsp_r)
        {
          try
          {
            nam::dspData data;
            if (b->kind == Block::Pedal)
              b->dsp_r = std::make_shared<PedalDsp>(namb_circuit::parse(b->design), &b->params[NAMB_B_KNOB]);
            else
              b->dsp_r = std::shared_ptr<nam::DSP>(load_dsp(b->file, data).release());
          }
          catch (...)
          {
          }
        }
        if (b->dsp_r)
        {
          c->keep.push_back(b->dsp_r);
          o.dr = b->dsp_r.get();
        }
      }
      if (b->dsp->NumOutputChannels() >= 2)
        st[lane] = true;
      c->ops.push_back(o);
    };
    // One pair of rows on lanes a and a + 1. `pan_alone`: apply the row's level and pan at its
    // end when it has no branch.
    auto pair = [&](int pair, bool pan_alone) {
      const int a = pair * 2, b = a + 1;
      int s = 0, m = NAMB_COLS;
      pair_cols(pair, s, m);
      const bool branch = row_used(b);
      for (int col = 0; col < NAMB_COLS; ++col)
      {
        if (branch && col == s)
        {
          push(Op::Copy, a, b);
          st[b] = st[a];
        }
        if (branch && col == m)
        {
          push(Op::Mix, b, a);
          st[a] = true;
        }
        if (Block* x = at(a, col))
          run(a, x);
        if (branch && col >= s && col < m)
          if (Block* x = at(b, col))
            run(b, x);
      }
      if (branch && m >= NAMB_COLS)
      {
        push(Op::Mix, b, a);
        st[a] = true;
      }
      if (!branch && pan_alone)
      {
        push(Op::Pan, a);
        st[a] = true;
      }
    };

    push(Op::In, 0);
    const bool second = row_used(2) || row_used(3);
    const bool parallel = r(NAMB_R_PARALLEL) > 0.5;
    // In series the first pair's own level and pan would be applied twice; only a merge pans it.
    pair(0, !(second && !parallel));
    c->out = 0;
    if (second)
    {
      if (parallel)
        push(Op::In, 2);
      else
      {
        push(Op::Copy, 0, 2);
        st[2] = st[0];
      }
      pair(1, true);
      if (parallel)
        push(Op::Sum, 2, 0);
      else
        c->out = 2;
    }

    // The drums and the synth, each through its own row, in stereo.
    const auto own = [&](Op::Kind from, int lane, int& out) {
      if (!row_used(lane))
        return;
      push(from, lane);
      st[lane] = true;
      for (int col = 0; col < NAMB_COLS; ++col)
        if (Block* x = at(lane, col))
          run(lane, x);
      out = lane;
    };
    own(Op::Drums, kDrumLane, c->drum_out);
    own(Op::Synth, kSynthLane, c->synth_out);

    // The noise gate goes after each NAM block or designed pedal whose signal meets no later one (hiss
    // comes from the amp, and reverb tails and echoes after it stay untouched), or on the input when
    // nothing does.
    auto rings_on = [](const Block* b) { return b->kind == Block::Ir || b->echoes; };
    auto feeds_nam = [&](size_t k, int lane) {
      bool in[kLanes] = {};
      in[lane] = true;
      for (size_t j = k + 1; j < c->ops.size(); ++j)
      {
        const Op& o = c->ops[j];
        switch (o.k)
        {
        case Op::Copy:
        case Op::Mix:
        case Op::Sum:
          if (in[o.a])
            in[o.b] = true;
          break;
        case Op::In:
        case Op::Drums:
        case Op::Synth:
          in[o.a] = false;
          break;
        case Op::Run:
          if (in[o.a] && !rings_on(o.blk))
            return true;
          break;
        default:
          break;
        }
      }
      return false;
    };
    std::vector<Op> gated;
    for (size_t k = 0; k < c->ops.size(); ++k)
    {
      const Op& o = c->ops[k];
      gated.push_back(o);
      const bool source = o.k == Op::In || (o.k == Op::Run && !rings_on(o.blk));
      // The gate listens to the guitar: it never touches the drums' chain or the synth's.
      if (source && !own_chain(o.a) && !feeds_nam(k, o.a))
      {
        Op gop;
        gop.k = Op::Gate;
        gop.a = o.a;
        gated.push_back(gop);
      }
    }
    c->ops = std::move(gated);
    return c;
  }

  // UI thread: hand the current grid to the audio thread.
  void publish_chain()
  {
    sort_blocks();
    publish(chain, compile());
  }
};

Engine* g = nullptr;

void midi_load(Engine& e);
void audio_prefs_load(Engine& e);

std::mutex midi_in_mu;
std::atomic<bool> midi_deaf{false}; // while another engine stands in for the app's (writing a file)

ma_result open_encoder(const std::string& path, const ma_encoder_config& cfg, ma_encoder& enc)
{
#ifdef _WIN32
  return ma_encoder_init_file_w(to_path(path).c_str(), &cfg, &enc);
#else
  return ma_encoder_init_file(path.c_str(), &cfg, &enc);
#endif
}

void set_error(const std::string& msg)
{
  if (g)
    g->error = namb_paths::message(msg);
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
#elif defined(__x86_64__) || defined(_M_X64)
  _mm_setcsr(_mm_getcsr() | 0x8040); // flush to zero, denormals are zero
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
#ifdef _WIN32
  const auto slash = path.find_last_of("/\\"); // a path from a file window has these
#else
  const auto slash = path.find_last_of('/');
#endif
  std::string b = slash == std::string::npos ? path : path.substr(slash + 1);
  const auto dot = b.find_last_of('.');
  return dot == std::string::npos ? b : b.substr(0, dot);
}

std::unique_ptr<nam::DSP> load_dsp(const std::string& path, nam::dspData& data)
{
  auto dsp = nam::get_dsp(to_path(path), data);
  if (!dsp)
    throw std::runtime_error("the file did not produce a model");
  dsp->Reset(kRate, kMaxBlock); // allocates and prewarms, here on the UI thread
  return dsp;
}

std::unique_ptr<DiBuffer> decode_mono(const std::string& path)
{
  ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 1, ma_uint32(kRate));
  ma_decoder dec;
  if (namb_drums::open_decoder(path, cfg, dec) != MA_SUCCESS)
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

std::string home_dir() { return namb_paths::home(); }

std::string read_file(const std::string& path);

// A block that plays a design. Its knobs start where the design has them.
BlockPtr make_pedal(const std::string& text)
{
  const namb_circuit::Design d = namb_circuit::parse(text);
  auto b = std::make_shared<Block>();
  b->kind = Block::Pedal;
  b->design = namb_circuit::write(d);
  b->name = d.name.empty() ? "Pedal" : d.name;
  b->gear = "pedal";
  b->meta = "color=" + std::to_string(d.color) + "\n";
  for (const auto& p : d.parts)
    b->echoes = b->echoes || p.kind == namb_circuit::Kind::Delay || p.kind == namb_circuit::Kind::Reverb;
  for (const auto& p : d.parts)
    if (p.knob >= 0)
    {
      b->params[NAMB_B_KNOB + p.knob] = p.pos;
      b->meta += "knob" + std::to_string(p.knob) + "=" + (p.kind == namb_circuit::Kind::Switch ? "s" : "k") + clean(p.label) + "\n";
    }
  b->dsp = std::make_shared<PedalDsp>(d, &b->params[NAMB_B_KNOB]);
  b->prime();
  return b;
}

// Its design with the knobs where they are now.
std::string pedal_text(const Block& b)
{
  namb_circuit::Design d = namb_circuit::parse(b.design);
  for (auto& p : d.parts)
    if (p.knob >= 0)
      p.pos = std::clamp(b.p(NAMB_B_KNOB + p.knob), 0.0, 10.0);
  return namb_circuit::write(d);
}

const char* kind_name(const Block& b) { return b.kind == Block::Ir ? "ir" : b.kind == Block::Pedal ? "pedal" : "nam"; }

// Loads a .nam capture, a .wav IR or a .nbpedal design into a ready block.
BlockPtr make_block(const std::string& file)
{
  if (ends_with(lower(file), ".nbpedal"))
    return make_pedal(read_file(file));
  auto b = std::make_shared<Block>();
  std::error_code ec;
  const auto abs = std::filesystem::absolute(to_path(file), ec);
  b->file = ec ? file : to_utf8(abs.lexically_normal());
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
    const std::vector<float> w = nam::detail::load_wav_ir(to_path(file), rate, channels);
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
  s += std::string("kind=") + kind_name(b) + "\n";
  s += "name=" + clean(b.name) + "\n";
  if (!b.title.empty())
    s += "title=" + clean(b.title) + "\n";
  if (!b.gear.empty())
    s += "gear=" + clean(b.gear) + "\n";
  s += "file=" + clean(b.file) + "\n";
  s += "uid=" + std::to_string(b.uid) + "\n";
  s += "row=" + std::to_string(b.row) + "\ncol=" + std::to_string(b.col) + "\n";
  s += std::string("live=") + (b.live ? "1" : "0") + "\n";
  if (!b.image.empty())
    s += "image=" + clean(b.image) + "\n";
  if (b.tone_id > 0)
    s += "tone_id=" + std::to_string(b.tone_id) + "\n";
  if (!b.creator.empty())
    s += "creator=" + clean(b.creator) + "\n";
  if (b.kind == Block::Ir)
    s += std::string("long=") + (b.ir_long ? "1" : "0") + "\n";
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
  std::ifstream f(to_path(path), std::ios::binary);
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
  std::string pedal; // a designed pedal's text, in place of a file
  std::string file, title, gear, image, creator;
  long long tone_id = 0;
  int row = -1, col = -1; // grid slot; -1 places it after the previous block
  double enabled = 1, in_db = 0, out_db = 0, mix = 1, normalize = 1;
  std::vector<std::pair<int, double>> voice; // voicing settings, from a NAM Blood preset
};

struct Preset
{
  std::string name;
  std::vector<PresetBlock> blocks;
  std::vector<std::pair<int, double>> params;
  std::vector<std::pair<int, double>> route;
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
  const std::string dir = namb_paths::music() + "/Imported/" + safe_name(out.name);
  std::filesystem::create_directories(to_path(dir));

  // The plugin's chain: head blocks, then (when branched) a left and a right branch that meet
  // at the end. Head and left go on row 1, the right branch on row 2 from the split.
  const VTree* snap = root.child("ChainSnapshot");
  const bool branched = snap && snap->num("branched", 0) > 0.5;
  int row = 0, col = 0;
  auto take = [&](const VTree* list) {
    if (!list)
      return;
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
        if (j.contains("images") && j["images"].is_array() && !j["images"].empty() && j["images"][0].is_string())
          pb.image = j["images"][0].get<std::string>();
        if (j.contains("id") && j["id"].is_number_integer())
          pb.tone_id = j["id"].get<long long>();
        if (j.contains("user") && j["user"].is_object())
          pb.creator = json_str(j["user"], "username");
      }
      catch (...)
      {
      }
      const std::string stem = safe_name((pb.title.empty() ? type : pb.title) + " " + std::to_string((long long)model_id));
      pb.file = dir + "/" + stem + (wav ? ".wav" : ".nam");
      std::ofstream f(to_path(pb.file), std::ios::binary | std::ios::trunc);
      f.write(blob.data(), std::streamsize(blob.size()));
      if (!f)
        throw std::runtime_error("could not write " + pb.file);
      pb.enabled = b.num("enabled", 1);
      pb.normalize = b.num("normalize", 1);
      pb.in_db = t3k_level_db(b.num("inputGain", 0.5));
      pb.out_db = t3k_level_db(b.num("outputGain", 0.5));
      pb.mix = b.num("mix", 1);
      if (col >= NAMB_COLS)
        break; // more than a row holds
      pb.row = row;
      pb.col = col++;
      out.blocks.push_back(pb);
    }
  };
  if (snap)
  {
    take(snap->child("HeadChainBlocks"));
    const int split = col;
    take(snap->child("ChainBlocks"));
    if (branched)
    {
      const int left_end = col;
      row = 1;
      col = split;
      take(snap->child("RightChainBlocks"));
      const int right_end = col;
      row = 0;
      col = std::max(left_end, right_end);
      out.route.push_back({NAMB_R_SPLIT_A, double(std::min(split, NAMB_COLS - 1))});
      out.route.push_back({NAMB_R_MERGE_A, double(col)});
      take(snap->child("TailChainBlocks"));
    }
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
      else if (id == "chainPanLeft" && snap && snap->num("stereoEnabled", 0) > 0.5) out.route.push_back({NAMB_R_PAN + 0, v * 2 - 1});
      else if (id == "chainPanRight" && snap && snap->num("stereoEnabled", 0) > 0.5) out.route.push_back({NAMB_R_PAN + 1, v * 2 - 1});
      else if (id == "gateThreshold") gate_db = v;
    }
    out.params.push_back({NAMB_P_GATE_DB, gate_on > 0.5 ? std::max(gate_db, -99.0) : -100.0});
  }
  return out;
}

struct PresetParam
{
  std::string key;
  int id;
  double fallback; // what a preset without it gets (NAN keeps the current value)
};

// The rig's settings a preset keeps. The EQ's are named eq_mode and eq1_on .. eq10_q.
const std::vector<PresetParam>& preset_params()
{
  static const std::vector<PresetParam> list = [] {
    std::vector<PresetParam> v = {
      {"input_db", NAMB_P_INPUT_DB, NAN}, {"output_db", NAMB_P_OUTPUT_DB, NAN}, {"gate_db", NAMB_P_GATE_DB, NAN},
      {"bass", NAMB_P_BASS, NAN},         {"mid", NAMB_P_MID, NAN},             {"treble", NAMB_P_TREBLE, NAN},
      {"tone_on", NAMB_P_TONE_ON, NAN},   {"bypass", NAMB_P_BYPASS, NAN},       {"eq_mode", NAMB_P_EQ_MODE, 0.0},
    };
    const char* fields[NAMB_EQ_FIELDS] = {"on", "hz", "db", "q", "type"};
    for (int b = 0; b < NAMB_EQ_BANDS; ++b)
      for (int f = 0; f < NAMB_EQ_FIELDS; ++f)
        v.push_back({"eq" + std::to_string(b + 1) + "_" + fields[f], NAMB_EQ_PARAM(b, f), kEqDefault[b][f]});
    return v;
  }();
  return list;
}

const struct
{
  const char* key;
  int id;
} kBlockParams[] = {
  {"enabled", NAMB_B_ENABLED}, {"input_db", NAMB_B_INPUT_DB}, {"output_db", NAMB_B_OUTPUT_DB},
  {"mix", NAMB_B_MIX},         {"normalize", NAMB_B_NORMALIZE}, {"bass", NAMB_B_BASS},
  {"mid", NAMB_B_MID},         {"treble", NAMB_B_TREBLE},       {"presence", NAMB_B_PRESENCE},
  {"tone", NAMB_B_TONE},       {"low_cut_hz", NAMB_B_LOW_CUT_HZ}, {"high_cut_hz", NAMB_B_HIGH_CUT_HZ},
  {"predelay_ms", NAMB_B_PREDELAY_MS},
};

const struct
{
  const char* key;
  int id;
} kRouteKeys[] = {
  {"level_db_1", NAMB_R_LEVEL_DB + 0}, {"level_db_2", NAMB_R_LEVEL_DB + 1}, {"level_db_3", NAMB_R_LEVEL_DB + 2},
  {"level_db_4", NAMB_R_LEVEL_DB + 3}, {"pan_1", NAMB_R_PAN + 0},             {"pan_2", NAMB_R_PAN + 1},
  {"pan_3", NAMB_R_PAN + 2},           {"pan_4", NAMB_R_PAN + 3},             {"split_a", NAMB_R_SPLIT_A},
  {"merge_a", NAMB_R_MERGE_A},         {"split_b", NAMB_R_SPLIT_B},           {"merge_b", NAMB_R_MERGE_B},
  {"parallel", NAMB_R_PARALLEL},
  {"split_type_a", NAMB_R_SPLIT_TYPE + 0}, {"split_type_b", NAMB_R_SPLIT_TYPE + 1},
  {"balance_a", NAMB_R_BALANCE + 0},       {"balance_b", NAMB_R_BALANCE + 1},
  {"xover_hz_a", NAMB_R_XOVER_HZ + 0},     {"xover_hz_b", NAMB_R_XOVER_HZ + 1},
  {"xover_swap_a", NAMB_R_XOVER_SWAP + 0}, {"xover_swap_b", NAMB_R_XOVER_SWAP + 1},
  {"phase_a", NAMB_R_PHASE + 0},           {"phase_b", NAMB_R_PHASE + 1},
};

std::string state_json(const std::string& name, bool rig_only = false);
void apply_preset(const Preset& pr, bool keep_own = false);
nlohmann::json drum_json(bool with_play);
void apply_drum_json(const nlohmann::json& j);
void save_drums_if_dirty();
void load_drums();
nlohmann::json synth_json(bool with_play);
void apply_synth_json(const nlohmann::json& j);
void save_synth_if_dirty();
void load_synth();
void synth_param_set(int part, int f, double was, double value);
// The parts share some of the synth's settings: those are the first part's.
int synth_id(int id)
{
  const int f = (id - NAMB_P_SYNTH) % NAMB_SY_STRIDE;
  return id >= NAMB_P_SYNTH && id < NAMB_P_COUNT && namb_synth::is_shared(f) ? NAMB_P_SYNTH + f : id;
}
void history_commit();
void history_saved();

Preset parse_json_text(const std::string& text, const std::string& fallback_name)
{
  const auto j = nlohmann::json::parse(text);
  if (!j.is_object() || j.value("format", "") != "namblood-preset")
    throw std::runtime_error("not a NAM Blood preset");
  Preset out;
  out.name = j.value("name", fallback_name);
  const bool has = j.contains("params") && j["params"].is_object();
  for (const auto& kp : preset_params())
    if (has && j["params"].contains(kp.key) && j["params"][kp.key].is_number())
      out.params.push_back({kp.id, j["params"][kp.key].get<double>()});
    else if (!std::isnan(kp.fallback))
      out.params.push_back({kp.id, kp.fallback}); // an older preset: the EQ starts flat
  if (j.contains("blocks") && j["blocks"].is_array())
    for (const auto& jb : j["blocks"])
    {
      PresetBlock pb;
      pb.file = jb.value("file", "");
      pb.pedal = jb.value("pedal", "");
      pb.title = jb.value("title", "");
      pb.image = jb.value("image", "");
      pb.tone_id = jb.value("tone_id", 0LL);
      pb.creator = jb.value("creator", "");
      pb.gear = jb.value("gear", "");
      pb.enabled = jb.value("enabled", 1.0);
      pb.in_db = jb.value("input_db", 0.0);
      pb.out_db = jb.value("output_db", 0.0);
      pb.mix = jb.value("mix", 1.0);
      pb.normalize = jb.value("normalize", 1.0);
      pb.row = jb.value("row", -1);
      pb.col = jb.value("col", -1);
      for (const auto& kp : kBlockParams)
        if (kp.id >= NAMB_B_BASS && jb.contains(kp.key) && jb[kp.key].is_number())
          pb.voice.push_back({kp.id, jb[kp.key].get<double>()});
      if ((!pb.file.empty() || !pb.pedal.empty()) && out.blocks.size() < NAMB_MAX_BLOCKS)
        out.blocks.push_back(pb);
    }
  if (j.contains("routing") && j["routing"].is_object())
    for (const auto& kr : kRouteKeys)
      if (j["routing"].contains(kr.key) && j["routing"][kr.key].is_number())
        out.route.push_back({kr.id, j["routing"][kr.key].get<double>()});
  return out;
}

Preset parse_json_preset(const std::string& path) { return parse_json_text(read_file(path), base_name(path)); }

void find_presets(const std::string& dir, std::vector<std::pair<std::string, std::string>>& out)
{
  std::error_code ec;
  if (!std::filesystem::is_directory(to_path(dir), ec))
    return;
  for (auto it = std::filesystem::recursive_directory_iterator(to_path(dir), ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
    if (it->is_regular_file(ec) && lower(to_utf8(it->path().extension())) == ".nbpreset")
      out.push_back({to_utf8(it->path().stem()), to_utf8(it->path())});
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
  load_drums();
  load_synth();
  midi_load(*g);
  audio_prefs_load(*g);
  namb_drum_sounds_reload();
  g->context_ok = ma_context_init(nullptr, 0, nullptr, &g->context) == MA_SUCCESS;
  if (!g->context_ok)
  {
    set_error("could not open the audio system");
    return -1;
  }
  scan_devices();
  return 0;
}

static void look_no_more();

void namb_shutdown(void)
{
  look_no_more();
  if (g == nullptr)
    return;
  save_drums_if_dirty();
  save_synth_if_dirty();
  namb_audio_stop();
  if (g->context_ok)
    ma_context_uninit(&g->context);
  delete g->chain.active;
  delete g->di.active;
  delete g->riff.active;
  delete g;
  g = nullptr;
}

uint64_t namb_last_error(uint8_t* buf, size_t cap) { return g ? copy_out(g->error, buf, cap) : 0; }

int32_t namb_chain_count(void) { return g ? int32_t(g->blocks.size()) : 0; }

// Puts block `b` at (row, col). If the slot holds a block, the blocks from there to the row's
// first free slot move one step right. Throws when the row has no room.
void place_new(const BlockPtr& b, int row, int col)
{
  if (!valid_slot(row, col))
    throw std::runtime_error("no such slot");
  if (g->at(row, col) != nullptr)
  {
    int free = -1;
    for (int c = col + 1; c < NAMB_COLS && free < 0; ++c)
      if (g->at(row, c) == nullptr)
        free = c;
    if (free < 0)
      throw std::runtime_error(row == NAMB_DRUM_ROW ? std::string("the drums' chain is full") : row == NAMB_SYNTH_ROW ? std::string("the synth's chain is full") : "row " + std::to_string(row + 1) + " is full");
    for (auto& x : g->blocks)
      if (x->row == row && x->col >= col && x->col < free)
        ++x->col;
  }
  b->row = row;
  b->col = col;
  g->blocks.push_back(b);
}

int32_t index_of(const Block* b)
{
  for (size_t i = 0; i < g->blocks.size(); ++i)
    if (g->blocks[i].get() == b)
      return int32_t(i);
  return -1;
}

int32_t namb_slot_insert(int32_t row, int32_t col, const uint8_t* path, size_t len)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  try
  {
    BlockPtr b = make_block(to_string(path, len));
    place_new(b, row, col);
    g->publish_chain();
    return index_of(b.get());
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not add the block: ") + ex.what());
    return -1;
  }
}

// ---- Pedals the player wires up

uint64_t namb_pedal_starters(uint8_t* buf, size_t cap)
{
  std::string s;
  for (const auto& p : namb_pedals::kStarters)
    s += std::string(p.name) + "\t" + p.about + "\t" + p.type + "\n";
  return copy_out(s, buf, cap);
}

uint64_t namb_pedal_starter(int32_t index, uint8_t* buf, size_t cap)
{
  if (index < 0 || index >= namb_pedals::kStarterCount)
    return 0;
  return copy_out(namb_pedals::kStarters[index].text, buf, cap);
}

int32_t namb_pedal_insert(int32_t row, int32_t col, const uint8_t* text, size_t len)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  try
  {
    BlockPtr b = make_pedal(to_string(text, len));
    place_new(b, row, col);
    g->publish_chain();
    return index_of(b.get());
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not add the pedal: ") + ex.what());
    return -1;
  }
}

uint64_t namb_pedal_text(int32_t index, uint8_t* buf, size_t cap)
{
  if (!g || index < 0 || size_t(index) >= g->blocks.size() || g->blocks[size_t(index)]->kind != Block::Pedal)
    return 0;
  return copy_out(pedal_text(*g->blocks[size_t(index)]), buf, cap);
}

void namb_pedal_watch(int32_t index)
{
  if (!g)
    return;
  g->scope.uid = index >= 0 && size_t(index) < g->blocks.size() ? g->blocks[size_t(index)]->uid : 0;
  namb_link_note(NAMB_LINK_WATCH, index, 0, 0.0);
}

uint64_t namb_pedal_live(uint8_t* buf, size_t cap)
{
  const int64_t remote = namb_link_remote_live(buf, cap);
  if (remote >= 0)
    return uint64_t(remote);
  return g ? copy_out(g->scope.read(kRate, namb_circuit::kVolts), buf, cap) : 0;
}

// Any one thread, as long as the instance lives.
uint64_t namb_instance_pedal_live(void* inst, uint8_t* buf, size_t cap)
{
  auto* e = static_cast<Engine*>(inst);
  return e != nullptr && e->scope.uid.load() != 0 ? copy_out(e->scope.read(kRate, namb_circuit::kVolts), buf, cap) : 0;
}

int32_t namb_pedal_set(int32_t index, const uint8_t* text, size_t len)
{
  if (!g || index < 0 || size_t(index) >= g->blocks.size() || g->blocks[size_t(index)]->kind != Block::Pedal)
  {
    set_error("No such pedal.");
    return -1;
  }
  try
  {
    const Block& old = *g->blocks[size_t(index)];
    BlockPtr b = make_pedal(to_string(text, len));
    if (b->design == old.design)
      return 0;
    for (int i = 0; i < NAMB_B_KNOB; ++i)
      b->params[i] = old.p(i);
    b->uid = old.uid;
    b->row = old.row;
    b->col = old.col;
    b->prime();
    g->blocks[size_t(index)] = b;
    g->publish_chain();
    namb_link_note(NAMB_LINK_PEDAL, index, 0, 0.0);
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not change the pedal: ") + ex.what());
    return -1;
  }
}

static std::string examined(const std::string& text)
{
  std::string s;
  char num[32];
  auto put = [&](double v) {
    std::snprintf(num, sizeof num, "\t%.4g", v);
    s += num;
  };
  try
  {
    const namb_circuit::Design d = namb_circuit::parse(text);
    const namb_circuit::Report r = namb_circuit::examine(d, kRate);
    s += std::string("playable\t") + (r.playable ? "1" : "0") + "\nload";
    put(r.load);
    s += "\n";
    for (const auto& m : r.messages)
      s += std::string(m.error ? "error" : "note") + "\t" + std::to_string(m.part) + "\t" + m.text + "\n";
    auto list = [&](const char* name, const std::vector<double>& v) {
      if (v.empty())
        return;
      s += name;
      for (double x : v)
        put(x);
      s += "\n";
    };
    list("curve", r.response);
    list("in", r.wave_in);
    list("out", r.wave_out);
    for (const auto& e : r.echoes)
    {
      s += "echo\t" + std::to_string(e.part);
      put(e.ms);
      s += "\n";
    }
    for (const auto& w : r.sways)
    {
      s += "sway\t" + std::to_string(w.part);
      put(w.hz);
      s += "\n";
    }
    for (const auto& t : r.tails)
    {
      s += "tail\t" + std::to_string(t.part);
      put(t.seconds);
      s += "\n";
    }
    for (size_t i = 0; i < d.parts.size() && i < r.pin_volts.size(); ++i)
      for (int k = 0; k < namb_circuit::info(d.parts[i].kind).pins; ++k)
        if (const double v = r.pin_volts[i][size_t(k)]; std::isfinite(v))
        {
          s += "volt\t" + std::to_string(d.parts[i].id) + "\t" + std::to_string(k);
          put(v);
          s += "\n";
        }
  }
  catch (const std::exception& ex)
  {
    s = std::string("playable\t0\nerror\t0\t") + ex.what() + "\n";
  }
  return s;
}

uint64_t namb_pedal_examine(const uint8_t* text, size_t len, uint8_t* buf, size_t cap) { return copy_out(examined(to_string(text, len)), buf, cap); }

namespace
{
// Tries pedals out one at a time, so the window never waits for it.
struct Looker
{
  std::mutex m;
  std::condition_variable cv;
  std::string want, done;
  bool wants = false, busy = false, ready = false, started = false;
  uint64_t round = 0;

  void run()
  {
    std::unique_lock<std::mutex> lock(m);
    for (;;)
    {
      cv.wait(lock, [&] { return wants; });
      const std::string text = std::move(want);
      const uint64_t mine = round;
      wants = false;
      busy = true;
      lock.unlock();
      std::string s = examined(text);
      lock.lock();
      busy = false;
      if (mine == round)
      {
        done = std::move(s);
        ready = true;
      }
      cv.notify_all();
    }
  }

  // Never taken apart: its thread waits in it until the program ends.
  static Looker& one()
  {
    static Looker* const l = new Looker();
    return *l;
  }
};
} // namespace

// The program is ending: a try under way still uses what is about to go.
static void look_no_more()
{
  Looker& l = Looker::one();
  std::unique_lock<std::mutex> lock(l.m);
  l.wants = false;
  l.cv.wait(lock, [&] { return !l.busy; });
}

void namb_pedal_look(const uint8_t* text, size_t len, int32_t fresh)
{
  Looker& l = Looker::one();
  const std::lock_guard<std::mutex> lock(l.m);
  l.want = to_string(text, len);
  l.wants = true;
  if (fresh != 0)
  {
    ++l.round;
    l.ready = false;
  }
  if (!l.started)
  {
    l.started = true;
    // However the program ends, a try under way is over before what it reads is taken apart.
    (void)namb_circuit::kinds();
    std::atexit(look_no_more);
    std::thread([&l] { l.run(); }).detach();
  }
  l.cv.notify_all();
}

uint64_t namb_pedal_looked(uint8_t* buf, size_t cap)
{
  Looker& l = Looker::one();
  const std::lock_guard<std::mutex> lock(l.m);
  if (!l.ready)
    return 0;
  l.ready = false;
  return copy_out(l.done, buf, cap);
}

uint64_t namb_pedal_read(const uint8_t* path, size_t len, uint8_t* buf, size_t cap)
{
  try
  {
    return copy_out(namb_circuit::write(namb_circuit::parse(read_file(to_string(path, len)))), buf, cap);
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not open the pedal: ") + ex.what());
    return 0;
  }
}

uint64_t namb_pedal_files(uint8_t* buf, size_t cap)
{
  std::vector<std::pair<std::string, std::string>> found;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(to_path(namb_paths::music() + "/Pedals"), ec), end; !ec && it != end; it.increment(ec))
    if (it->is_regular_file(ec) && lower(to_utf8(it->path().extension())) == ".nbpedal")
      found.push_back({clean(to_utf8(it->path().stem())), to_utf8(it->path())});
  std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return lower(a.first) < lower(b.first); });
  std::string s;
  for (const auto& [name, path] : found)
    s += name + "\t" + path + "\n";
  return copy_out(s, buf, cap);
}

// The player's own pedals live here.
static std::string pedals_dir()
{
  const std::string dir = namb_paths::music() + "/Pedals";
  std::filesystem::create_directories(to_path(dir));
  return dir;
}

// The file a pedal called `name` is kept in; no system takes these in a file's name. The window's
// `pd_file_stem` says the same.
static std::string pedal_file(std::string name)
{
  for (char& c : name)
    if (std::string("/:\\*?\"<>|").find(c) != std::string::npos)
      c = '-';
  return (name.empty() ? "Untitled" : name) + ".nbpedal";
}

// Written beside it first, so a full disk never leaves half a pedal in place of a whole one.
static void write_pedal(const namb_circuit::Design& d, const std::string& path)
{
  const std::string tmp = path + ".tmp";
  std::ofstream f(to_path(tmp), std::ios::trunc | std::ios::binary);
  f << namb_circuit::write(d);
  f.close();
  std::error_code ec;
  if (f)
    std::filesystem::rename(to_path(tmp), to_path(path), ec);
  if (!f || ec)
  {
    std::error_code gone;
    std::filesystem::remove(to_path(tmp), gone);
    throw std::runtime_error("could not write " + path);
  }
}

int32_t namb_pedal_export(const uint8_t* text, size_t len, const uint8_t* path, size_t path_len)
{
  try
  {
    const namb_circuit::Design d = namb_circuit::parse(to_string(text, len));
    std::string to = to_string(path, path_len);
    if (!ends_with(lower(to), ".nbpedal"))
    {
      to += ".nbpedal";
      std::error_code ec;
      if (std::filesystem::exists(to_path(to), ec)) // the dialog asked about another name
        throw std::runtime_error(base_name(to) + " is already there. Pick another name");
    }
    write_pedal(d, to);
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not export the pedal: ") + ex.what() + ".");
    return -1;
  }
}

uint64_t namb_pedal_import(const uint8_t* path, size_t len, uint8_t* buf, size_t cap)
{
  const std::string from = to_string(path, len);
  try
  {
    std::error_code ec;
    if (const auto size = std::filesystem::file_size(to_path(from), ec); !ec && size > (1u << 20))
      throw std::runtime_error("not a NAM Blood pedal");
    namb_circuit::Design d = namb_circuit::parse(read_file(from));
    if (d.name.empty())
      d.name = to_utf8(to_path(from).stem());
    const std::string dir = pedals_dir(), name = d.name;
    for (int n = 1; n < 1000; ++n)
    {
      if (n > 1)
        d.name = namb_circuit::cut(name, 34) + " " + std::to_string(n); // the window shows 40 letters
      const std::string to = dir + "/" + pedal_file(d.name);
      if (!std::filesystem::exists(to_path(to), ec))
      {
        write_pedal(d, to);
        return copy_out(to, buf, cap);
      }
      bool same = false;
      try
      {
        same = namb_circuit::write(namb_circuit::parse(read_file(to))) == namb_circuit::write(d);
      }
      catch (const std::exception&) // whatever that is, it stays
      {
      }
      if (same)
        return copy_out(to, buf, cap);
    }
    throw std::runtime_error("there are too many pedals called " + name);
  }
  catch (const std::exception& ex)
  {
    set_error("Could not import " + base_name(from) + ": " + ex.what() + ".");
    return 0;
  }
}

int32_t namb_pedal_save(const uint8_t* text, size_t len)
{
  try
  {
    const namb_circuit::Design d = namb_circuit::parse(to_string(text, len));
    write_pedal(d, pedals_dir() + "/" + pedal_file(d.name));
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not save the pedal: ") + ex.what());
    return -1;
  }
}

int32_t namb_chain_insert(int32_t index, const uint8_t* path, size_t len)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  if (index >= 0 && size_t(index) < g->blocks.size())
  {
    const Block& at = *g->blocks[size_t(index)];
    return namb_slot_insert(at.row, at.col, path, len);
  }
  // Append: after the last block of row 1, else the first free slot.
  int col = 0;
  for (const auto& b : g->blocks)
    if (b->row == 0)
      col = std::max(col, b->col + 1);
  if (col < NAMB_COLS)
    return namb_slot_insert(0, col, path, len);
  for (int slot = 0; slot < NAMB_ROWS * NAMB_COLS; ++slot)
    if (g->at(slot / NAMB_COLS, slot % NAMB_COLS) == nullptr)
      return namb_slot_insert(slot / NAMB_COLS, slot % NAMB_COLS, path, len);
  set_error("The grid is full: remove a block first.");
  return -1;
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
    for (int i = 0; i < (b->kind == Block::Pedal ? int(NAMB_B_KNOB) : int(NAMB_B_COUNT)); ++i)
      b->params[i] = old.p(i);
    b->row = old.row;
    b->col = old.col;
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

int32_t namb_block_place(int32_t index, int32_t row, int32_t col)
{
  if (!g || index < 0 || size_t(index) >= g->blocks.size() || !valid_slot(row, col))
    return -1;
  Block* b = g->blocks[size_t(index)].get();
  if (Block* other = g->at(row, col); other != nullptr && other != b)
  {
    other->row = b->row;
    other->col = b->col;
  }
  b->row = row;
  b->col = col;
  g->publish_chain();
  return index_of(b);
}

int32_t namb_chain_move(int32_t from, int32_t to)
{
  if (!g || from < 0 || to < 0 || size_t(from) >= g->blocks.size() || size_t(to) >= g->blocks.size())
    return -1;
  const Block& target = *g->blocks[size_t(to)];
  return namb_block_place(from, target.row, target.col) < 0 ? -1 : 0;
}

void namb_route_set(int32_t id, double value)
{
  if (!g || id < 0 || id >= NAMB_R_COUNT || !std::isfinite(value))
    return;
  const double before = g->r(id);
  g->route[id].store(value, std::memory_order_relaxed);
  namb_link_note(NAMB_LINK_ROUTE, id, 0, value);
  // Splits, merges and the path mode change the plan; the rest is read live.
  if (id >= NAMB_R_SPLIT_A && id <= NAMB_R_PARALLEL && before != value)
    g->publish_chain();
}

double namb_route_get(int32_t id)
{
  if (!g || id < 0 || id >= NAMB_R_COUNT)
    return 0.0;
  if (id == NAMB_R_SPLIT_A || id == NAMB_R_MERGE_A || id == NAMB_R_SPLIT_B || id == NAMB_R_MERGE_B)
  {
    int sp = 0, m = 0;
    g->pair_cols(id <= NAMB_R_MERGE_A ? 0 : 1, sp, m);
    return (id == NAMB_R_SPLIT_A || id == NAMB_R_SPLIT_B) ? sp : m;
  }
  return g->r(id);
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
  namb_link_note(NAMB_LINK_BLOCK, index, param, value);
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

void namb_block_image(int32_t index, const uint8_t* url, size_t url_len)
{
  if (!g || index < 0 || size_t(index) >= g->blocks.size())
    return;
  const std::string u = to_string(url, url_len);
  g->blocks[size_t(index)]->image = u.rfind("https://", 0) == 0 ? u : "";
}

void namb_block_source(int32_t index, int64_t tone_id, const uint8_t* creator, size_t creator_len)
{
  if (!g || index < 0 || size_t(index) >= g->blocks.size())
    return;
  Block& b = *g->blocks[size_t(index)];
  b.tone_id = tone_id > 0 ? tone_id : 0;
  b.creator = to_string(creator, creator_len);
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
    const std::string out = to_string(path, len);
    std::ofstream f(to_path(out), std::ios::trunc);
    f << state_json(to_string(name, name_len), true) << "\n";
    if (!f)
      throw std::runtime_error("could not write " + out);
    g->preset_name = to_string(name, name_len);
    history_saved();
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not save the preset: ") + ex.what());
    return -1;
  }
}

} // extern "C"

namespace
{
// The whole rig (settings, blocks, routing) as preset JSON. `rig_only` leaves out the drums'
// chain: a saved preset is a guitar rig.
std::string state_json(const std::string& name, bool rig_only)
{
  {
    nlohmann::json j;
    j["format"] = "namblood-preset";
    j["version"] = 1;
    j["name"] = name;
    for (const auto& kp : preset_params())
      j["params"][kp.key] = g->p(kp.id);
    j["blocks"] = nlohmann::json::array();
    for (const auto& b : g->blocks)
    {
      if (rig_only && own_chain(b->row))
        continue;
      nlohmann::json jb;
      jb["file"] = b->file;
      jb["kind"] = kind_name(*b);
      jb["title"] = b->title;
      jb["gear"] = b->gear;
      if (!b->image.empty())
        jb["image"] = b->image;
      if (b->tone_id > 0)
        jb["tone_id"] = b->tone_id;
      if (!b->creator.empty())
        jb["creator"] = b->creator;
      for (const auto& kp : kBlockParams)
        jb[kp.key] = b->p(kp.id);
      if (b->kind == Block::Pedal) // the whole pedal goes along, so a shared preset plays
        jb["pedal"] = pedal_text(*b);
      jb["row"] = b->row;
      jb["col"] = b->col;
      j["blocks"].push_back(jb);
    }
    for (const auto& kr : kRouteKeys)
      j["routing"][kr.key] = g->r(kr.id);
    return j.dump(2);
  }
}

} // namespace

extern "C" {

int32_t namb_preset_load(const uint8_t* path, size_t len)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  const std::string file = to_string(path, len);
  try
  {
    const bool t3k = ends_with(lower(file), ".t3kpreset") || read_file(file).compare(0, 4, "T3KH") == 0;
    const Preset pr = t3k ? parse_t3k_preset(file) : parse_json_preset(file);
    history_commit();
    apply_preset(pr, true);
    g->preset_name = pr.name;
    history_saved();
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not load the preset: ") + ex.what());
    return -1;
  }
}

} // extern "C"

namespace
{
// Replaces the rig with `pr`. Models already loaded for the current blocks are reused.
// `keep_own`: the drums' and the synth's chains stay as they are (loading a preset changes the guitar rig only).
void apply_preset(const Preset& pr_in, bool keep_own)
{
  {
    Preset pr = pr_in;
    std::vector<BlockPtr> own_chains;
    if (keep_own)
    {
      pr.blocks.erase(std::remove_if(pr.blocks.begin(), pr.blocks.end(), [](const PresetBlock& pb) { return own_chain(pb.row); }),
                      pr.blocks.end());
      for (const auto& b : g->blocks)
        if (own_chain(b->row))
          own_chains.push_back(b);
    }
    // Blocks already loaded are reused (same model, same uid, so the UI can animate them back).
    // A pedal counts as the same when its circuit is, wherever its knobs are.
    const std::string kPedalKey = "\npedal\n";
    auto shape = [](const std::string& text) {
      namb_circuit::Design d = namb_circuit::parse(text);
      for (auto& p : d.parts)
        if (p.knob >= 0)
          p.pos = 0;
      return namb_circuit::write(d);
    };
    std::multimap<std::string, BlockPtr> have;
    for (const auto& b : g->blocks)
      if (!(keep_own && own_chain(b->row)))
        have.emplace(b->kind == Block::Pedal ? kPedalKey + shape(b->design) : b->file, b);
    std::vector<BlockPtr> next;
    for (const auto& pb : pr.blocks)
    {
      BlockPtr b;
      try
      {
        auto it = have.find(pb.pedal.empty() ? pb.file : kPedalKey + shape(pb.pedal));
        if (it != have.end() && it->second)
        {
          b = it->second;
          have.erase(it);
          if (!pb.pedal.empty())
            for (const auto& p : namb_circuit::parse(pb.pedal).parts)
              if (p.knob >= 0)
                b->params[NAMB_B_KNOB + p.knob] = p.pos;
        }
        else if (!pb.pedal.empty())
        {
          b = make_pedal(pb.pedal);
          // Undoing a change to a pedal: to the window it is still the same one.
          for (const auto& old : g->blocks)
            if (old->kind == Block::Pedal && old->row == pb.row && old->col == pb.col)
              b->uid = old->uid;
        }
        else
          b = make_block(pb.file);
      }
      catch (const std::exception& ex)
      {
        throw std::runtime_error((pb.pedal.empty() ? base_name(pb.file) : std::string("a pedal")) + ": " + ex.what());
      }
      b->title = pb.title;
      b->image = pb.image.rfind("https://", 0) == 0 ? pb.image : "";
      b->tone_id = pb.tone_id;
      b->creator = pb.creator;
      b->gear = pb.gear;
      set_ir_length(*b);
      b->params[NAMB_B_ENABLED] = pb.enabled;
      b->params[NAMB_B_INPUT_DB] = std::clamp(pb.in_db, -24.0, 24.0);
      b->params[NAMB_B_OUTPUT_DB] = std::clamp(pb.out_db, -24.0, 24.0);
      b->params[NAMB_B_MIX] = std::clamp(pb.mix, 0.0, 1.0);
      b->params[NAMB_B_NORMALIZE] = pb.normalize;
      for (const auto& [id, v] : pb.voice)
        if (std::isfinite(v))
          b->params[id] = v;
      b->prime();
      next.push_back(b);
    }
    // Slots: as saved, else the next free one after the previous block.
    std::vector<bool> used(kLanes * NAMB_COLS, false);
    for (const auto& b : own_chains)
      used[size_t(b->row * NAMB_COLS + b->col)] = true;
    int cursor = 0;
    for (size_t i = 0; i < next.size(); ++i)
    {
      const PresetBlock& pb = pr.blocks[i];
      int slot = -1;
      if (valid_slot(pb.row, pb.col) && !used[size_t(pb.row * NAMB_COLS + pb.col)])
        slot = pb.row * NAMB_COLS + pb.col;
      for (int k = cursor; slot < 0 && k < NAMB_ROWS * NAMB_COLS; ++k)
        if (!used[size_t(k)])
          slot = k;
      if (slot < 0)
        break;
      used[size_t(slot)] = true;
      cursor = slot + 1;
      next[i]->row = slot / NAMB_COLS;
      next[i]->col = slot % NAMB_COLS;
    }
    for (const auto& [id, v] : pr.params)
      if (std::isfinite(v))
        g->params[id].store(v, std::memory_order_relaxed);
    g->reset_route();
    for (const auto& [id, v] : pr.route)
      if (std::isfinite(v) && id >= 0 && id < NAMB_R_COUNT)
        g->route[id].store(v, std::memory_order_relaxed);
    next.insert(next.end(), own_chains.begin(), own_chains.end());
    g->blocks = std::move(next);
    g->publish_chain();
  }
}

constexpr size_t kHistoryMax = 50;

void history_commit()
{
  save_drums_if_dirty();
  if (!g)
    return;
  const std::string now = state_json(g->preset_name);
  if (!g->h_started)
  {
    g->h_committed = g->h_saved = now;
    g->h_saved_rig = state_json(g->preset_name, true);
    g->h_dirty = false;
    g->h_started = true;
    return;
  }
  if (now == g->h_committed)
    return;
  g->h_dirty = state_json(g->preset_name, true) != g->h_saved_rig;
  g->h_undo.push_back(g->h_committed);
  if (g->h_undo.size() > kHistoryMax)
    g->h_undo.erase(g->h_undo.begin());
  g->h_redo.clear();
  g->h_committed = now;
  namb_link_note(NAMB_LINK_STATE, 0, 0, 0.0);
}

void history_saved()
{
  if (!g)
    return;
  g->h_committed = g->h_saved = state_json(g->preset_name);
  g->h_saved_rig = state_json(g->preset_name, true);
  g->h_dirty = false;
  g->h_started = true;
  namb_link_note(NAMB_LINK_STATE, 0, 0, 0.0);
}

int32_t history_step(std::vector<std::string>& from, std::vector<std::string>& to)
{
  if (!g || from.empty())
    return 1;
  try
  {
    history_commit();
    const std::string target = from.back();
    from.pop_back();
    const std::string name = g->preset_name;
    apply_preset(parse_json_text(target, name));
    g->preset_name = name;
    to.push_back(g->h_committed);
    g->h_committed = target;
    g->h_dirty = state_json(g->preset_name, true) != g->h_saved_rig;
    namb_link_note(NAMB_LINK_STATE, 0, 0, 0.0);
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not undo: ") + ex.what());
    return -1;
  }
}

} // namespace

extern "C" {

void namb_history_commit(void) { history_commit(); }

} // extern "C"

#if defined(__APPLE__)
// The Objective-C runtime, declared here: its headers define YES and NO, which NAM uses as names.
extern "C" void* objc_getClass(const char* name);
extern "C" void* sel_registerName(const char* name);
extern "C" void objc_msgSend(void);

extern "C" {

// The top bar moves the window, as a title bar does: the app draws over the real one. Phase 0
// starts a drag at the mouse, 1 follows it, 2 ends it. Twice in a row without moving is a
// double-click, which zooms the window. Main thread only. Screen positions, so the window moving under the mouse does not matter.
int32_t namb_window_drag(int32_t phase)
{
  struct Point { double x, y; };
  using Msg0 = void* (*)(void*, void*);
  using MsgPt = Point (*)(void*, void*);
  using MsgSetPt = void (*)(void*, void*, Point);
  using MsgObj = void (*)(void*, void*, void*);
  using MsgU = unsigned long (*)(void*, void*);
  using MsgAt = void* (*)(void*, void*, unsigned long);
  static Point start_mouse{}, start_origin{};
  static bool dragging = false, moved = false;
  void* app = reinterpret_cast<Msg0>(objc_msgSend)(objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
  if (!app)
    return 0;
  void* w = reinterpret_cast<Msg0>(objc_msgSend)(app, sel_registerName("mainWindow"));
  if (!w)
  {
    void* wins = reinterpret_cast<Msg0>(objc_msgSend)(app, sel_registerName("windows"));
    if (wins && reinterpret_cast<MsgU>(objc_msgSend)(wins, sel_registerName("count")) > 0)
      w = reinterpret_cast<MsgAt>(objc_msgSend)(wins, sel_registerName("objectAtIndex:"), 0);
  }
  if (!w)
    return 0;
  // +[NSEvent mouseLocation] is in screen points, y up; so is a window's frame origin.
  const Point mouse = reinterpret_cast<MsgPt>(objc_msgSend)(objc_getClass("NSEvent"), sel_registerName("mouseLocation"));
  if (phase == 0)
  {
    // -[NSWindow frame] comes back in registers (an all-double struct on arm64).
    struct Rect { double x, y, w, h; };
    using MsgRect = Rect (*)(void*, void*);
    const Rect f = reinterpret_cast<MsgRect>(objc_msgSend)(w, sel_registerName("frame"));
    start_mouse = mouse;
    start_origin = {f.x, f.y};
    dragging = true;
    moved = false;
    return 1;
  }
  if (!dragging)
    return 0;
  // A hand wobbles as it clicks: the window stays put until this is clearly a drag, and starts
  // from there without a jump.
  const auto near = [&](const Point& p) { return std::abs(mouse.x - p.x) + std::abs(mouse.y - p.y) < 5.0; };
  if (!moved && !near(start_mouse))
  {
    moved = true;
    start_mouse = mouse;
  }
  if (moved)
    reinterpret_cast<MsgSetPt>(objc_msgSend)(w, sel_registerName("setFrameOrigin:"),
                                            Point{start_origin.x + mouse.x - start_mouse.x, start_origin.y + mouse.y - start_mouse.y});
  if (phase != 2)
    return 1;
  dragging = false;
  // Let go where it was pressed, that was a click, and two of them do what a title bar's do.
  using MsgD = double (*)(void*, void*);
  using MsgStr = void* (*)(void*, void*, const char*);
  using MsgFor = void* (*)(void*, void*, void*);
  static Point last_mouse{};
  static double last_click = -1e9;
  if (moved)
  {
    last_click = -1e9;
    return 1;
  }
  const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  const double most = reinterpret_cast<MsgD>(objc_msgSend)(objc_getClass("NSEvent"), sel_registerName("doubleClickInterval"));
  const bool twice = now - last_click < most && near(last_mouse);
  last_click = twice ? -1e9 : now;
  last_mouse = mouse;
  if (!twice)
    return 1;
  // What the player chose in System Settings, Desktop & Dock; unset, it is zoom.
  std::string action;
  const auto text = [](const char* t) { return reinterpret_cast<MsgStr>(objc_msgSend)(objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), t); };
  void* prefs = reinterpret_cast<Msg0>(objc_msgSend)(objc_getClass("NSUserDefaults"), sel_registerName("standardUserDefaults"));
  if (void* chosen = prefs ? reinterpret_cast<MsgFor>(objc_msgSend)(prefs, sel_registerName("stringForKey:"), text("AppleActionOnDoubleClick")) : nullptr)
    if (void* utf8 = reinterpret_cast<Msg0>(objc_msgSend)(chosen, sel_registerName("UTF8String")))
      action = static_cast<const char*>(utf8);
  if (action == "None")
    return 1;
  reinterpret_cast<MsgObj>(objc_msgSend)(w, sel_registerName(action == "Minimize" ? "performMiniaturize:" : "performZoom:"), nullptr);
  return 1;
}

// The window resizes, down to a size that still fits the grid and the master strip. Main
// thread only (AppKit). Returns how many windows it set, 0 before the window exists.
int32_t namb_window_min_size(double min_w, double min_h)
{
  struct Size { double w, h; };
  using Msg0 = void* (*)(void*, void*);
  using MsgU = unsigned long (*)(void*, void*);
  using MsgAt = void* (*)(void*, void*, unsigned long);
  using MsgSetU = void (*)(void*, void*, unsigned long);
  using MsgBtn = void* (*)(void*, void*, long);
  using MsgSetB = void (*)(void*, void*, signed char);
  using MsgSize = void (*)(void*, void*, Size);
  void* app = reinterpret_cast<Msg0>(objc_msgSend)(objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
  if (!app)
    return 0;
  void* wins = reinterpret_cast<Msg0>(objc_msgSend)(app, sel_registerName("windows"));
  const unsigned long n = wins ? reinterpret_cast<MsgU>(objc_msgSend)(wins, sel_registerName("count")) : 0;
  int32_t done = 0;
  for (unsigned long i = 0; i < n; ++i)
  {
    void* w = reinterpret_cast<MsgAt>(objc_msgSend)(wins, sel_registerName("objectAtIndex:"), i);
    if (!w)
      continue;
    const unsigned long mask = reinterpret_cast<MsgU>(objc_msgSend)(w, sel_registerName("styleMask"));
    constexpr unsigned long kResizable = 1ul << 3;
    if (!(mask & kResizable))
      reinterpret_cast<MsgSetU>(objc_msgSend)(w, sel_registerName("setStyleMask:"), mask | kResizable);
    void* zoom = reinterpret_cast<MsgBtn>(objc_msgSend)(w, sel_registerName("standardWindowButton:"), 2 /* NSWindowZoomButton */);
    if (zoom)
      reinterpret_cast<MsgSetB>(objc_msgSend)(zoom, sel_registerName("setEnabled:"), 1);
    reinterpret_cast<MsgSize>(objc_msgSend)(w, sel_registerName("setContentMinSize:"), Size{min_w, min_h});
    ++done;
  }
  return done;
}

void namb_window_front(void)
{
  using Msg0 = void* (*)(void*, void*);
  using MsgB = void (*)(void*, void*, signed char);
  using MsgAt = void* (*)(void*, void*, unsigned long);
  using MsgU = unsigned long (*)(void*, void*);
  using MsgO = void (*)(void*, void*, void*);
  void* app = reinterpret_cast<Msg0>(objc_msgSend)(objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
  if (!app)
    return;
  reinterpret_cast<MsgB>(objc_msgSend)(app, sel_registerName("activateIgnoringOtherApps:"), 1);
  void* wins = reinterpret_cast<Msg0>(objc_msgSend)(app, sel_registerName("windows"));
  if (wins && reinterpret_cast<MsgU>(objc_msgSend)(wins, sel_registerName("count")) > 0)
  {
    void* win = reinterpret_cast<MsgAt>(objc_msgSend)(wins, sel_registerName("objectAtIndex:"), 0);
    reinterpret_cast<MsgO>(objc_msgSend)(win, sel_registerName("makeKeyAndOrderFront:"), nullptr);
  }
}

// Resizes each window's content to w x h points, kept within its screen, and centers it.
int32_t namb_window_size(double w, double h)
{
  struct Size { double w, h; };
  struct Rect { double x, y, w, h; };
  using Msg0 = void* (*)(void*, void*);
  using MsgU = unsigned long (*)(void*, void*);
  using MsgAt = void* (*)(void*, void*, unsigned long);
  using MsgRect = Rect (*)(void*, void*);
  using MsgSize = void (*)(void*, void*, Size);
  void* app = reinterpret_cast<Msg0>(objc_msgSend)(objc_getClass("NSApplication"), sel_registerName("sharedApplication"));
  if (!app)
    return 0;
  void* wins = reinterpret_cast<Msg0>(objc_msgSend)(app, sel_registerName("windows"));
  const unsigned long n = wins ? reinterpret_cast<MsgU>(objc_msgSend)(wins, sel_registerName("count")) : 0;
  int32_t done = 0;
  for (unsigned long i = 0; i < n; ++i)
  {
    void* win = reinterpret_cast<MsgAt>(objc_msgSend)(wins, sel_registerName("objectAtIndex:"), i);
    if (!win)
      continue;
    Size want{w, h};
#if defined(__arm64__) || defined(__aarch64__)
    // Rect returns come back in registers on arm64, so plain objc_msgSend works here.
    void* screen = reinterpret_cast<Msg0>(objc_msgSend)(win, sel_registerName("screen"));
    if (screen)
    {
      const Rect vis = reinterpret_cast<MsgRect>(objc_msgSend)(screen, sel_registerName("visibleFrame"));
      want.w = std::min(want.w, vis.w);
      want.h = std::min(want.h, vis.h - 28.0); // the title bar
    }
#endif
    reinterpret_cast<MsgSize>(objc_msgSend)(win, sel_registerName("setContentSize:"), want);
    reinterpret_cast<Msg0>(objc_msgSend)(win, sel_registerName("center"));
    ++done;
  }
  return done;
}
#else
extern "C" {
// Elsewhere the window keeps the system's title bar, which moves and sizes it.
int32_t namb_window_drag(int32_t) { return 0; }
int32_t namb_window_min_size(double, double) { return 0; }
void namb_window_front(void) {}
int32_t namb_window_size(double, double) { return 0; }
#endif

namespace
{
std::string zoom_file() { return namb_paths::config() + "/ui-zoom"; }
} // namespace

int32_t namb_ui_zoom(void)
{
  std::ifstream f(to_path(zoom_file()));
  int pct = 100;
  if (!(f >> pct))
    return 100;
  return std::clamp(pct, 50, 200);
}

void namb_set_ui_zoom(int32_t pct)
{
  std::error_code ec;
  std::filesystem::create_directories(to_path(namb_paths::config()), ec);
  std::ofstream f(to_path(zoom_file()), std::ios::trunc);
  f << std::clamp(int(pct), 50, 200) << "\n";
}
int32_t namb_synth_board(int32_t which)
{
  std::ifstream f(to_path(namb_paths::config() + "/synth-keyboard"));
  int v[3] = {};
  if (which < 0 || which > 2 || !(f >> v[0] >> v[1] >> v[2]))
    return which == 0 ? 4 : which == 1 ? 36 : 0;
  return v[which];
}

void namb_set_synth_board(int32_t octaves, int32_t low, int32_t height)
{
  std::error_code ec;
  std::filesystem::create_directories(to_path(namb_paths::config()), ec);
  std::ofstream f(to_path(namb_paths::config() + "/synth-keyboard"), std::ios::trunc);
  f << octaves << " " << low << " " << height << "\n";
}

int32_t namb_undo(void) { return g ? history_step(g->h_undo, g->h_redo) : 1; }
int32_t namb_redo(void) { return g ? history_step(g->h_redo, g->h_undo) : 1; }
int32_t namb_can_undo(void) { return g && !g->h_undo.empty() ? 1 : 0; }
int32_t namb_can_redo(void) { return g && !g->h_redo.empty() ? 1 : 0; }
int32_t namb_dirty(void) { return g && g->h_started && g->h_dirty ? 1 : 0; }

uint64_t namb_preset_name(uint8_t* buf, size_t cap) { return g ? copy_out(g->preset_name, buf, cap) : 0; }

uint64_t namb_presets_dir(uint8_t* buf, size_t cap)
{
  const std::string dir = namb_paths::music() + "/Presets";
  std::error_code ec;
  std::filesystem::create_directories(to_path(dir), ec);
  return copy_out(dir, buf, cap);
}

uint64_t namb_presets(uint8_t* buf, size_t cap)
{
  std::vector<std::pair<std::string, std::string>> found;
  find_presets(namb_paths::music() + "/Presets", found);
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

int32_t namb_riff(int32_t index)
{
  static const char* const files[NAMB_RIFFS] = {"picking", "strumming", "rock", "lead", "groove", "driving",
                                                 "ballad", "boogie", "electric", "electriclead"};
  if (namb_init() != 0 && g == nullptr)
    return -1;
  if (index < 0 || index >= NAMB_RIFFS)
  {
    g->riff_on = false;
    namb_link_note(NAMB_LINK_RIFF, -1, 0, 0.0);
    return 0;
  }
  if (g->riff_loaded != index)
  {
    try
    {
      static const std::string dir = namb_drums::find_asset_dir("riffs", "picking.flac", "NAMB_RIFFS_DIR");
      if (dir.empty())
        throw std::runtime_error("the app's riffs are missing");
      auto buf = decode_mono(dir + "/" + files[index] + ".flac");
      // The one playing dies away before the next takes its place.
      if (g->riff_on.exchange(false) && g->running)
        std::this_thread::sleep_for(std::chrono::duration<double>(6 * kRiffFade));
      g->publish(g->riff, buf.release());
      g->riff_loaded = index;
    }
    catch (const std::exception& ex)
    {
      g->riff_on = false;
      namb_link_note(NAMB_LINK_RIFF, -1, 0, 0.0);
      set_error(std::string("Could not play the sample: ") + ex.what());
      return -1;
    }
  }
  g->riff_restart = true;
  g->riff_on = true;
  namb_link_note(NAMB_LINK_RIFF, index, 0, 0.0);
  return 0;
}

int32_t namb_riff_playing(void) { return g && g->riff_on ? g->riff_loaded : -1; }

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

} // extern "C"

namespace
{
std::string audio_file() { return namb_paths::config() + "/audio.json"; }

void audio_prefs_load(Engine& e)
{
  std::ifstream f(to_path(audio_file()));
  if (!f)
    return;
  try
  {
    nlohmann::json j;
    f >> j;
    e.want_rate = std::clamp(j.value("rate", 0), 0, 384000);
    e.want_frames = std::clamp(j.value("frames", 128), 16, 4096);
  }
  catch (...)
  {
  }
}

#if defined(__APPLE__)
const AudioObjectID kNoDevice = kAudioObjectUnknown;

// A Core Audio device for an index in the device lists, or the system default for -1.
AudioObjectID ca_device(int32_t index, bool capture)
{
  const auto& list = capture ? g->inputs : g->outputs;
  if (index >= 0 && size_t(index) < list.size())
  {
    CFStringRef uid = CFStringCreateWithCString(nullptr, list[size_t(index)].id.coreaudio, kCFStringEncodingUTF8);
    AudioObjectID dev = kAudioObjectUnknown;
    UInt32 size = sizeof dev;
    AudioObjectPropertyAddress a{kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof uid, &uid, &size, &dev);
    CFRelease(uid);
    return dev;
  }
  AudioObjectID dev = kAudioObjectUnknown;
  UInt32 size = sizeof dev;
  AudioObjectPropertyAddress a{capture ? kAudioHardwarePropertyDefaultInputDevice : kAudioHardwarePropertyDefaultOutputDevice,
                               kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, nullptr, &size, &dev);
  return dev;
}

double ca_rate(AudioObjectID dev)
{
  Float64 rate = 0;
  UInt32 size = sizeof rate;
  AudioObjectPropertyAddress a{kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  if (dev == kAudioObjectUnknown || AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, &rate) != noErr)
    return 0;
  return rate;
}

// Sets the interface's rate and waits (up to a second) for it to take.
void ca_set_rate(AudioObjectID dev, double rate)
{
  if (dev == kAudioObjectUnknown || std::fabs(ca_rate(dev) - rate) < 0.5)
    return;
  Float64 r = rate;
  AudioObjectPropertyAddress a{kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  if (AudioObjectSetPropertyData(dev, &a, 0, nullptr, sizeof r, &r) != noErr)
    return;
  for (int i = 0; i < 100 && std::fabs(ca_rate(dev) - rate) > 0.5; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

// The rates a device offers, from the common ones.
std::vector<int> ca_rates(AudioObjectID dev)
{
  std::vector<int> out;
  AudioObjectPropertyAddress a{kAudioDevicePropertyAvailableNominalSampleRates, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  UInt32 size = 0;
  if (dev == kAudioObjectUnknown || AudioObjectGetPropertyDataSize(dev, &a, 0, nullptr, &size) != noErr || size == 0)
    return out;
  std::vector<AudioValueRange> ranges(size / sizeof(AudioValueRange));
  if (AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, ranges.data()) != noErr)
    return out;
  for (int r : {44100, 48000, 88200, 96000, 176400, 192000})
    for (const auto& v : ranges)
      if (r >= v.mMinimum - 0.5 && r <= v.mMaximum + 0.5)
      {
        out.push_back(r);
        break;
      }
  return out;
}

// The buffer sizes a device allows, from the powers of two.
std::vector<int> ca_frames(AudioObjectID dev)
{
  std::vector<int> out;
  AudioValueRange range{16, 4096};
  UInt32 size = sizeof range;
  AudioObjectPropertyAddress a{kAudioDevicePropertyBufferFrameSizeRange, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  if (dev != kAudioObjectUnknown)
    AudioObjectGetPropertyData(dev, &a, 0, nullptr, &size, &range);
  for (int f : {16, 32, 64, 128, 256, 512, 1024, 2048})
    if (f >= range.mMinimum && f <= range.mMaximum)
      out.push_back(f);
  return out;
}

#else
// Elsewhere the interface runs at its own rate (set in the system's sound settings) and
// miniaudio converts; these report what the device offers.
struct DevRef
{
  bool capture = false;
  int32_t index = -1;
  bool operator==(const DevRef& o) const { return capture == o.capture && index == o.index; }
  bool operator!=(const DevRef& o) const { return !(*this == o); }
};
const DevRef kNoDevice{false, -2};

DevRef ca_device(int32_t index, bool capture) { return DevRef{capture, index}; }

// The device's native rates; a device that takes any rate reports 0.
std::vector<int> native_rates(DevRef d)
{
  std::vector<int> out;
  if (g == nullptr)
    return out;
  const auto& list = d.capture ? g->inputs : g->outputs;
  ma_device_info info{};
  const ma_device_id* id = nullptr;
  if (d.index >= 0 && size_t(d.index) < list.size())
    id = &list[size_t(d.index)].id;
  if (ma_context_get_device_info(&g->context, d.capture ? ma_device_type_capture : ma_device_type_playback, id, &info) != MA_SUCCESS)
    return out;
  for (ma_uint32 i = 0; i < info.nativeDataFormatCount; ++i)
  {
    const int r = int(info.nativeDataFormats[i].sampleRate);
    if (std::find(out.begin(), out.end(), r) == out.end())
      out.push_back(r);
  }
  return out;
}

double ca_rate(DevRef d)
{
  for (int r : native_rates(d))
    if (r > 0)
      return double(r);
  return 0;
}

void ca_set_rate(DevRef, double) {}

// Only the rate the device runs at: it is set in the system's sound settings.
std::vector<int> ca_rates(DevRef d)
{
  const double r = ca_rate(d);
  return r > 0 ? std::vector<int>{int(r)} : std::vector<int>{};
}

std::vector<int> ca_frames(DevRef) { return {64, 128, 256, 512, 1024, 2048}; }

#endif

std::string join_ints(const std::vector<int>& v)
{
  std::string s;
  for (int x : v)
    s += std::to_string(x) + "\n";
  return s;
}
} // namespace

extern "C" {

// The player's audio settings: rate 0 leaves the interface's rate as it is.
int32_t namb_audio_pref_rate(void) { return g ? g->want_rate : 0; }
int32_t namb_audio_pref_frames(void) { return g ? g->want_frames : 128; }

void namb_set_audio_prefs(int32_t rate, int32_t frames)
{
  if (!g)
    return;
  g->want_rate = std::clamp(int(rate), 0, 384000);
  g->want_frames = std::clamp(int(frames), 16, 4096);
  std::error_code ec;
  std::filesystem::create_directories(to_path(namb_paths::config()), ec);
  nlohmann::json j{{"rate", g->want_rate}, {"frames", g->want_frames}};
  const std::string tmp = audio_file() + ".tmp";
  {
    std::ofstream f(to_path(tmp), std::ios::trunc);
    f << j.dump(2) << "\n";
  }
  std::filesystem::rename(to_path(tmp), to_path(audio_file()), ec);
}

static std::string eq_presets_file() { return namb_paths::config() + "/eq-presets.json"; }

static nlohmann::json eq_presets_read()
{
  std::ifstream f(to_path(eq_presets_file()));
  if (!f)
    return nlohmann::json::array();
  try
  {
    nlohmann::json j;
    f >> j;
    if (j.is_object() && j.contains("presets") && j["presets"].is_array())
      return j["presets"];
  }
  catch (...)
  {
  }
  return nlohmann::json::array();
}

static bool eq_presets_write(const nlohmann::json& list)
{
  std::error_code ec;
  std::filesystem::create_directories(to_path(namb_paths::config()), ec);
  const std::string tmp = eq_presets_file() + ".tmp";
  {
    std::ofstream f(to_path(tmp), std::ios::trunc);
    if (!f)
      return false;
    f << nlohmann::json{{"format", "namblood-eq-presets"}, {"presets", list}}.dump(2) << "\n";
  }
  std::filesystem::rename(to_path(tmp), to_path(eq_presets_file()), ec);
  return !ec;
}

uint64_t namb_eq_presets(uint8_t* buf, size_t cap)
{
  std::string out;
  for (const auto& p : eq_presets_read())
  {
    if (!p.is_object() || !p.contains("values") || !p["values"].is_array() || (p["values"].size() != NAMB_EQ_BANDS * NAMB_EQ_FIELDS && p["values"].size() != 10 * 4))
      continue;
    std::string name = p.value("name", "");
    name.erase(std::remove_if(name.begin(), name.end(), [](char c) { return c == '\t' || c == '\n' || c == '\r'; }), name.end());
    if (name.empty())
      continue;
    out += name + "\t";
    for (size_t i = 0; i < p["values"].size(); ++i)
    {
      char num[32];
      std::snprintf(num, sizeof num, "%s%.4g", i ? "," : "", p["values"][i].is_number() ? p["values"][i].get<double>() : 0.0);
      out += num;
    }
    out += "\n";
  }
  return copy_out(out, buf, cap);
}

int32_t namb_eq_preset_save(const uint8_t* name, size_t name_len, const uint8_t* values, size_t values_len)
{
  const std::string n = to_string(name, name_len);
  std::vector<double> v;
  std::stringstream ss(to_string(values, values_len));
  std::string item;
  while (std::getline(ss, item, ','))
    v.push_back(std::atof(item.c_str()));
  if (n.empty() || v.size() != NAMB_EQ_BANDS * NAMB_EQ_FIELDS)
  {
    set_error("That EQ preset needs a name and all its bands.");
    return -1;
  }
  nlohmann::json list = nlohmann::json::array();
  bool replaced = false;
  for (const auto& p : eq_presets_read())
  {
    if (p.is_object() && p.value("name", "") == n)
    {
      list.push_back({{"name", n}, {"values", v}});
      replaced = true;
    }
    else
      list.push_back(p);
  }
  if (!replaced)
    list.push_back({{"name", n}, {"values", v}});
  if (!eq_presets_write(list))
  {
    set_error("Could not save the EQ preset.");
    return -1;
  }
  return 0;
}

int32_t namb_eq_preset_delete(const uint8_t* name, size_t name_len)
{
  const std::string n = to_string(name, name_len);
  nlohmann::json list = nlohmann::json::array();
  for (const auto& p : eq_presets_read())
    if (!(p.is_object() && p.value("name", "") == n))
      list.push_back(p);
  return eq_presets_write(list) ? 0 : -1;
}

// One per line: the rates the chosen output (and input, when it is another device) both offer.
uint64_t namb_audio_rates(int32_t in_index, int32_t out_index, uint8_t* buf, size_t cap)
{
  if (!g)
    return 0;
  const auto out_dev = ca_device(out_index, false), in_dev = ca_device(in_index, true);
  std::vector<int> rates = ca_rates(out_dev);
  if (in_dev != kNoDevice && in_dev != out_dev)
  {
    const std::vector<int> ins = ca_rates(in_dev);
    std::vector<int> both;
    for (int r : rates)
      if (std::find(ins.begin(), ins.end(), r) != ins.end())
        both.push_back(r);
    rates = both;
#if !defined(__APPLE__)
    if (rates.empty())
      rates = ca_rates(out_dev); // the input's rate is the system's business here
#endif
  }
  return copy_out(join_ints(rates), buf, cap);
}

// One per line: the buffer sizes the chosen output allows.
uint64_t namb_audio_buffer_sizes(int32_t out_index, uint8_t* buf, size_t cap)
{
  return g ? copy_out(join_ints(ca_frames(ca_device(out_index, false))), buf, cap) : 0;
}

// The chosen output's rate right now, whether or not audio runs.
int32_t namb_audio_device_rate(int32_t out_index) { return g ? int32_t(std::lround(ca_rate(ca_device(out_index, false)))) : 0; }

int32_t namb_audio_start(int32_t in_index, int32_t out_index)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  namb_audio_stop();
  g->last_in = in_index;
  g->last_out = out_index;
  // The interface runs at the player's rate; miniaudio converts to and from the engine's rate.
  if (g->want_rate > 0)
  {
    const auto out_dev = ca_device(out_index, false);
    const auto in_dev = ca_device(in_index, true);
    ca_set_rate(out_dev, double(g->want_rate));
    if (in_dev != out_dev)
      ca_set_rate(in_dev, double(g->want_rate));
  }

  auto make = [&](ma_device_type type) {
    ma_device_config cfg = ma_device_config_init(type);
    cfg.sampleRate = ma_uint32(kRate);
    cfg.periodSizeInFrames = ma_uint32(std::clamp(g->want_frames, 16, 4096));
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
  g->riff.poll();
  delete g->chain.retired;
  delete g->di.retired;
  delete g->riff.retired;
  g->chain.retired = nullptr;
  g->di.retired = nullptr;
  g->riff.retired = nullptr;
  g->m_in = -180;
  g->m_out = -180;
  g->m_gate = 0;
  g->m_cpu = 0;
}

int32_t namb_audio_running(void) { return namb_linked() || (g && g->running) ? 1 : 0; }
int32_t namb_audio_output_only(void) { return g && g->running && g->output_only ? 1 : 0; }

void namb_set_param(int32_t id, double value)
{
  if (namb_init() != 0 && g == nullptr)
    return;
  id = synth_id(id);
  if (id >= 0 && id < NAMB_P_COUNT && std::isfinite(value))
  {
    const double was = g->params[id].exchange(value, std::memory_order_relaxed);
    namb_link_note(NAMB_LINK_PARAM, id, 0, value);
    if (id >= NAMB_P_DRUM_PLAY && id <= NAMB_P_DRUM_FILL_EVERY)
    {
      g->drums.dirty = true;
      if (id == NAMB_P_DRUM_PLAY && value > 0.5 && !namb_linked())
        namb_drums::kit_ensure();
    }
    if (id >= NAMB_P_SYNTH && (id - NAMB_P_SYNTH) % NAMB_SY_STRIDE < namb_synth::kFields)
      synth_param_set((id - NAMB_P_SYNTH) / NAMB_SY_STRIDE, (id - NAMB_P_SYNTH) % NAMB_SY_STRIDE, was, value);
  }
}

double namb_get_param(int32_t id)
{
  if (!g || id < 0 || id >= NAMB_P_COUNT)
    return 0.0;
  return g->params[synth_id(id)].load(std::memory_order_relaxed);
}

static double synth_meter(Engine& e, int id)
{
  const int k = id - NAMB_M_SYNTH_POS;
  if (k < 0 || k >= 4 * namb_synth::kParts)
    return 0.0;
  const auto& m = e.synths[k / 4];
  if (!e.running)
    return k % 4 == 0 ? -1.0 : 0.0;
  return (k % 4 == 0 ? m.pos_meter : k % 4 == 1 ? m.level_meter : k % 4 == 2 ? m.cut_meter : m.env_meter).load();
}

double namb_meter(int32_t id)
{
  double remote = 0.0;
  if (namb_link_remote_meter(id, &remote))
    return remote;
  if (!g)
    return 0.0;
  switch (id)
  {
    case NAMB_M_IN_DB: return g->m_in.load();
    case NAMB_M_OUT_DB: return g->m_out.load();
    case NAMB_M_GATE_DB: return g->m_gate.load();
    case NAMB_M_CPU: return g->m_cpu.load();
    case NAMB_M_RATE: return g->hosted ? (g->running ? g->io.rate : 0.0) : (g->running ? double(g->device.playback.internalSampleRate) : 0.0);
    case NAMB_M_BLOCK: return g->hosted ? (g->running ? double(g->period.load()) : 0.0) : (g->running ? double(g->device.playback.internalPeriodSizeInFrames) : 0.0);
    case NAMB_M_DI_POS: return g->m_di.load();
    case NAMB_M_XRUNS: return double(g->xruns.load());
    case NAMB_M_DRUM_POS: return g->running ? double(g->drums.pos_meter.load()) : -1.0;
    case NAMB_M_DRUM_TEMPO: return g->drums.host_state >= 0 ? g->drums.tempo_meter.load() : g->p(NAMB_P_DRUM_TEMPO);
    case NAMB_M_DRUM_KIT: return double(namb_drums::kit().state.load());
    case NAMB_M_DRUM_HOST: return g->drums.host_state >= 0 ? 1.0 : 0.0;
    case NAMB_M_TUNER_HZ: return g->running ? g->tuner.hz.load() : 0.0;
    case NAMB_M_TUNER_DB: return g->running ? g->tuner.level.load() : -120.0;
    case NAMB_M_METRO_BEAT: return g->running ? double(g->metro.beat_meter.load()) : -1.0;
    case NAMB_M_MIDI_VERSION: return double(g->midi.version.load());
    default: return synth_meter(*g, id);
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
    if (open_encoder(out, ecfg, enc) != MA_SUCCESS)
      throw std::runtime_error("could not create the output file");

    // Run with live settings but the file as the source.
    const double saved_source = g->p(NAMB_P_SOURCE);
    g->params[NAMB_P_SOURCE] = 0.0;
    const bool saved_riff = g->riff_on.exchange(false);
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
    g->riff_on = saved_riff;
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

// ---------------------------------------------------------------------------
// Plugin hosting: one engine per plugin instance, driven by the host's audio thread.

extern "C" {

void* namb_instance_new(void)
{
  auto* e = new Engine();
  e->hosted = true;
  g = e;
  midi_load(*e);
  namb_drum_sounds_reload();
  return e;
}

void namb_instance_use(void* inst) { g = static_cast<Engine*>(inst); }

void* namb_instance_current(void) { return g; }

void namb_instance_free(void* inst)
{
  auto* e = static_cast<Engine*>(inst);
  if (e == nullptr)
    return;
  e->io.close();
  e->running = false;
  delete e->chain.active;
  delete e->di.active;
  delete e->riff.active;
  if (g == e)
    g = nullptr;
  delete e;
}

int32_t namb_host_start(void* inst, double rate, int32_t max_frames)
{
  auto* e = static_cast<Engine*>(inst);
  if (e == nullptr)
    return -1;
  e->blocked.store(true);
  while (e->in_render.load())
    std::this_thread::yield();
  const bool ok = e->io.open(rate, max_frames);
  e->reset_state();
  e->running = ok;
  e->blocked.store(false);
  return ok ? 0 : -1;
}

void namb_host_stop(void* inst)
{
  auto* e = static_cast<Engine*>(inst);
  if (e == nullptr)
    return;
  e->blocked.store(true);
  while (e->in_render.load())
    std::this_thread::yield();
  e->running = false;
  e->io.close();
  e->blocked.store(false);
}

// Host audio thread (CLAP reset): clears the gate and the tone stack.
void namb_host_reset(void* inst)
{
  auto* e = static_cast<Engine*>(inst);
  // Only audio-thread state: the models' own history is the UI thread's to prime.
  if (e != nullptr && !e->blocked.load())
  {
    e->gate = Gate{};
    e->tone.reset();
    e->tone_r.reset();
    e->peq.reset();
    e->peq_r.reset();
  }
}

int32_t namb_host_latency(void* inst)
{
  auto* e = static_cast<Engine*>(inst);
  return e && e->io.ok ? e->io.latency : 0;
}

// Any thread: a master parameter of one instance (plain atomics, safe on the audio thread).
void namb_instance_set_param(void* inst, int32_t id, double value)
{
  auto* e = static_cast<Engine*>(inst);
  if (e != nullptr && id >= 0 && id < NAMB_P_COUNT && std::isfinite(value))
    e->params[id].store(value, std::memory_order_relaxed);
}

double namb_instance_get_param(void* inst, int32_t id)
{
  auto* e = static_cast<Engine*>(inst);
  return e != nullptr && id >= 0 && id < NAMB_P_COUNT ? e->params[id].load(std::memory_order_relaxed) : 0.0;
}

double namb_instance_meter(void* inst, int32_t id)
{
  auto* e = static_cast<Engine*>(inst);
  if (e == nullptr)
    return 0.0;
  switch (id)
  {
    case NAMB_M_IN_DB: return e->m_in.load();
    case NAMB_M_OUT_DB: return e->m_out.load();
    case NAMB_M_GATE_DB: return e->m_gate.load();
    case NAMB_M_CPU: return e->m_cpu.load();
    case NAMB_M_RATE: return e->running ? e->io.rate : 0.0;
    case NAMB_M_BLOCK: return e->running ? double(e->period.load()) : 0.0;
    case NAMB_M_DRUM_POS: return e->running ? double(e->drums.pos_meter.load()) : -1.0;
    case NAMB_M_DRUM_TEMPO: return e->drums.host_state >= 0 ? e->drums.tempo_meter.load() : e->p(NAMB_P_DRUM_TEMPO);
    case NAMB_M_DRUM_KIT: return double(namb_drums::kit().state.load());
    case NAMB_M_DRUM_HOST: return e->drums.host_state >= 0 ? 1.0 : 0.0;
    case NAMB_M_TUNER_HZ: return e->running ? e->tuner.hz.load() : 0.0;
    case NAMB_M_TUNER_DB: return e->running ? e->tuner.level.load() : -120.0;
    case NAMB_M_METRO_BEAT: return e->running ? double(e->metro.beat_meter.load()) : -1.0;
    case NAMB_M_MIDI_VERSION: return double(e->midi.version.load());
    default: return synth_meter(*e, id);
  }
}

// Host audio thread. `in` is one channel; `out_l` and `out_r` get the stereo result.
void namb_host_process(void* inst, const float* in, float* out_l, float* out_r, int32_t frames)
{
  thread_local bool ftz = false;
  if (!ftz)
  {
    enable_ftz();
    ftz = true;
  }
  auto* e = static_cast<Engine*>(inst);
  auto silence = [&](int from) {
    for (int i = from; i < frames; ++i)
    {
      out_l[i] = 0.0f;
      if (out_r)
        out_r[i] = 0.0f;
    }
  };
  if (e == nullptr || frames <= 0)
    return;
  e->in_render.store(true);
  if (e->blocked.load() || !e->running || !e->io.ok)
  {
    e->in_render.store(false);
    silence(0);
    return;
  }
  HostIO& io = e->io;
  int done = 0;
  while (done < frames)
  {
    const int n = std::min(frames - done, io.max_frames);
    const float* src = in ? in + done : nullptr;
    if (!io.resample)
    {
      e->render(src, src ? 1 : 0, io.host_out.data(), 2, n);
    }
    else
    {
      // Host rate -> engine rate.
      ma_uint64 in_n = ma_uint64(n), m = ma_uint64(io.in48.size());
      if (src)
        ma_resampler_process_pcm_frames(&io.up, src, &in_n, io.in48.data(), &m);
      else
      {
        std::vector<float>& z = io.host_out; // zeros stand in for a missing input
        std::fill(z.begin(), z.begin() + n, 0.0f);
        ma_resampler_process_pcm_frames(&io.up, z.data(), &in_n, io.in48.data(), &m);
      }
      const int m48 = int(m);
      if (m48 > 0)
      {
        e->render(io.in48.data(), 1, io.out48.data(), 2, m48);
        const size_t room = io.fifo.size() / 2 - io.fifo_frames;
        const size_t add = std::min(room, size_t(m48));
        std::memcpy(io.fifo.data() + io.fifo_frames * 2, io.out48.data(), add * 2 * sizeof(float));
        io.fifo_frames += add;
      }
      // Engine rate -> host rate: exactly n frames out.
      ma_uint64 have = ma_uint64(io.fifo_frames), want = ma_uint64(n);
      ma_resampler_process_pcm_frames(&io.down, io.fifo.data(), &have, io.host_out.data(), &want);
      const size_t used = size_t(have);
      if (used > 0 && used <= io.fifo_frames)
      {
        std::memmove(io.fifo.data(), io.fifo.data() + used * 2, (io.fifo_frames - used) * 2 * sizeof(float));
        io.fifo_frames -= used;
      }
      for (size_t k = size_t(want) * 2; k < size_t(n) * 2; ++k)
        io.host_out[k] = 0.0f;
    }
    for (int i = 0; i < n; ++i)
    {
      out_l[done + i] = io.host_out[size_t(i) * 2];
      if (out_r)
        out_r[done + i] = io.host_out[size_t(i) * 2 + 1];
    }
    done += n;
  }
  e->in_render.store(false);
}

uint64_t namb_state(uint8_t* buf, size_t cap)
{
  if (!g)
    return 0;
  auto j = nlohmann::json::parse(state_json(g->preset_name));
  j["drums"] = drum_json(true);
  j["synth"] = synth_json(true);
  return copy_out(j.dump(2), buf, cap);
}

int32_t namb_state_apply(const uint8_t* text, size_t len)
{
  if (!g)
    return -1;
  try
  {
    const std::string body = to_string(text, len);
    const std::string name = g->preset_name;
    Preset pr = parse_json_text(body, name);
    apply_preset(pr);
    if (!pr.name.empty())
      g->preset_name = pr.name;
    const auto j = nlohmann::json::parse(body);
    if (j.contains("drums"))
      apply_drum_json(j["drums"]);
    if (j.contains("synth"))
      apply_synth_json(j["synth"]);
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not read the rig: ") + ex.what());
    return -1;
  }
}

void namb_link_sync(void) { namb_link_note(NAMB_LINK_STATE, 0, 0, 0.0); }

// Marks the current rig as the saved one (no "Edited" dot), as after loading a preset.
void namb_history_reset(void)
{
  if (!g)
    return;
  g->h_undo.clear();
  g->h_redo.clear();
  g->h_committed = g->h_saved = state_json(g->preset_name);
  g->h_saved_rig = state_json(g->preset_name, true);
  g->h_dirty = false;
  g->h_started = true;
}

int32_t namb_resume_save(void)
{
  if (!g)
    return -1;
  try
  {
    nlohmann::json st = nlohmann::json::parse(state_json(g->preset_name));
    st["drums"] = drum_json(true);
    st["synth"] = synth_json(true);
    nlohmann::json j;
    j["state"] = st;
    j["saved_rig"] = g->h_saved_rig;
    std::error_code ec;
    std::filesystem::create_directories(to_path(namb_paths::config()), ec);
    std::ofstream f(to_path(namb_paths::config() + "/resume.json"), std::ios::trunc);
    f << j.dump() << "\n";
    return f ? 0 : -1;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not keep the rig: ") + ex.what());
    return -1;
  }
}

int32_t namb_resume_load(void)
{
  if (!g)
    return 0;
  const std::string path = namb_paths::config() + "/resume.json";
  std::ifstream f(to_path(path));
  if (!f)
    return 0;
  std::string text((std::istreambuf_iterator<char>(f)), {});
  f.close();
  // Once only, even if it can't be read.
  std::error_code ec;
  std::filesystem::remove(to_path(path), ec);
  try
  {
    const nlohmann::json j = nlohmann::json::parse(text);
    const std::string st = j.at("state").dump();
    if (namb_state_apply(reinterpret_cast<const uint8_t*>(st.data()), st.size()) != 0)
      return 0;
    namb_history_reset();
    // It was edited before the restart if it differed from what was last saved or loaded.
    if (j.contains("saved_rig") && j["saved_rig"].is_string())
    {
      g->h_saved_rig = j["saved_rig"].get<std::string>();
      g->h_dirty = state_json(g->preset_name, true) != g->h_saved_rig;
    }
    return 1;
  }
  catch (const std::exception&)
  {
    return 0;
  }
}

int32_t namb_logo_w(void) { return kLogoW; }
int32_t namb_logo_h(void) { return kLogoH; }

uint64_t namb_logo(uint8_t* buf, size_t cap)
{
  const size_t need = size_t(kLogoW) * size_t(kLogoH) * 4;
  if (buf == nullptr || cap < need)
    return 0;
  size_t px = 0;
  for (size_t i = 0; i + 1 < sizeof(kLogoRle) && px < size_t(kLogoW) * size_t(kLogoH); i += 2)
  {
    const unsigned char a = kLogoRle[i + 1];
    for (unsigned n = 0; n < kLogoRle[i] && px < size_t(kLogoW) * size_t(kLogoH); ++n, ++px)
    {
      // White, premultiplied: every channel is the coverage.
      buf[px * 4 + 0] = a;
      buf[px * 4 + 1] = a;
      buf[px * 4 + 2] = a;
      buf[px * 4 + 3] = a;
    }
  }
  return px == size_t(kLogoW) * size_t(kLogoH) ? uint64_t(need) : 0;
}

} // extern "C"

// ---------------------------------------------------------------------------
// The drum machine's grooves, state and C functions.

namespace
{
std::vector<namb_drums::Groove> grooves;
bool grooves_loaded = false;

std::string grooves_dir() { return namb_paths::music() + "/Grooves"; }
std::string drums_file() { return namb_paths::config() + "/drums.json"; }

void load_grooves()
{
  grooves.clear();
  for (const auto& d : namb_drums::kBuiltin)
    grooves.push_back(namb_drums::from_def(d));
  std::vector<namb_drums::Groove> mine;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(to_path(grooves_dir()), ec))
  {
    if (e.path().extension() != ".json")
      continue;
    try
    {
      namb_drums::Groove gr;
      if (namb_drums::groove_from_json(nlohmann::json::parse(read_file(to_utf8(e.path()))), gr))
      {
        gr.user = true;
        gr.style = "Mine";
        gr.file = to_utf8(e.path());
        mine.push_back(gr);
      }
    }
    catch (...)
    {
    }
  }
  std::sort(mine.begin(), mine.end(), [](const auto& a, const auto& b) { return lower(a.name) < lower(b.name); });
  grooves.insert(grooves.end(), mine.begin(), mine.end());
  grooves_loaded = true;
}

std::vector<namb_drums::Groove>& groove_list()
{
  if (!grooves_loaded)
    load_grooves();
  return grooves;
}

// The pattern now playing, as a groove.
namb_drums::Groove current_groove()
{
  namb_drums::Groove gr;
  g->drums.save(gr);
  gr.tempo = g->p(NAMB_P_DRUM_TEMPO);
  gr.swing = g->p(NAMB_P_DRUM_SWING);
  return gr;
}

nlohmann::json drum_json(bool with_play)
{
  auto j = namb_drums::groove_json(current_groove());
  j["edited"] = g->drums.edited;
  j["level"] = g->p(NAMB_P_DRUM_LEVEL);
  j["fill_every"] = g->p(NAMB_P_DRUM_FILL_EVERY);
  if (with_play)
    j["play"] = g->p(NAMB_P_DRUM_PLAY);
  return j;
}

void apply_drum_json(const nlohmann::json& j)
{
  namb_drums::Groove gr;
  if (!namb_drums::groove_from_json(j, gr))
    return;
  g->drums.load(gr);
  g->drums.edited = j.value("edited", false);
  g->params[NAMB_P_DRUM_TEMPO] = gr.tempo;
  g->params[NAMB_P_DRUM_SWING] = gr.swing;
  if (j.contains("level") && j["level"].is_number())
    g->params[NAMB_P_DRUM_LEVEL] = std::clamp(j["level"].get<double>(), -40.0, 6.0);
  if (j.contains("fill_every") && j["fill_every"].is_number())
    g->params[NAMB_P_DRUM_FILL_EVERY] = j["fill_every"].get<double>();
  if (j.contains("play") && j["play"].is_number())
  {
    g->params[NAMB_P_DRUM_PLAY] = j["play"].get<double>() > 0.5 ? 1.0 : 0.0;
    if (g->p(NAMB_P_DRUM_PLAY) > 0.5 && !namb_linked())
      namb_drums::kit_ensure();
  }
}

// The standalone app keeps its drums between launches (a plugin keeps them in the DAW project,
// and a linked editor's drums are the plugin's).
bool drums_standalone() { return g != nullptr && !g->hosted && !namb_linked(); }

void save_drums_if_dirty()
{
  if (!g || !g->drums.dirty)
    return;
  g->drums.dirty = false;
  if (!drums_standalone())
    return;
  std::error_code ec;
  std::filesystem::create_directories(to_path(namb_paths::config()), ec);
  std::ofstream(to_path(drums_file())) << drum_json(false).dump(2);
}

void load_drums()
{
  try
  {
    const std::string text = read_file(drums_file());
    if (!text.empty())
      apply_drum_json(nlohmann::json::parse(text));
  }
  catch (...)
  {
  }
  g->drums.dirty = false;
}

// A pattern edit: remember it, and send it to the plugin when this is a linked editor.
void drums_changed()
{
  g->drums.edited = true;
  g->drums.dirty = true;
  namb_link_note(NAMB_LINK_DRUMS, 0, 0, 0.0);
}
} // namespace

extern "C" {

int32_t namb_drum_groove_count(void) { return int32_t(groove_list().size()); }

uint64_t namb_drum_groove_info(int32_t index, uint8_t* buf, size_t cap)
{
  auto& gl = groove_list();
  if (index < 0 || size_t(index) >= gl.size())
    return 0;
  const auto& gr = gl[size_t(index)];
  return copy_out(gr.style + "\t" + gr.name + "\t" + (gr.user ? "1" : "0"), buf, cap);
}

int32_t namb_drum_groove_load(int32_t index)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  auto& gl = groove_list();
  if (index < 0 || size_t(index) >= gl.size())
    return -1;
  const auto& gr = gl[size_t(index)];
  g->drums.load(gr);
  g->drums.restart_req.store(true);
  g->drums.edited = false;
  g->drums.dirty = true;
  g->params[NAMB_P_DRUM_TEMPO] = gr.tempo;
  g->params[NAMB_P_DRUM_SWING] = gr.swing;
  namb_link_note(NAMB_LINK_DRUMS, 0, 0, 0.0);
  return 0;
}

int32_t namb_drum_groove_current(void)
{
  if (!g)
    return -1;
  auto& gl = groove_list();
  for (size_t i = 0; i < gl.size(); ++i)
    if (gl[i].name == g->drums.name && gl[i].style == g->drums.style)
      return int32_t(i);
  return -1;
}

uint64_t namb_drum_name(uint8_t* buf, size_t cap) { return g ? copy_out(g->drums.style + "\t" + g->drums.name, buf, cap) : 0; }
int32_t namb_drum_edited(void) { return g && g->drums.edited ? 1 : 0; }
int32_t namb_drum_steps(void) { return g ? g->drums.steps.load() : 16; }

void namb_drum_set_steps(int32_t steps)
{
  if (namb_init() != 0 && g == nullptr)
    return;
  g->drums.steps.store(steps == 12 ? 12 : 16);
  drums_changed();
}

int32_t namb_drum_cell(int32_t part, int32_t lane, int32_t step)
{
  if (!g || part < 0 || part >= namb_drums::kParts || lane < 0 || lane >= namb_drums::kLanes || step < 0 ||
      step >= namb_drums::kMaxSteps)
    return 0;
  if (part == 2 && !g->drums.own2.load())
    part = 0;
  return g->drums.cells[part][lane][step].load(std::memory_order_relaxed);
}

namespace
{
// Bar 2 takes its own pattern: a copy of bar 1 to change.
void own_bar2()
{
  if (g->drums.own2.load())
    return;
  for (int l = 0; l < namb_drums::kLanes; ++l)
    for (int s = 0; s < namb_drums::kMaxSteps; ++s)
      g->drums.cells[2][l][s].store(g->drums.cells[0][l][s].load(std::memory_order_relaxed), std::memory_order_relaxed);
  g->drums.own2.store(true);
}
} // namespace

void namb_drum_set_cell(int32_t part, int32_t lane, int32_t step, int32_t vel)
{
  if (namb_init() != 0 && g == nullptr)
    return;
  if (part < 0 || part >= namb_drums::kParts || lane < 0 || lane >= namb_drums::kLanes || step < 0 ||
      step >= namb_drums::kMaxSteps)
    return;
  if (part == 2)
    own_bar2();
  g->drums.cells[part][lane][step].store(uint8_t(std::clamp(vel, 0, 127)), std::memory_order_relaxed);
  drums_changed();
}

void namb_drum_clear(int32_t part)
{
  if (!g || part < 0 || part >= namb_drums::kParts)
    return;
  if (part == 2)
    own_bar2();
  for (auto& lane : g->drums.cells[part])
    for (auto& c : lane)
      c.store(0, std::memory_order_relaxed);
  drums_changed();
}

int32_t namb_drum_bar2_own(void) { return g && g->drums.own2.load() ? 1 : 0; }

void namb_drum_set_bar2_own(int32_t own)
{
  if (!g)
    return;
  if (own != 0)
    own_bar2();
  else
    g->drums.own2.store(false);
  drums_changed();
}

int32_t namb_drum_save(const uint8_t* name, size_t len)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  std::string n = to_string(name, len);
  while (!n.empty() && std::isspace(static_cast<unsigned char>(n.back())))
    n.pop_back();
  while (!n.empty() && std::isspace(static_cast<unsigned char>(n.front())))
    n.erase(n.begin());
  if (n.empty())
  {
    set_error("Give the groove a name.");
    return -1;
  }
  auto gr = current_groove();
  gr.name = n;
  gr.style = "Mine";
  try
  {
    std::error_code ec;
    std::filesystem::create_directories(to_path(grooves_dir()), ec);
    const std::string file = grooves_dir() + "/" + safe_name(n) + ".json";
    std::ofstream out(to_path(file));
    out << namb_drums::groove_json(gr).dump(2);
    if (!out)
      throw std::runtime_error("could not write " + file);
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not save the groove: ") + ex.what());
    return -1;
  }
  g->drums.name = n;
  g->drums.style = "Mine";
  g->drums.edited = false;
  g->drums.dirty = true;
  load_grooves();
  namb_link_note(NAMB_LINK_DRUMS, 0, 0, 0.0);
  return namb_drum_groove_current();
}

int32_t namb_drum_delete(int32_t index)
{
  auto& gl = groove_list();
  if (index < 0 || size_t(index) >= gl.size() || !gl[size_t(index)].user)
    return -1;
  std::error_code ec;
  std::filesystem::remove(to_path(gl[size_t(index)].file), ec);
  load_grooves();
  return ec ? -1 : 0;
}

void namb_drum_fill(void)
{
  if (!g)
    return;
  g->drums.fill_req.store(true);
  namb_link_note(NAMB_LINK_DRUM_FILL, 0, 0, 0.0);
}

void namb_drum_tap(void)
{
  using clock = std::chrono::steady_clock;
  static std::vector<clock::time_point> taps;
  const auto now = clock::now();
  if (!taps.empty() && now - taps.back() > std::chrono::seconds(2))
    taps.clear();
  taps.push_back(now);
  if (taps.size() > 5)
    taps.erase(taps.begin());
  if (taps.size() < 2)
    return;
  const double secs = std::chrono::duration<double>(taps.back() - taps.front()).count() / double(taps.size() - 1);
  if (secs > 0)
    namb_set_param(NAMB_P_DRUM_TEMPO, std::clamp(std::round(60.0 / secs), 40.0, 240.0));
}

void namb_drum_hit(int32_t lane, int32_t vel)
{
  if (!g || lane < 0 || lane >= namb_drums::kLanes)
    return;
  if (!namb_linked())
    namb_drums::kit_ensure();
  g->drums.audition.store(lane * 128 + std::clamp(vel, 1, 127));
  namb_link_note(NAMB_LINK_DRUM_HIT, lane, vel, 0.0);
}

uint64_t namb_drum_state(uint8_t* buf, size_t cap) { return g ? copy_out(drum_json(true).dump(), buf, cap) : 0; }

int32_t namb_drum_state_apply(const uint8_t* text, size_t len)
{
  if (!g)
    return -1;
  try
  {
    apply_drum_json(nlohmann::json::parse(to_string(text, len)));
    g->drums.dirty = true;
    return 0;
  }
  catch (...)
  {
    return -1;
  }
}

void namb_host_transport(void* inst, int32_t state, double beats, double bpm)
{
  auto* e = static_cast<Engine*>(inst);
  if (e == nullptr)
    return;
  e->drums.host_state = state;
  e->drums.host_beats = beats;
  e->drums.host_bpm = bpm;
  e->drums.host_fresh = true;
  e->metro_sync.store(true);
}

} // extern "C"

// ---------------------------------------------------------------------------
// The looping synth's sounds, loops, sets, state and C functions.

namespace
{
static_assert(int(namb_synth::kFields) == NAMB_SY_FIELDS && int(namb_synth::Trim) == NAMB_SY_TRIM && int(namb_synth::Swing) == NAMB_SY_SWING &&
              int(namb_synth::PhRate) == NAMB_SY_PHASER_RATE && int(namb_synth::Record) == NAMB_SY_RECORD && namb_synth::kParts == NAMB_SY_PARTS &&
              int(namb_synth::kFields) <= NAMB_SY_STRIDE);

std::vector<namb_synth::Sound> synth_sounds;
std::vector<namb_synth::Loop> synth_loops;
std::vector<namb_synth::Set> synth_sets;
bool synth_lists_loaded = false;

std::string synth_dir(int which) { return namb_paths::music() + (which == 0 ? "/Synth sounds" : which == 1 ? "/Synth loops" : "/Synth sets"); }
std::string synth_file() { return namb_paths::config() + "/synth.json"; }

template <class T, class Read>
void synth_mine(int which, std::vector<T>& into, Read read)
{
  std::vector<T> mine;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(to_path(synth_dir(which)), ec))
  {
    if (e.path().extension() != ".json")
      continue;
    try
    {
      T x;
      if (read(nlohmann::json::parse(read_file(to_utf8(e.path()))), x))
      {
        x.user = true;
        x.group = "Mine";
        x.file = to_utf8(e.path());
        mine.push_back(x);
      }
    }
    catch (...)
    {
    }
  }
  std::sort(mine.begin(), mine.end(), [](const auto& a, const auto& b) { return lower(a.name) < lower(b.name); });
  into.insert(into.end(), mine.begin(), mine.end());
}

void load_synth_lists()
{
  synth_sounds.clear();
  synth_loops.clear();
  synth_sets.clear();
  synth_mine(0, synth_sounds, namb_synth::sound_from_json);
  synth_mine(1, synth_loops, namb_synth::loop_from_json);
  synth_mine(2, synth_sets, namb_synth::set_from_json);
  for (const auto& d : namb_synth::kSounds)
    synth_sounds.push_back(namb_synth::sound_from(d));
  for (const auto& d : namb_synth::kLoops)
    synth_loops.push_back(namb_synth::loop_from(d));
  for (const auto& d : namb_synth::kSets)
    synth_sets.push_back(namb_synth::set_from(d));
  synth_lists_loaded = true;
}

void synth_lists()
{
  if (!synth_lists_loaded)
    load_synth_lists();
}

// Calls `f` with the list of `which` (0 sounds, 1 loops, 2 sets).
template <class F>
auto with_list(int which, F f)
{
  synth_lists();
  return which == 0 ? f(synth_sounds) : which == 1 ? f(synth_loops) : f(synth_sets);
}

namb_synth::Machine& synth_now() { return g->synths[g->synth_part]; }

double synth_get(int part, int f) { return g->p(synth_id(int(NAMB_P_SYNTH) + part * NAMB_SY_STRIDE + f)); }
void synth_put(int part, int f, double v)
{
  g->params[synth_id(int(NAMB_P_SYNTH) + part * NAMB_SY_STRIDE + f)].store(namb_synth::tidy(f, v), std::memory_order_relaxed);
}
int synth_steps(int part) { return int(synth_get(part, namb_synth::Bars)) * 16; }

namb_synth::Sound synth_sound_now(int part)
{
  namb_synth::Sound s;
  s.name = g->synths[part].sound_name;
  for (int f = 0; f < namb_synth::kFields; ++f)
    s.v[f] = synth_get(part, f);
  return s;
}

namb_synth::Loop synth_loop_now(int part)
{
  namb_synth::Loop l;
  l.name = g->synths[part].loop_name;
  l.key = int(synth_get(0, namb_synth::Key));
  l.scale = int(synth_get(0, namb_synth::Scale));
  for (int f = 0; f < namb_synth::kFields; ++f)
    l.v[f] = synth_get(part, f);
  l.notes = g->synths[part].get_notes();
  return l;
}

namb_synth::Set synth_set_now()
{
  namb_synth::Set s;
  s.name = g->synth_set;
  s.key = int(synth_get(0, namb_synth::Key));
  for (int k = 0; k < namb_synth::kParts; ++k)
  {
    s.part[k].sound = synth_sound_now(k);
    s.part[k].loop = synth_loop_now(k);
    for (int f = 0; f < namb_synth::kFields; ++f)
      s.part[k].mix[f] = synth_get(k, f);
  }
  return s;
}

void synth_use(int part, const namb_synth::Sound& s)
{
  for (int f = 0; f < namb_synth::kFields; ++f)
    if (namb_synth::is_sound(f))
      synth_put(part, f, s.v[f]);
  g->synths[part].sound_name = s.name;
  g->synths[part].sound_edited = false;
}

// The loop alone, as it is: the key and the scale stay.
void synth_use_notes(int part, const namb_synth::Loop& l)
{
  for (int f = 0; f < namb_synth::kFields; ++f)
    if (namb_synth::is_loop(f))
      synth_put(part, f, l.v[f]);
  g->synths[part].set_notes(l.notes);
  g->synths[part].loop_name = l.name;
  g->synths[part].loop_edited = false;
}

// Picks a loop. The parts share the key and the scale, so when others play it moves into theirs.
void synth_use(int part, namb_synth::Loop l)
{
  using namespace namb_synth;
  bool alone = true;
  for (int k = 0; k < kParts; ++k)
    alone = alone && (k == part || synth_get(k, On) < 0.5 || g->synths[k].count.load() == 0);
  if (alone)
  {
    if (l.key >= 0)
      synth_put(0, Key, l.key);
    synth_put(0, Scale, l.scale);
  }
  else if (const int to = int(synth_get(0, Scale)); to != l.scale)
  {
    for (auto& n : l.notes)
      n.pitch = rescale(n.pitch, l.scale, to);
    l.notes = tidy_notes(l.notes, l.bars() * 16);
  }
  synth_use_notes(part, l);
}

void synth_use(const namb_synth::Set& s)
{
  using namespace namb_synth;
  if (s.key >= 0)
    synth_put(0, Key, s.key);
  synth_put(0, Scale, s.part[0].loop.scale);
  for (int k = 0; k < kParts; ++k)
  {
    synth_use(k, s.part[k].sound);
    synth_use_notes(k, s.part[k].loop);
    for (int f = 0; f < kFields; ++f)
      if (is_mix(f))
        synth_put(k, f, s.part[k].mix[f]);
  }
  g->synth_set = s.name;
  g->synth_set_edited = false;
}

// Remember the change, and send it to the plugin when this is a linked editor.
void synth_changed(bool set_too = true)
{
  g->synth_dirty = true;
  if (set_too)
    g->synth_set_edited = true;
  namb_link_note(NAMB_LINK_SYNTH, 0, 0, 0.0);
}

// A setting changed: the notes follow a new scale or length.
void synth_param_set(int part, int f, double was, double value)
{
  using namespace namb_synth;
  synth_put(part, f, value);
  g->synth_dirty = true;
  auto& m = g->synths[part];
  if (is_sound(f))
    m.sound_edited = true;
  else if (is_loop(f))
    m.loop_edited = true;
  if (is_sound(f) || is_loop(f) || is_mix(f) || f == Key || f == Scale)
    g->synth_set_edited = true;
  if (f == Key || f == Scale)
    for (auto& x : g->synths)
      x.loop_edited = true;
  if (f == Scale && int(was) != int(synth_get(0, Scale)))
    for (int k = 0; k < kParts; ++k)
    {
      auto v = g->synths[k].get_notes();
      for (auto& n : v)
        n.pitch = rescale(n.pitch, int(was), int(synth_get(0, Scale)));
      g->synths[k].set_notes(tidy_notes(v, synth_steps(k)));
    }
  if (f == Bars)
    m.set_notes(tidy_notes(m.get_notes(), synth_steps(part)));
  // No key stays down on a part the keyboard has left.
  if (f == Keys)
    for (auto& x : g->synths)
      x.ui_hands.push({Hand::AllOff});
}

nlohmann::json synth_json(bool with_play)
{
  using namespace namb_synth;
  nlohmann::json j = set_json(synth_set_now());
  j["format"] = "namblood-synth";
  j["set_edited"] = g->synth_set_edited;
  for (int k = 0; k < kParts; ++k)
  {
    j["parts"][size_t(k)]["sound_edited"] = g->synths[k].sound_edited;
    j["parts"][size_t(k)]["loop_edited"] = g->synths[k].loop_edited;
  }
  for (const int f : {int(Level), int(Route), int(Keys)})
    j[kDefs[f].key] = synth_get(0, f);
  if (with_play)
    j["play"] = synth_get(0, Play);
  return j;
}

void apply_synth_json(const nlohmann::json& given)
{
  using namespace namb_synth;
  if (!given.is_object())
    return;
  const auto flag = [](const nlohmann::json& j, const char* k) { return j.contains(k) && j[k].is_boolean() && j[k].get<bool>(); };
  Set s;
  nlohmann::json j = given;
  // From before there were three parts: that one is the first.
  if (!j.contains("parts") && j.contains("sound") && j.contains("loop"))
  {
    j["parts"] = set_json(set_from(kSets[0]))["parts"];
    for (auto& p : j["parts"])
      p["on"] = 0;
    j["parts"][0] = {{"sound", j["sound"]}, {"loop", j["loop"]}, {"on", 1}, {"sound_edited", flag(j, "sound_edited")}, {"loop_edited", flag(j, "loop_edited")}};
    j["set_edited"] = true;
    j["name"] = "New set";
    if (j["loop"].is_object() && j["loop"].contains("key"))
      j["key"] = j["loop"]["key"];
  }
  if (!set_from_json(j, s))
    return;
  synth_use(s);
  g->synth_set_edited = flag(j, "set_edited");
  for (int k = 0; k < kParts && size_t(k) < j["parts"].size(); ++k)
  {
    g->synths[k].sound_edited = flag(j["parts"][size_t(k)], "sound_edited");
    g->synths[k].loop_edited = flag(j["parts"][size_t(k)], "loop_edited");
  }
  for (const int f : {int(Level), int(Route), int(Keys), int(Play)})
    if (const char* k = kDefs[f].key; j.contains(k) && j[k].is_number())
      synth_put(0, f, j[k].get<double>());
}

// Kept between launches as the drums are, and it never starts by itself.
void save_synth_if_dirty()
{
  if (!g || !g->synth_dirty)
    return;
  g->synth_dirty = false;
  if (!drums_standalone())
    return;
  std::error_code ec;
  std::filesystem::create_directories(to_path(namb_paths::config()), ec);
  std::ofstream(to_path(synth_file())) << synth_json(false).dump(2);
}

void load_synth()
{
  try
  {
    const std::string text = read_file(synth_file());
    if (!text.empty())
      apply_synth_json(nlohmann::json::parse(text));
  }
  catch (...)
  {
  }
  g->synth_dirty = false;
}

uint32_t synth_dice()
{
  static uint32_t s = uint32_t(std::chrono::steady_clock::now().time_since_epoch().count());
  s = s * 1664525u + 1013904223u;
  return s ^ (s >> 15);
}

// The loops as a standard MIDI file: a track with the tempo, then one for each part that plays.
std::string synth_midi_file()
{
  using namespace namb_synth;
  constexpr int kPpq = 480;
  const auto big = [](std::string& s, uint32_t v, int bytes) {
    for (int i = bytes - 1; i >= 0; --i)
      s.push_back(char(v >> (8 * i) & 0xFF));
  };
  const auto wait = [](std::string& s, uint32_t v) {
    char b[5];
    int n = 0;
    do
      b[n++] = char(v & 0x7F);
    while (v >>= 7);
    while (n > 1)
      s.push_back(char(b[--n] | 0x80));
    s.push_back(b[0]);
  };
  std::vector<std::string> tracks;
  std::string head;
  wait(head, 0);
  head += "\xFF\x51\x03";
  big(head, uint32_t(std::lround(60e6 / std::clamp(g->p(NAMB_P_DRUM_TEMPO), 20.0, 400.0))), 3);
  wait(head, 0);
  head += std::string("\xFF\x58\x04\x04\x02\x18\x08", 7);
  tracks.push_back(head);
  int longest = 16;
  for (int k = 0; k < kParts; ++k)
    if (synth_get(k, On) > 0.5)
      longest = std::max(longest, synth_steps(k));
  for (int k = 0; k < kParts; ++k)
  {
    const auto notes = g->synths[k].get_notes();
    if (synth_get(k, On) < 0.5 || notes.empty())
      continue;
    struct Ev
    {
      int tick;
      bool on;
      int note, vel;
    };
    std::vector<Ev> evs;
    const int low = 48 + int(synth_get(0, Key)) + 12 * int(synth_get(k, Octave)), steps = synth_steps(k);
    // A shorter loop goes round as often as the longest one needs.
    for (int from = 0; from < longest; from += steps)
      for (const auto& n : notes)
      {
        const int note = std::clamp(low + n.pitch, 0, 127);
        evs.push_back({(from + n.start) * kPpq / 4, true, note, n.vel});
        evs.push_back({(from + n.start + n.len) * kPpq / 4, false, note, 0});
      }
    std::stable_sort(evs.begin(), evs.end(), [](const Ev& a, const Ev& b) { return a.tick != b.tick ? a.tick < b.tick : a.on < b.on; });
    std::string t;
    const std::string name = clean(g->synths[k].sound_name);
    wait(t, 0);
    t += "\xFF\x03";
    wait(t, uint32_t(name.size()));
    t += name;
    int at = 0;
    for (const auto& e : evs)
    {
      wait(t, uint32_t(e.tick - at));
      at = e.tick;
      t.push_back(char((e.on ? 0x90 : 0x80) | k));
      t.push_back(char(e.note));
      t.push_back(char(e.vel));
    }
    wait(t, uint32_t(longest * kPpq / 4 - at));
    tracks.push_back(t);
  }
  std::string out = "MThd";
  big(out, 6, 4);
  big(out, 1, 2);
  big(out, uint32_t(tracks.size()), 2);
  big(out, kPpq, 2);
  for (size_t i = 0; i < tracks.size(); ++i)
  {
    std::string t = tracks[i];
    if (i == 0)
      wait(t, 0);
    t += std::string("\xFF\x2F\x00", 3);
    out += "MTrk";
    big(out, uint32_t(t.size()), 4);
    out += t;
  }
  return out;
}

// Once round the longest loop, as it sounds with its effects, so that it can be looped: what rings
// on from the time before is in it. An engine of its own plays it, so what is playing goes on.
void synth_wav_file(const std::string& path)
{
  using namespace namb_synth;
  auto rig = nlohmann::json::parse(state_json(""));
  const bool through_rig = synth_get(0, Route) > 0.5;
  // Only the blocks it plays through.
  if (rig.contains("blocks") && rig["blocks"].is_array())
  {
    auto keep = nlohmann::json::array();
    for (const auto& b : rig["blocks"])
      if (const int row = b.value("row", 0); through_rig ? row < NAMB_ROWS : row == NAMB_SYNTH_ROW)
        keep.push_back(b);
    rig["blocks"] = keep;
  }
  rig["synth"] = synth_json(true);
  int steps = 16;
  for (int k = 0; k < kParts; ++k)
    if (synth_get(k, On) > 0.5)
      steps = std::max(steps, synth_steps(k));
  const double bpm = std::clamp(g->p(NAMB_P_DRUM_TEMPO), 40.0, 240.0), swing = g->p(NAMB_P_DRUM_SWING);
  const int drum_steps = g->drums.steps.load();
  const auto frames = size_t(std::llround(steps * 0.25 * 60.0 / bpm * kRate));
  // The run-up: long enough for every echo to be there.
  const size_t before = std::min(frames, size_t(8 * kRate));
  Engine* app = g;
  midi_deaf.store(true);
  { std::lock_guard<std::mutex> lock(midi_in_mu); } // whoever was in is out
  void* own = namb_instance_new();
  std::string error;
  try
  {
    const std::string text = rig.dump();
    if (namb_state_apply(reinterpret_cast<const uint8_t*>(text.data()), text.size()) != 0)
      throw std::runtime_error(g->error);
    g->params[int(NAMB_P_SYNTH) + Play] = 1;
    g->params[int(NAMB_P_SYNTH) + Record] = 0;
    g->params[NAMB_P_DRUM_PLAY] = 0;
    g->params[NAMB_P_DRUM_SWING] = swing;
    g->drums.steps.store(drum_steps);
    constexpr int kBlock = 512;
    if (namb_host_start(own, kRate, kBlock) != 0)
      throw std::runtime_error("could not start");
    ma_encoder enc;
    const auto cfg = ma_encoder_config_init(ma_encoding_format_wav, ma_format_f32, 2, ma_uint32(kRate));
    if (open_encoder(path, cfg, enc) != MA_SUCCESS)
      throw std::runtime_error("cannot write " + path);
    std::vector<float> quiet(kBlock, 0.0f), l(kBlock), r(kBlock), both(kBlock * 2);
    const double per = bpm / (60.0 * kRate), from = steps * 0.25 - double(before) * per;
    for (size_t at = 0; at < before + frames;)
    {
      const int n = int(std::min<size_t>(kBlock, (at < before ? before : before + frames) - at));
      namb_host_transport(own, 1, from + double(at) * per, bpm);
      namb_host_process(own, quiet.data(), l.data(), r.data(), n);
      if (at >= before)
      {
        for (int i = 0; i < n; ++i)
        {
          both[size_t(i) * 2] = l[size_t(i)];
          both[size_t(i) * 2 + 1] = r[size_t(i)];
        }
        ma_encoder_write_pcm_frames(&enc, both.data(), ma_uint64(n), nullptr);
      }
      at += size_t(n);
    }
    ma_encoder_uninit(&enc);
  }
  catch (const std::exception& ex)
  {
    error = ex.what();
  }
  namb_host_stop(own);
  namb_instance_free(own);
  g = app;
  midi_deaf.store(false);
  if (!error.empty())
    throw std::runtime_error(error);
}
} // namespace

int32_t namb_synth_part(int32_t part)
{
  if (namb_init() != 0 && g == nullptr)
    return 0;
  if (part >= 0 && part < namb_synth::kParts)
    g->synth_part = part;
  return g->synth_part;
}

uint64_t namb_synth_notes(uint8_t* buf, size_t cap) { return g ? copy_out(namb_synth::notes_text(synth_now().get_notes()), buf, cap) : 0; }

void namb_synth_set_notes(const uint8_t* text, size_t len)
{
  if (namb_init() != 0 && g == nullptr)
    return;
  synth_now().set_notes(namb_synth::tidy_notes(namb_synth::notes_from_text(to_string(text, len)), synth_steps(g->synth_part)));
  synth_now().loop_edited = true;
  synth_changed();
}

uint64_t namb_synth_scales(uint8_t* buf, size_t cap)
{
  std::string s;
  for (const auto& d : namb_synth::kScales)
  {
    s += std::string(d.name) + "\t";
    for (int i = 0; i < d.n; ++i)
      s += (i ? "," : "") + std::to_string(d.t[i]);
    s += "\n";
  }
  return copy_out(s, buf, cap);
}

uint64_t namb_synth_list(int32_t which, uint8_t* buf, size_t cap)
{
  std::string s;
  with_list(which, [&](const auto& list) {
    for (const auto& x : list)
      s += clean(x.group) + "\t" + clean(x.name) + "\t" + (x.user ? "1" : "0") + "\n";
  });
  return copy_out(s, buf, cap);
}

static const std::string& synth_name_now(int which) { return which == 0 ? synth_now().sound_name : which == 1 ? synth_now().loop_name : g->synth_set; }

int32_t namb_synth_current(int32_t which)
{
  if (!g)
    return -1;
  return with_list(which, [&](const auto& list) {
    for (size_t i = 0; i < list.size(); ++i)
      if (list[i].name == synth_name_now(which))
        return int32_t(i);
    return int32_t(-1);
  });
}

uint64_t namb_synth_name(int32_t which, uint8_t* buf, size_t cap) { return g ? copy_out(clean(synth_name_now(which)), buf, cap) : 0; }

int32_t namb_synth_edited(int32_t which)
{
  return g && (which == 0 ? synth_now().sound_edited : which == 1 ? synth_now().loop_edited : g->synth_set_edited) ? 1 : 0;
}

int32_t namb_synth_pick(int32_t which, int32_t index)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  synth_lists();
  if (index < 0 || size_t(index) >= (which == 0 ? synth_sounds.size() : which == 1 ? synth_loops.size() : synth_sets.size()))
    return -1;
  if (which == 0)
    synth_use(g->synth_part, synth_sounds[size_t(index)]);
  else if (which == 1)
    synth_use(g->synth_part, synth_loops[size_t(index)]);
  else
    synth_use(synth_sets[size_t(index)]);
  synth_changed(which != 2);
  return 0;
}

int32_t namb_synth_save(int32_t which, const uint8_t* name, size_t len)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  std::string n = clean(to_string(name, len));
  while (!n.empty() && std::isspace(static_cast<unsigned char>(n.back())))
    n.pop_back();
  while (!n.empty() && std::isspace(static_cast<unsigned char>(n.front())))
    n.erase(n.begin());
  if (n.empty())
  {
    set_error(which == 0 ? "Give the sound a name." : which == 1 ? "Give the loop a name." : "Give the set a name.");
    return -1;
  }
  const bool taken = with_list(which, [&](const auto& list) {
    for (const auto& x : list)
      if (!x.user && lower(x.name) == lower(n))
        return true;
    return false;
  });
  if (taken)
  {
    set_error("\"" + n + "\" is a built-in one. Pick another name.");
    return -1;
  }
  nlohmann::json j = which == 0   ? namb_synth::sound_json(synth_sound_now(g->synth_part))
                     : which == 1 ? namb_synth::loop_json(synth_loop_now(g->synth_part))
                                  : namb_synth::set_json(synth_set_now());
  j["name"] = n;
  try
  {
    std::error_code ec;
    std::filesystem::create_directories(to_path(synth_dir(which)), ec);
    const std::string file = synth_dir(which) + "/" + safe_name(n) + ".json";
    std::ofstream out(to_path(file));
    out << j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
    out.close();
    if (!out)
      throw std::runtime_error("could not write " + file);
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not save it: ") + ex.what());
    return -1;
  }
  (which == 0 ? synth_now().sound_name : which == 1 ? synth_now().loop_name : g->synth_set) = n;
  (which == 0 ? synth_now().sound_edited : which == 1 ? synth_now().loop_edited : g->synth_set_edited) = false;
  load_synth_lists();
  synth_changed(which != 2);
  return namb_synth_current(which);
}

int32_t namb_synth_delete(int32_t which, int32_t index)
{
  const std::string file = with_list(which, [&](const auto& list) { return index >= 0 && size_t(index) < list.size() && list[size_t(index)].user ? list[size_t(index)].file : std::string(); });
  if (file.empty())
    return -1;
  std::error_code ec;
  std::filesystem::remove(to_path(file), ec);
  load_synth_lists();
  return ec ? -1 : 0;
}

void namb_synth_surprise(int32_t which)
{
  if (namb_init() != 0 && g == nullptr)
    return;
  auto& m = synth_now();
  if (which == 0)
  {
    synth_use(g->synth_part, namb_synth::random_sound(synth_dice()));
    m.sound_edited = true;
  }
  else
  {
    m.set_notes(namb_synth::random_notes(synth_dice(), int(synth_get(0, namb_synth::Scale)), synth_steps(g->synth_part) / 16));
    m.loop_name = "Surprise";
    m.loop_edited = true;
  }
  synth_changed();
}

void namb_synth_play_note(int32_t pitch)
{
  if (!g || pitch < 0 || pitch > namb_synth::kTopNote)
    return;
  synth_now().audition.store(pitch);
  namb_link_note(NAMB_LINK_SYNTH_NOTE, pitch, g->synth_part, 0.0);
}

void namb_synth_key(int32_t note, int32_t vel)
{
  if (!g || note < 0 || note > 127)
    return;
  if (g->running)
    synth_now().ui_hands.push({namb_synth::Hand::KeyDown, uint8_t(note), float(std::clamp(vel, 0, 127)) / 127.0f});
  namb_link_note(NAMB_LINK_SYNTH_KEY, note, vel, double(g->synth_part));
}

int32_t namb_synth_take(void)
{
  if (!g)
    return 0;
  bool any = false;
  for (int k = 0; k < namb_synth::kParts; ++k)
  {
    auto& m = g->synths[k];
    std::vector<namb_synth::Note> v;
    for (namb_synth::Take t; m.takes.pop(t);)
    {
      if (v.empty())
        v = m.get_notes();
      v.push_back(namb_synth::note_from(t, int(synth_get(0, namb_synth::Key)), synth_steps(k)));
    }
    if (v.empty())
      continue;
    m.set_notes(namb_synth::tidy_notes(v, synth_steps(k)));
    m.loop_edited = true;
    any = true;
  }
  if (any)
    synth_changed();
  return any ? 1 : 0;
}

int32_t namb_synth_export(int32_t kind, const uint8_t* path, size_t len)
{
  if (!g)
    return -1;
  const std::string file = to_string(path, len);
  try
  {
    if (kind == 1)
    {
      synth_wav_file(file);
      return 0;
    }
    std::ofstream out(to_path(file), std::ios::binary);
    const std::string body = synth_midi_file();
    out.write(body.data(), std::streamsize(body.size()));
    out.close();
    if (!out)
      throw std::runtime_error("cannot write " + file);
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not write the loop: ") + ex.what());
    return -1;
  }
}

uint64_t namb_synth_state(uint8_t* buf, size_t cap) { return g ? copy_out(synth_json(false).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), buf, cap) : 0; }

int32_t namb_synth_state_apply(const uint8_t* text, size_t len)
{
  if (!g)
    return -1;
  try
  {
    const auto j = nlohmann::json::parse(to_string(text, len));
    apply_synth_json(j);
    synth_changed(false);
    return 0;
  }
  catch (...)
  {
    return -1;
  }
}

// ---------------------------------------------------------------------------
// MIDI control.

namespace {

std::string midi_file() { return namb_paths::config() + "/midi.json"; }

void midi_note_maps(Engine& e);

void midi_save(Engine& e)
{
  midi_note_maps(e);
  nlohmann::json j = {{"programs", e.midi.programs}, {"maps", nlohmann::json::array()}};
  {
    std::lock_guard<std::mutex> lock(e.midi.mu);
    for (const auto& m : e.midi.maps)
      j["maps"].push_back({{"target", m.target}, {"kind", m.kind}, {"ch", m.ch}, {"num", m.num}, {"mode", m.mode}});
  }
  std::error_code ec;
  std::filesystem::create_directories(to_path(midi_file()).parent_path(), ec);
  const std::string tmp = midi_file() + ".tmp";
  {
    std::ofstream f(to_path(tmp));
    f << j.dump(2);
  }
  std::filesystem::rename(to_path(tmp), to_path(midi_file()), ec);
  e.midi.version.fetch_add(1);
}

std::string note_name(int n)
{
  static const char* names[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
  return std::string(names[n % 12]) + std::to_string(n / 12 - 1);
}

// Which notes and controllers are mapped to something, for the audio thread: those don't play the synth.
void midi_note_maps(Engine& e)
{
  uint64_t bits[2][16][2] = {};
  {
    std::lock_guard<std::mutex> lock(e.midi.mu);
    for (const auto& m : e.midi.maps)
      for (int ch = 0; ch < 16; ++ch)
        if ((m.ch < 0 || m.ch == ch) && m.kind >= 0 && m.kind < 2)
          bits[m.kind][ch][(m.num & 127) >> 6] |= 1ull << (m.num & 63);
  }
  for (int k = 0; k < 2; ++k)
    for (int ch = 0; ch < 16; ++ch)
      for (int w = 0; w < 2; ++w)
        e.midi.mapped[k][ch][w].store(bits[k][ch][w], std::memory_order_relaxed);
}

// A MIDI keyboard plays the synth (the thread the message came on: the audio thread in a plugin).
void midi_play(Engine& e, int status, int d1, int d2)
{
  using namb_synth::Hand;
  const int part = int(e.p(int(NAMB_P_SYNTH) + namb_synth::Keys)) - 1;
  if (part < 0 || part >= namb_synth::kParts || !e.running)
    return;
  const int type = status & 0xF0, ch = status & 15;
  d1 &= 127;
  d2 &= 127;
  const auto mapped = [&](int kind) { return (e.midi.mapped[kind][ch][d1 >> 6].load(std::memory_order_relaxed) >> (d1 & 63) & 1) != 0; };
  auto& to = e.synths[part].midi_hands;
  if (type == 0x80 || (type == 0x90 && d2 == 0))
    to.push({Hand::KeyDown, uint8_t(d1), 0.0f});
  else if (type == 0x90)
  {
    // A key pressed to teach a mapping isn't played, nor one that already does something.
    if (e.midi.learn.load() < 0 && !mapped(1))
      to.push({Hand::KeyDown, uint8_t(d1), float(d2) / 127.0f});
  }
  else if (type == 0xE0)
    to.push({Hand::Bend, 0, float((d1 | d2 << 7) - 8192) / 8192.0f});
  else if (type == 0xB0 && (d1 == 120 || d1 == 123))
    to.push({Hand::AllOff});
  else if (type == 0xB0 && (d1 == 1 || d1 == 64) && !mapped(0))
    to.push({d1 == 1 ? Hand::Wheel : Hand::Pedal, 0, float(d2) / 127.0f});
}

// One message, acted on (main thread, or CoreMIDI's).
int midi_act(Engine& e, int status, int d1, int d2)
{
  const int type = status & 0xF0, ch = status & 0x0F;
  int kind = -1, num = d1, val = d2;
  if (type == 0xB0)
    kind = 0;
  else if (type == 0x90 || type == 0x80)
  {
    kind = 1;
    if (type == 0x80)
      val = 0;
  }
  else if (type == 0xC0)
  {
    e.midi.last = "Program " + std::to_string(d1 + 1) + " · ch " + std::to_string(ch + 1);
    if (e.midi.programs)
    {
      e.midi.preset.store(d1);
      e.midi.changes.fetch_add(1);
    }
    return 1;
  }
  else
    return 0;
  num &= 127;
  val &= 127;
  e.midi.last = (kind == 0 ? "CC " + std::to_string(num) : "Note " + note_name(num)) + " · " + std::to_string(val) +
                " · ch " + std::to_string(ch + 1);
  const int before = e.midi.held[kind][ch][num];
  e.midi.held[kind][ch][num] = uint8_t(val);
  const bool press = val >= 64 && before < 64;

  // Learning: this controller is the one for the target (a note learns on its press).
  const int learn = e.midi.learn.load();
  if (learn >= 0 && (kind == 0 || val > 0))
  {
    {
      std::lock_guard<std::mutex> lock(e.midi.mu);
      auto& maps = e.midi.maps;
      maps.erase(std::remove_if(maps.begin(), maps.end(), [&](const namb_midi::Map& m) { return m.target == learn; }), maps.end());
      namb_midi::Map m;
      m.target = learn;
      m.kind = kind;
      m.ch = ch;
      m.num = num;
      // A note, or a controller that springs back, flips a switch on each press.
      m.mode = 0;
      maps.push_back(m);
    }
    e.midi.learn.store(-1);
    midi_save(e);
    e.midi.changes.fetch_add(1);
    return 1;
  }

  std::vector<namb_midi::Map> hits;
  {
    std::lock_guard<std::mutex> lock(e.midi.mu);
    for (const auto& m : e.midi.maps)
      if (m.kind == kind && m.num == num && (m.ch < 0 || m.ch == ch))
        hits.push_back(m);
  }
  int done = 0;
  for (const auto& m : hits)
  {
    const int t = m.target;
    if (namb_midi::is_action(t))
    {
      if (!press)
        continue;
      if (t == NAMB_MIDI_TAP)
        namb_drum_tap();
      else if (t == NAMB_MIDI_FILL)
        namb_drum_fill();
      else
        e.midi.preset.store(t == NAMB_MIDI_PRESET_NEXT ? 1000 : 999);
    }
    else if (namb_midi::is_switch(t))
    {
      const bool block = t >= NAMB_MIDI_BLOCK && t < NAMB_MIDI_TAP;
      const int id = namb_midi::param_of(t);
      const double now = block ? namb_block_get(t - NAMB_MIDI_BLOCK, NAMB_B_ENABLED) : e.p(id);
      double next = now;
      if (m.mode == 1)
        next = val >= 64 ? 1.0 : 0.0;
      else if (press)
        next = now > 0.5 ? 0.0 : 1.0;
      if (next == now)
        continue;
      if (block)
        namb_block_set(t - NAMB_MIDI_BLOCK, NAMB_B_ENABLED, next);
      else
        namb_set_param(id, next);
    }
    else
    {
      double lo = 0, hi = 1;
      if (!namb_midi::range_of(t, lo, hi))
        continue;
      // A filter is swept evenly to the ear, not in hertz.
      const double x = double(val) / 127.0;
      namb_set_param(namb_midi::param_of(t), namb_midi::synth_field(t) == NAMB_SY_CUTOFF ? lo * std::pow(hi / lo, x) : lo + (hi - lo) * x);
    }
    ++done;
  }
  if (done > 0)
    e.midi.changes.fetch_add(1);
  return done;
}

// From a MIDI device, on whichever thread it comes.

void midi_in(int status, int d1, int d2)
{
  if (midi_deaf.load())
    return;
  std::lock_guard<std::mutex> lock(midi_in_mu);
  if (g == nullptr || midi_deaf.load())
    return;
  // As a plugin's editor: the DAW hears the keyboard itself.
  if (!namb_linked())
    midi_play(*g, status, d1, d2);
  midi_act(*g, status, d1, d2);
}

// The app listens to every MIDI source there is, and to new ones as they come.
std::mutex midi_src_mu;
std::vector<std::string> midi_src_names;

#if defined(__APPLE__)
MIDIClientRef midi_client = 0;
MIDIPortRef midi_port = 0;

void midi_connect_all()
{
  if (midi_port == 0)
    return;
  std::vector<std::string> names;
  const ItemCount n = MIDIGetNumberOfSources();
  for (ItemCount i = 0; i < n; ++i)
  {
    MIDIEndpointRef src = MIDIGetSource(i);
    MIDIPortConnectSource(midi_port, src, nullptr); // a source already connected stays so
    CFStringRef name = nullptr;
    if (MIDIObjectGetStringProperty(src, kMIDIPropertyDisplayName, &name) == noErr && name != nullptr)
    {
      char buf[256] = {};
      CFStringGetCString(name, buf, sizeof buf, kCFStringEncodingUTF8);
      CFRelease(name);
      names.push_back(buf);
    }
  }
  std::lock_guard<std::mutex> lock(midi_src_mu);
  midi_src_names = std::move(names);
}

void midi_read(const MIDIPacketList* list, void*, void*)
{
  if (g == nullptr)
    return;
  const MIDIPacket* pk = &list->packet[0];
  for (UInt32 i = 0; i < list->numPackets; ++i)
  {
    int status = 0;
    for (UInt16 b = 0; b < pk->length;)
    {
      const uint8_t c = pk->data[b];
      if (c >= 0xF8) { ++b; continue; } // clock and other real-time bytes
      if (c & 0x80) { status = c; ++b; }
      if (status == 0 || status >= 0xF0) { ++b; continue; }
      const int type = status & 0xF0;
      const int need = (type == 0xC0 || type == 0xD0) ? 1 : 2;
      if (b + need > pk->length)
        break;
      const int d1 = pk->data[b], d2 = need == 2 ? pk->data[b + 1] : 0;
      b = UInt16(b + need);
      midi_in(status, d1, d2);
    }
    pk = MIDIPacketNext(pk);
  }
}

void midi_notify(const MIDINotification* n, void*)
{
  if (n->messageID == kMIDIMsgSetupChanged)
    midi_connect_all();
}

int32_t midi_platform_open()
{
  if (midi_client != 0)
    return 0;
  if (MIDIClientCreate(CFSTR("NAM Blood"), midi_notify, nullptr, &midi_client) != noErr)
    return -1;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  if (MIDIInputPortCreate(midi_client, CFSTR("in"), midi_read, nullptr, &midi_port) != noErr)
    return -1;
#pragma clang diagnostic pop
  midi_connect_all();
  return 0;
}

#elif defined(__linux__)
// ALSA sequencer: one input port, connected to every readable port there is and to new ones
// as the system announces them.
snd_seq_t* midi_seq = nullptr;
int midi_port = -1;

void midi_connect_all()
{
  std::vector<std::string> names;
  snd_seq_client_info_t* ci;
  snd_seq_port_info_t* pi;
  snd_seq_client_info_alloca(&ci);
  snd_seq_port_info_alloca(&pi);
  const int me = snd_seq_client_id(midi_seq);
  snd_seq_client_info_set_client(ci, -1);
  while (snd_seq_query_next_client(midi_seq, ci) >= 0)
  {
    const int client = snd_seq_client_info_get_client(ci);
    if (client == me || client == SND_SEQ_CLIENT_SYSTEM)
      continue;
    snd_seq_port_info_set_client(pi, client);
    snd_seq_port_info_set_port(pi, -1);
    while (snd_seq_query_next_port(midi_seq, pi) >= 0)
    {
      const unsigned caps = snd_seq_port_info_get_capability(pi);
      const unsigned want = SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ;
      if ((caps & want) != want || (snd_seq_port_info_get_type(pi) & SND_SEQ_PORT_TYPE_MIDI_GENERIC) == 0)
        continue;
      snd_seq_connect_from(midi_seq, midi_port, client, snd_seq_port_info_get_port(pi)); // fails harmlessly when connected
      names.push_back(snd_seq_port_info_get_name(pi));
    }
  }
  std::lock_guard<std::mutex> lock(midi_src_mu);
  midi_src_names = std::move(names);
}

void midi_thread()
{
  for (;;)
  {
    snd_seq_event_t* ev = nullptr;
    if (snd_seq_event_input(midi_seq, &ev) < 0 || ev == nullptr)
      continue;
    if (g == nullptr)
      continue;
    switch (ev->type)
    {
    case SND_SEQ_EVENT_CONTROLLER:
      midi_in(0xB0 | (ev->data.control.channel & 15), int(ev->data.control.param) & 127, int(ev->data.control.value) & 127);
      break;
    case SND_SEQ_EVENT_PGMCHANGE:
      midi_in(0xC0 | (ev->data.control.channel & 15), int(ev->data.control.value) & 127, 0);
      break;
    case SND_SEQ_EVENT_PITCHBEND:
      midi_in(0xE0 | (ev->data.control.channel & 15), (int(ev->data.control.value) + 8192) & 127, (int(ev->data.control.value) + 8192) >> 7 & 127);
      break;
    case SND_SEQ_EVENT_NOTEON:
      midi_in(0x90 | (ev->data.note.channel & 15), ev->data.note.note & 127, ev->data.note.velocity & 127);
      break;
    case SND_SEQ_EVENT_NOTEOFF:
      midi_in(0x80 | (ev->data.note.channel & 15), ev->data.note.note & 127, ev->data.note.velocity & 127);
      break;
    case SND_SEQ_EVENT_PORT_START:
    case SND_SEQ_EVENT_PORT_EXIT:
    case SND_SEQ_EVENT_CLIENT_START:
    case SND_SEQ_EVENT_CLIENT_EXIT:
      midi_connect_all();
      break;
    default:
      break;
    }
  }
}

int32_t midi_platform_open()
{
  if (midi_seq != nullptr)
    return 0;
  if (snd_seq_open(&midi_seq, "default", SND_SEQ_OPEN_INPUT, 0) < 0)
  {
    midi_seq = nullptr;
    return -1;
  }
  snd_seq_set_client_name(midi_seq, "NAM Blood");
  midi_port = snd_seq_create_simple_port(midi_seq, "in", SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE,
                                         SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
  if (midi_port < 0)
    return -1;
  snd_seq_connect_from(midi_seq, midi_port, SND_SEQ_CLIENT_SYSTEM, SND_SEQ_PORT_SYSTEM_ANNOUNCE);
  midi_connect_all();
  std::thread(midi_thread).detach();
  return 0;
}

#elif defined(_WIN32)
// WinMM: every MIDI input there is, looked for again every few seconds.
std::mutex midi_dev_mu;
std::vector<HMIDIIN> midi_ins;
bool midi_started = false;

void CALLBACK midi_in_proc(HMIDIIN, UINT msg, DWORD_PTR, DWORD_PTR p1, DWORD_PTR)
{
  if (msg != MIM_DATA || g == nullptr)
    return;
  const int status = int(p1 & 0xFF), d1 = int((p1 >> 8) & 0x7F), d2 = int((p1 >> 16) & 0x7F);
  if (status >= 0x80 && status < 0xF0)
    midi_in(status, d1, d2);
}

void midi_connect_all()
{
  std::lock_guard<std::mutex> dev(midi_dev_mu);
  const UINT n = midiInGetNumDevs();
  if (n == midi_ins.size())
    return;
  for (HMIDIIN h : midi_ins)
  {
    midiInStop(h);
    midiInClose(h);
  }
  midi_ins.clear();
  std::vector<std::string> names;
  for (UINT i = 0; i < n; ++i)
  {
    MIDIINCAPSW caps{};
    if (midiInGetDevCapsW(i, &caps, sizeof caps) != MMSYSERR_NOERROR)
      continue;
    char name[128] = {};
    WideCharToMultiByte(CP_UTF8, 0, caps.szPname, -1, name, sizeof name, nullptr, nullptr);
    HMIDIIN h = nullptr;
    if (midiInOpen(&h, i, DWORD_PTR(&midi_in_proc), 0, CALLBACK_FUNCTION) != MMSYSERR_NOERROR)
      continue;
    midiInStart(h);
    midi_ins.push_back(h);
    names.push_back(name);
  }
  std::lock_guard<std::mutex> lock(midi_src_mu);
  midi_src_names = std::move(names);
}

int32_t midi_platform_open()
{
  if (midi_started)
    return 0;
  midi_started = true;
  midi_connect_all();
  std::thread([] {
    for (;;)
    {
      std::this_thread::sleep_for(std::chrono::seconds(3));
      midi_connect_all();
    }
  }).detach();
  return 0;
}

#else
int32_t midi_platform_open() { return -1; }
#endif

void midi_load(Engine& e)
{
  try
  {
    std::ifstream f(to_path(midi_file()));
    if (!f)
      return;
    const auto j = nlohmann::json::parse(f);
    std::lock_guard<std::mutex> lock(e.midi.mu);
    e.midi.maps.clear();
    e.midi.programs = j.value("programs", true);
    for (const auto& m : j.value("maps", nlohmann::json::array()))
    {
      namb_midi::Map x;
      x.target = m.value("target", 0);
      x.kind = m.value("kind", 0);
      x.ch = m.value("ch", -1);
      x.num = m.value("num", 0);
      x.mode = m.value("mode", 0);
      e.midi.maps.push_back(x);
    }
  }
  catch (...)
  {
  }
}

} // namespace

extern "C" {

int32_t namb_midi_open(void) { return midi_platform_open(); }

uint64_t namb_midi_sources(uint8_t* buf, size_t cap)
{
  std::string out;
  {
    std::lock_guard<std::mutex> lock(midi_src_mu);
    for (const auto& n : midi_src_names)
      out += n + "\n";
  }
  return copy_out(out, buf, cap);
}

void namb_midi_event(int32_t status, int32_t d1, int32_t d2)
{
  if (g)
    midi_in(status, d1, d2);
}

void namb_instance_midi(void* inst, int32_t status, int32_t d1, int32_t d2)
{
  if (auto* e = static_cast<Engine*>(inst))
  {
    midi_play(*e, status, d1, d2);
    e->midi.ring.push(uint8_t(status), uint8_t(d1), uint8_t(d2));
  }
}

int32_t namb_midi_pump(void)
{
  if (!g)
    return 0;
  int32_t n = 0;
  uint32_t ev = 0;
  while (g->midi.ring.pop(ev))
    n += midi_act(*g, int(ev >> 16) & 0xFF, int(ev >> 8) & 0xFF, int(ev) & 0xFF);
  return n;
}

int32_t namb_midi_count(void)
{
  if (!g)
    return 0;
  std::lock_guard<std::mutex> lock(g->midi.mu);
  return int32_t(g->midi.maps.size());
}

uint64_t namb_midi_info(int32_t index, uint8_t* buf, size_t cap)
{
  if (!g)
    return 0;
  std::lock_guard<std::mutex> lock(g->midi.mu);
  if (index < 0 || size_t(index) >= g->midi.maps.size())
    return 0;
  const auto& m = g->midi.maps[size_t(index)];
  return copy_out(std::to_string(m.target) + "\t" + std::to_string(m.kind) + "\t" + std::to_string(m.ch) + "\t" +
                      std::to_string(m.num) + "\t" + std::to_string(m.mode),
                  buf, cap);
}

void namb_midi_remove(int32_t index)
{
  if (!g)
    return;
  {
    std::lock_guard<std::mutex> lock(g->midi.mu);
    if (index < 0 || size_t(index) >= g->midi.maps.size())
      return;
    g->midi.maps.erase(g->midi.maps.begin() + index);
  }
  midi_save(*g);
  namb_link_note(NAMB_LINK_MIDI, 0, 0, 0.0);
}

void namb_midi_set_mode(int32_t index, int32_t mode)
{
  if (!g)
    return;
  {
    std::lock_guard<std::mutex> lock(g->midi.mu);
    if (index < 0 || size_t(index) >= g->midi.maps.size())
      return;
    g->midi.maps[size_t(index)].mode = mode == 1 ? 1 : 0;
  }
  midi_save(*g);
  namb_link_note(NAMB_LINK_MIDI, 0, 0, 0.0);
}

void namb_midi_learn(int32_t target)
{
  if (!g)
    return;
  g->midi.learn.store(target);
  namb_link_note(NAMB_LINK_MIDI_LEARN, target, 0, 0.0);
}

int32_t namb_midi_learning(void) { return g ? g->midi.learn.load() : -1; }
uint32_t namb_midi_version(void) { return g ? g->midi.version.load() : 0; }
uint32_t namb_midi_changes(void) { return g ? g->midi.changes.load() : 0; }

uint64_t namb_midi_last(uint8_t* buf, size_t cap) { return g ? copy_out(g->midi.last, buf, cap) : 0; }

int32_t namb_midi_take_preset(void) { return g ? g->midi.preset.exchange(-1) : -1; }

int32_t namb_midi_programs(void) { return g && g->midi.programs ? 1 : 0; }

void namb_midi_set_programs(int32_t on)
{
  if (!g)
    return;
  g->midi.programs = on != 0;
  midi_save(*g);
  namb_link_note(NAMB_LINK_MIDI, 0, 0, 0.0);
}

void namb_midi_queue_preset(int32_t preset)
{
  if (g && preset >= 0)
    g->midi.preset.store(preset);
}

void namb_midi_reload(void)
{
  if (!g)
    return;
  midi_load(*g);
  g->midi.version.fetch_add(1);
}

} // extern "C"

// ---------------------------------------------------------------------------
// The player's own drum sounds.

namespace {

std::string sounds_file() { return namb_paths::config() + "/sounds.json"; }

void sounds_save()
{
  auto& u = namb_drums::user_sounds();
  nlohmann::json j = nlohmann::json::object();
  for (int l = 0; l < namb_drums::kLanes; ++l)
    if (!u.files[l].empty())
      j[namb_drums::kFiles[l]] = u.files[l];
  std::error_code ec;
  std::filesystem::create_directories(to_path(sounds_file()).parent_path(), ec);
  const std::string tmp = sounds_file() + ".tmp";
  {
    std::ofstream f(to_path(tmp));
    f << j.dump(2);
  }
  std::filesystem::rename(to_path(tmp), to_path(sounds_file()), ec);
  namb_link_note(NAMB_LINK_SOUNDS, 0, 0, 0.0);
}

bool is_audio(const std::filesystem::path& p)
{
  std::string ext = to_utf8(p.extension());
  for (auto& c : ext)
    c = char(std::tolower((unsigned char)c));
  return ext == ".wav" || ext == ".flac" || ext == ".mp3" || ext == ".aif" || ext == ".aiff";
}

} // namespace

extern "C" {

int32_t namb_drum_sound_set(int32_t lane, const uint8_t* paths, size_t len)
{
  std::vector<std::string> files;
  std::string all(reinterpret_cast<const char*>(paths), len), line;
  std::istringstream in(all);
  while (std::getline(in, line))
    if (!line.empty())
      files.push_back(line);
  if (files.empty() || !namb_drums::set_user_sound(lane, files))
  {
    set_error("Could not read that sound. Use WAV, AIFF, FLAC or MP3.");
    return -1;
  }
  sounds_save();
  return 0;
}

void namb_drum_sound_clear(int32_t lane)
{
  for (int l = 0; l < namb_drums::kLanes; ++l)
    if (lane < 0 || l == lane)
      namb_drums::set_user_sound(l, {});
  sounds_save();
}

int32_t namb_drum_sound_folder(const uint8_t* dir, size_t len)
{
  const std::filesystem::path root = to_path(std::string(reinterpret_cast<const char*>(dir), len));
  std::vector<std::string> found[namb_drums::kLanes];
  std::error_code ec;
  for (auto it = std::filesystem::recursive_directory_iterator(root, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
  {
    if (!it->is_regular_file() || !is_audio(it->path()))
      continue;
    // The file's name, or the folder it is in ("Snare/01.wav").
    int lane = namb_drums::lane_for_name(to_utf8(it->path().filename()));
    if (lane < 0)
      lane = namb_drums::lane_for_name(to_utf8(it->path().parent_path().filename()));
    if (lane >= 0 && found[lane].size() < 16)
      found[lane].push_back(to_utf8(it->path()));
  }
  int n = 0;
  for (int l = 0; l < namb_drums::kLanes; ++l)
  {
    std::sort(found[l].begin(), found[l].end());
    if (!found[l].empty() && namb_drums::set_user_sound(l, found[l]))
      ++n;
  }
  if (n == 0)
  {
    set_error("No drum sounds found there. Name the files kick, snare, hat, tom, ride, crash and so on.");
    return 0;
  }
  sounds_save();
  return n;
}

uint64_t namb_drum_sounds(uint8_t* buf, size_t cap)
{
  auto& u = namb_drums::user_sounds();
  std::string out;
  for (int l = 0; l < namb_drums::kLanes; ++l)
  {
    for (size_t i = 0; i < u.files[l].size(); ++i)
      out += (i ? "\t" : "") + u.files[l][i];
    out += "\n";
  }
  return copy_out(out, buf, cap);
}

void namb_drum_sounds_reload(void)
{
  std::vector<std::string> want[namb_drums::kLanes];
  try
  {
    std::ifstream f(to_path(sounds_file()));
    if (f)
    {
      const auto j = nlohmann::json::parse(f);
      for (int l = 0; l < namb_drums::kLanes; ++l)
        if (j.contains(namb_drums::kFiles[l]) && j[namb_drums::kFiles[l]].is_array())
          for (const auto& x : j[namb_drums::kFiles[l]])
            if (x.is_string())
              want[l].push_back(x.get<std::string>());
    }
  }
  catch (...)
  {
  }
  auto& u = namb_drums::user_sounds();
  for (int l = 0; l < namb_drums::kLanes; ++l)
    if (want[l] != u.files[l])
      namb_drums::set_user_sound(l, want[l]); // a file that has gone leaves the piece on the kit's
}

} // extern "C"
