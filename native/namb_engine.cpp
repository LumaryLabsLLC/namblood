// namb_engine.cpp: real-time NAM amp-sim engine behind the C ABI in namb.h.
//
// Signal chain (mono until the cab):
//   input gain -> noise gate trigger -> NAM model -> gate gain -> tone stack
//   -> cab IR (mono or stereo) -> normalize + output gain -> stereo out
//
// Threading: the UI thread owns every namb_* call. The audio thread only reads the
// "active" objects and atomics. New models, IRs and DI files are built and Reset() on the
// UI thread, then handed to the audio thread through a flag it checks at block start, so
// the audio thread never allocates, locks or frees.

#include "namb.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "NAM/dsp.h"
#include "NAM/get_dsp.h"
#include "json.hpp"

#include "../third_party/miniaudio/miniaudio.h"

namespace
{

constexpr double kRate = 48000.0;  // engine rate; miniaudio converts to and from the device
constexpr int kMaxBlock = 4096;    // largest chunk handed to the models
constexpr double kTargetLoudnessDb = -18.0;
// Cab IRs are stored near full scale; scale them the way the NAM plugin does.
constexpr double kIrGainDb = -18.0;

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

  void update(double fs, double b, double m, double t)
  {
    if (b != last[0])
      bass.set_low_shelf(fs, 150.0, (b - 5.0) * 2.4);
    if (m != last[1])
      mid.set_peak(fs, 650.0, (m - 5.0) * 2.0, 0.7);
    if (t != last[2])
      treble.set_high_shelf(fs, 2200.0, (t - 5.0) * 2.4);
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

  Hot<nam::DSP> model;
  Hot<nam::DSP> ir;
  Hot<DiBuffer> di;

  // UI-thread view of what is loaded.
  std::string model_info;
  double model_loudness_db = 0.0;
  bool model_has_loudness = false;
  std::atomic<double> normalize_db{0.0};

  std::atomic<double> params[NAMB_P_COUNT];

  // Audio-thread state.
  Gate gate;
  ToneStack tone;
  std::vector<double> buf_in, buf_amp, buf_l, buf_r;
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
    params[NAMB_P_IR_ON] = 1.0;
    params[NAMB_P_NORMALIZE] = 1.0;
    params[NAMB_P_TONE_ON] = 1.0;
    buf_in.assign(kMaxBlock, 0.0);
    buf_amp.assign(kMaxBlock, 0.0);
    buf_l.assign(kMaxBlock, 0.0);
    buf_r.assign(kMaxBlock, 0.0);
  }

  double p(int id) const { return params[id].load(std::memory_order_relaxed); }

  // Runs one chunk (n <= kMaxBlock) through the chain. `in` is mono; writes l/r.
  void process_chunk(const float* in_src, int in_stride, int n, float* out, int out_channels)
  {
    const double fs = kRate;
    const double in_target = db_to_gain(p(NAMB_P_INPUT_DB));
    const double out_target =
      db_to_gain(p(NAMB_P_OUTPUT_DB) + (p(NAMB_P_NORMALIZE) > 0.5 ? normalize_db.load() : 0.0));
    const double gate_db = p(NAMB_P_GATE_DB);
    const bool bypass = p(NAMB_P_BYPASS) > 0.5;
    const bool ir_on = p(NAMB_P_IR_ON) > 0.5;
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

    // Gate trigger, computed before the amp.
    std::vector<double>& gate_gain = buf_r; // reuse as scratch until the cab stage
    for (int i = 0; i < n; ++i)
      gate_gain[i] = gate.trigger(buf_in[i], fs, gate_db);
    gate.reduction_db = gain_to_db(gate.gain);

    // Amp.
    nam::DSP* m = model.active;
    if (m != nullptr && !bypass)
    {
      double* ins[1] = {buf_in.data()};
      double* outs[1] = {buf_amp.data()};
      if (m->NumInputChannels() == 1 && m->NumOutputChannels() == 1)
        m->process(ins, outs, n);
      else
        std::copy(buf_in.begin(), buf_in.begin() + n, buf_amp.begin());
    }
    else
    {
      std::copy(buf_in.begin(), buf_in.begin() + n, buf_amp.begin());
    }

    // Gate gain, tone stack.
    if (tone_on)
      tone.update(fs, p(NAMB_P_BASS), p(NAMB_P_MID), p(NAMB_P_TREBLE));
    for (int i = 0; i < n; ++i)
    {
      double y = buf_amp[i] * gate_gain[i];
      if (tone_on)
        y = tone.tick(y);
      buf_amp[i] = y;
    }

    // Cab.
    nam::DSP* c = ir.active;
    bool stereo = false;
    if (c != nullptr && ir_on && c->NumInputChannels() == 1)
    {
      double* ins[1] = {buf_amp.data()};
      if (c->NumOutputChannels() >= 2)
      {
        double* outs[2] = {buf_l.data(), buf_r.data()};
        c->process(ins, outs, n);
        stereo = true;
      }
      else
      {
        double* outs[1] = {buf_l.data()};
        c->process(ins, outs, n);
      }
    }
    else
    {
      std::copy(buf_amp.begin(), buf_amp.begin() + n, buf_l.begin());
    }

    // Output.
    const double ir_scale = (c != nullptr && ir_on) ? db_to_gain(kIrGainDb) : 1.0;
    double peak_out = 0.0;
    for (int i = 0; i < n; ++i)
    {
      out_gain_smooth = smooth * out_gain_smooth + (1 - smooth) * out_target;
      double l = buf_l[i] * out_gain_smooth * ir_scale;
      double r = stereo ? buf_r[i] * out_gain_smooth * ir_scale : l;
      // Soft safety limit so a hot model cannot hit the speakers at full scale.
      l = std::tanh(l);
      r = std::tanh(r);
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
    model.poll();
    ir.poll();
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
    di_pos = 0;
    in_gain_smooth = db_to_gain(p(NAMB_P_INPUT_DB));
    out_gain_smooth = db_to_gain(p(NAMB_P_OUTPUT_DB));
    xruns = 0;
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
  delete g->model.active;
  delete g->ir.active;
  delete g->di.active;
  delete g;
  g = nullptr;
}

uint64_t namb_last_error(uint8_t* buf, size_t cap) { return g ? copy_out(g->error, buf, cap) : 0; }

int32_t namb_load_model(const uint8_t* path, size_t len)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  const std::string file = to_string(path, len);
  try
  {
    nam::dspData data;
    auto dsp = load_dsp(file, data);
    if (dsp->NumInputChannels() != 1 || dsp->NumOutputChannels() != 1)
      throw std::runtime_error("only mono (1 in, 1 out) amp models are supported");

    const auto& md = data.metadata;
    std::string info;
    auto add = [&](const char* k, const std::string& v) {
      if (!v.empty())
        info += std::string(k) + "=" + clean(v) + "\n";
    };
    std::string name = json_str(md, "name");
    add("name", name.empty() ? base_name(file) : name);
    add("file", file);
    add("architecture", data.architecture);
    add("version", data.version);
    add("modeled_by", json_str(md, "modeled_by"));
    add("gear_type", json_str(md, "gear_type"));
    add("gear_make", json_str(md, "gear_make"));
    add("gear_model", json_str(md, "gear_model"));
    add("tone_type", json_str(md, "tone_type"));
    add("input_level_dbu", json_str(md, "input_level_dbu"));
    add("output_level_dbu", json_str(md, "output_level_dbu"));
    if (data.expected_sample_rate > 0)
      add("sample_rate", std::to_string(int(data.expected_sample_rate)));

    g->model_has_loudness = dsp->HasLoudness();
    g->model_loudness_db = g->model_has_loudness ? dsp->GetLoudness() : 0.0;
    if (g->model_has_loudness)
    {
      char b[32];
      std::snprintf(b, sizeof b, "%.1f", g->model_loudness_db);
      add("loudness_db", b);
    }
    g->normalize_db = g->model_has_loudness ? kTargetLoudnessDb - g->model_loudness_db : 0.0;
    g->model_info = info;
    g->publish(g->model, dsp.release());
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not load model: ") + ex.what());
    return -1;
  }
}

void namb_clear_model(void)
{
  if (!g)
    return;
  g->publish<nam::DSP>(g->model, nullptr);
  g->model_info.clear();
  g->normalize_db = 0.0;
}

int32_t namb_has_model(void) { return g && !g->model_info.empty() ? 1 : 0; }

uint64_t namb_model_info(uint8_t* buf, size_t cap) { return g ? copy_out(g->model_info, buf, cap) : 0; }

int32_t namb_load_ir(const uint8_t* path, size_t len)
{
  if (namb_init() != 0 && g == nullptr)
    return -1;
  const std::string file = to_string(path, len);
  try
  {
    nam::dspData data;
    auto dsp = load_dsp(file, data);
    if (dsp->NumInputChannels() != 1)
      throw std::runtime_error("the impulse response must take one input");
    g->publish(g->ir, dsp.release());
    return 0;
  }
  catch (const std::exception& ex)
  {
    set_error(std::string("Could not load IR: ") + ex.what());
    return -1;
  }
}

void namb_clear_ir(void)
{
  if (g)
    g->publish<nam::DSP>(g->ir, nullptr);
}

int32_t namb_has_ir(void) { return g && g->ir.active ? 1 : 0; }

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
  g->model.poll();
  g->ir.poll();
  g->di.poll();
  delete g->model.retired;
  delete g->ir.retired;
  delete g->di.retired;
  g->model.retired = g->ir.retired = nullptr;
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
