// namb_drums.h: the drum machine inside each engine. Included by namb_engine.cpp only.
//
// A sampled acoustic kit (assets/drums, built from Karoryfer's CC0 Big Rusty Drums by
// tools/build_drumkit.py) played by a step sequencer: a two-bar groove (bar 2 may repeat bar 1)
// and a one-bar fill, 16 (sixteenths) or 12 (eighth-note triplets) steps to the bar, velocities
// 1..127, swing, a timing feel per groove, and a crash on the bar after each fill.
//
// Every hit is levelled from its measured loudness (kit.json): each piece sits at its own place
// in the mix, and a velocity is one loudness whichever of the three sample layers sounds (the
// layers change the tone). A gentle glue compressor holds the kit together. The kit is loaded
// once per process, the first time drums play, and shared by every engine.
#pragma once

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "namb_paths.h"

namespace namb_drums
{

constexpr int kLanes = 13;
constexpr int kMaxSteps = 16;
constexpr int kLayers = 3;
constexpr int kParts = 3; // 0 bar 1, 1 the fill, 2 bar 2
constexpr double kRate = 48000.0;

// Lane order, the one-letter codes groove patterns use, and the kit's file names.
enum Lane { Kick, Snare, Rimshot, Stick, Hat, HatPedal, HatOpen, Tom1, Tom2, Tom3, Ride, Bell, Crash };
constexpr char kCodes[kLanes + 1] = "KSRCHPOTMFYBX";
inline const char* const kFiles[kLanes] = {"kick", "snare", "rimshot", "stick", "hat", "hatpedal", "hatopen",
                                           "tom1", "tom2", "tom3", "ride", "bell", "crash"};

// Where each piece sits in the mix at full strength, in LU against the snare, and how fast it
// falls with velocity (loudness ~ velocity^curve: cymbals and hi-hats are less dynamic).
constexpr double kMixLU[kLanes] = {0.0, 0.0, 1.0, -6.0, -10.0, -13.0, -6.0, -1.0, -1.0, -1.0, -8.0, -7.0, -4.0};
constexpr double kCurve[kLanes] = {1.8, 2.0, 1.8, 1.6, 1.5, 1.4, 1.5, 1.8, 1.8, 1.8, 1.4, 1.4, 1.5};

// Pattern text: "." off, "1".."9" velocity steps, and the editor's "g" ghost, "x" on, "X" accent.
constexpr uint8_t kDigitVel[10] = {0, 16, 30, 44, 58, 72, 86, 100, 114, 127};
constexpr uint8_t kGhost = 44, kOn = 100, kAccent = 127;

inline uint8_t vel_of(char c)
{
  if (c >= '1' && c <= '9')
    return kDigitVel[c - '0'];
  return c == 'g' ? kGhost : c == 'x' ? kOn : c == 'X' ? kAccent : 0;
}

inline char char_of(uint8_t v)
{
  if (v == 0)
    return '.';
  int best = 1;
  for (int d = 2; d <= 9; ++d)
    if (std::abs(int(kDigitVel[d]) - int(v)) < std::abs(int(kDigitVel[best]) - int(v)))
      best = d;
  return char('0' + best);
}

// ---------------------------------------------------------------------------
// The kit.

struct Hit
{
  std::vector<int16_t> d; // interleaved stereo
  uint32_t frames = 0;
  double lufs = -30.0; // its measured loudness
};

struct Kit
{
  std::atomic<int> state{0}; // 0 not loaded, 1 loading, 2 ready, -1 not found
  std::vector<Hit> hits[kLanes][kLayers];
  double layer_lufs[kLanes][kLayers] = {};
  double ref_lufs = -20.0; // the snare's hardest layer: where the mix is levelled from
  std::string dir;
};

inline Kit& kit()
{
  static Kit k;
  return k;
}

inline int kit_anchor() { return 0; }

// Where a folder of the app's sounds is, known by a file in it: beside the binary in a bundle
// (Contents/Resources/<name>), then in $<env>, then the source tree's assets/<name> (development
// builds and tests). Empty when it is nowhere.
inline std::string find_asset_dir(const std::string& name, const char* probe, const char* env_name)
{
  namespace fs = std::filesystem;
  std::error_code ec;
  std::vector<std::string> tries;
  // The binary (or plugin) this code is in: the folder sits in its bundle's Resources on macOS,
  // beside it on Windows and in Linux's portable folder, or in ../share/nam-blood when installed.
  fs::path bin;
#ifdef _WIN32
  HMODULE mod = nullptr;
  wchar_t wpath[MAX_PATH] = {};
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(&kit_anchor), &mod) &&
      GetModuleFileNameW(mod, wpath, MAX_PATH) > 0)
    bin = fs::path(wpath);
#else
  Dl_info info{};
  if (dladdr(reinterpret_cast<void*>(&kit_anchor), &info) != 0 && info.dli_fname != nullptr)
    bin = fs::path(info.dli_fname);
#endif
  if (!bin.empty())
  {
    const fs::path dir = bin.parent_path();
#if defined(__APPLE__)
    tries.push_back(namb_paths::to_utf8(dir.parent_path() / "Resources" / name));
#else
    tries.push_back(namb_paths::to_utf8(dir / name));
    tries.push_back(namb_paths::to_utf8(dir.parent_path() / "share" / "nam-blood" / name));
    tries.push_back(namb_paths::to_utf8(dir.parent_path() / "Resources" / name)); // a VST3 bundle's Contents/Resources
#endif
  }
  if (const std::string env = namb_paths::env(env_name); !env.empty())
    tries.push_back(env);
#ifdef NAMB_ASSETS_DIR
  tries.push_back(std::string(NAMB_ASSETS_DIR) + "/" + name);
#endif
  for (const auto& t : tries)
    if (fs::exists(namb_paths::to_path(t) / probe, ec))
      return t;
  return "";
}

inline std::string find_kit_dir() { return find_asset_dir("drums", "kick_1_1.flac", "NAMB_DRUMS_DIR"); }

inline ma_result open_decoder(const std::string& path, const ma_decoder_config& cfg, ma_decoder& dec)
{
#ifdef _WIN32
  return ma_decoder_init_file_w(namb_paths::to_path(path).c_str(), &cfg, &dec);
#else
  return ma_decoder_init_file(path.c_str(), &cfg, &dec);
#endif
}

inline bool decode_hit(const std::string& path, Hit& out)
{
  ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, 2, ma_uint32(kRate));
  ma_decoder dec;
  if (open_decoder(path, cfg, dec) != MA_SUCCESS)
    return false;
  std::vector<int16_t> data;
  int16_t buf[4096 * 2];
  for (;;)
  {
    ma_uint64 got = 0;
    if (ma_decoder_read_pcm_frames(&dec, buf, 4096, &got) != MA_SUCCESS || got == 0)
      break;
    data.insert(data.end(), buf, buf + got * 2);
  }
  ma_decoder_uninit(&dec);
  out.frames = uint32_t(data.size() / 2);
  out.d = std::move(data);
  // Without kit.json: an estimate from the first 150 ms (RMS reads about 3 dB above LUFS here).
  double sum = 0;
  const uint32_t n = std::min<uint32_t>(out.frames, uint32_t(0.15 * kRate));
  for (uint32_t i = 0; i < n * 2; ++i)
    sum += double(out.d[i]) * double(out.d[i]);
  out.lufs = n > 0 ? 10.0 * std::log10(sum / (2.0 * n) / (32768.0 * 32768.0) + 1e-12) - 3.0 : -70.0;
  return out.frames > 0;
}

// ---------------------------------------------------------------------------
// The player's own sounds: any piece of the kit can play files of theirs instead (several
// files take turns, like the kit's round robins). They are levelled like the kit's, so they sit
// in the same mix. Swapped in without a lock: a replaced set is kept, as a voice may still play it.

struct UserSounds
{
  std::atomic<const std::vector<Hit>*> lane[kLanes] = {};
  std::vector<std::string> files[kLanes]; // main thread
  std::mutex mu;
  std::vector<std::unique_ptr<std::vector<Hit>>> keep;
};

inline UserSounds& user_sounds()
{
  static UserSounds u;
  return u;
}

// Sets a piece's files ("" back to the kit's). False when none could be read.
inline bool set_user_sound(int lane, const std::vector<std::string>& files)
{
  if (lane < 0 || lane >= kLanes)
    return false;
  UserSounds& u = user_sounds();
  if (files.empty())
  {
    u.lane[lane].store(nullptr, std::memory_order_release);
    u.files[lane].clear();
    return true;
  }
  auto hits = std::make_unique<std::vector<Hit>>();
  std::vector<std::string> read;
  for (const auto& f : files)
  {
    Hit h;
    if (decode_hit(f, h))
    {
      // Trim the silence before the hit, so it lands on the beat.
      uint32_t start = 0;
      while (start < h.frames && std::abs(h.d[start * 2]) < 160 && std::abs(h.d[start * 2 + 1]) < 160)
        ++start;
      if (start > 0 && start < h.frames)
      {
        h.d.erase(h.d.begin(), h.d.begin() + start * 2);
        h.frames -= start;
      }
      hits->push_back(std::move(h));
      read.push_back(f);
    }
  }
  if (hits->empty())
    return false;
  std::lock_guard<std::mutex> lock(u.mu);
  u.lane[lane].store(hits.get(), std::memory_order_release);
  u.keep.push_back(std::move(hits));
  u.files[lane] = read;
  return true;
}

// Which piece a file is for, by its name ("Kick 2.wav", "OH_hat.flac", "floor tom"), or -1.
inline int lane_for_name(std::string name)
{
  for (auto& c : name)
    c = char(std::tolower((unsigned char)c));
  const size_t dot = name.find_last_of('.');
  if (dot != std::string::npos)
    name.resize(dot);
  std::vector<std::string> words;
  std::string w;
  for (char c : name + " ")
  {
    if (std::isalnum((unsigned char)c))
      w += c;
    else if (!w.empty())
    {
      words.push_back(w);
      w.clear();
    }
  }
  auto has = [&](const char* s) { return name.find(s) != std::string::npos; };
  auto word = [&](const char* s) { return std::find(words.begin(), words.end(), s) != words.end(); };
  if (has("rim")) return Rimshot;
  if (has("stick") || has("cross")) return Stick;
  if ((has("hat") || word("hh")) && (has("pedal") || has("foot"))) return HatPedal;
  if ((has("hat") || word("hh") || word("oh")) && (has("open") || word("oh"))) return HatOpen;
  if (has("hat") || word("hh") || word("ch")) return Hat;
  if (has("bell")) return Bell;
  if (has("ride")) return Ride;
  if (has("crash") || has("china") || has("splash")) return Crash;
  if (has("floor") || has("low tom") || has("tom3") || has("tom 3") || has("lowtom")) return Tom3;
  if (has("tom1") || has("tom 1") || has("high tom") || has("hi tom") || has("hitom") || has("rack 1") || has("rack1")) return Tom1;
  if (has("tom")) return Tom2;
  if (has("kick") || word("bd") || word("kd") || has("bass drum") || has("bassdrum")) return Kick;
  if (has("snare") || word("sd") || word("sn")) return Snare;
  return -1;
}

// Starts loading the kit on its own thread, once.
inline void kit_ensure()
{
  Kit& k = kit();
  int expect = 0;
  if (!k.state.compare_exchange_strong(expect, 1))
    return;
  std::thread([] {
    Kit& k = kit();
    k.dir = find_kit_dir();
    if (k.dir.empty())
    {
      k.state.store(-1);
      return;
    }
    nlohmann::json loud = nlohmann::json::object();
    try
    {
      std::ifstream f(namb_paths::to_path(k.dir + "/kit.json"));
      if (f)
        loud = nlohmann::json::parse(f).value("loudness", nlohmann::json::object());
    }
    catch (...)
    {
    }
    for (int lane = 0; lane < kLanes; ++lane)
      for (int layer = 0; layer < kLayers; ++layer)
      {
        double sum = 0;
        for (int rr = 1; rr <= 4; ++rr)
        {
          Hit h;
          const std::string stem = std::string(kFiles[lane]) + "_" + std::to_string(layer + 1) + "_" + std::to_string(rr);
          const std::string f = k.dir + "/" + stem + ".flac";
          if (std::filesystem::exists(namb_paths::to_path(f)) && decode_hit(f, h))
          {
            if (loud.contains(stem) && loud[stem].is_number())
              h.lufs = loud[stem].get<double>();
            sum += h.lufs;
            k.hits[lane][layer].push_back(std::move(h));
          }
        }
        k.layer_lufs[lane][layer] = k.hits[lane][layer].empty() ? -30.0 : sum / double(k.hits[lane][layer].size());
      }
    k.ref_lufs = k.layer_lufs[Snare][kLayers - 1];
    k.state.store(k.hits[Kick][0].empty() ? -1 : 2, std::memory_order_release);
  }).detach();
}

// ---------------------------------------------------------------------------
// Grooves.

struct Groove
{
  std::string style, name;
  int steps = 16;
  double tempo = 100, swing = 50;
  uint8_t main[kLanes][kMaxSteps] = {};
  uint8_t main2[kLanes][kMaxSteps] = {};
  bool own2 = false; // bar 2 has its own pattern (else it repeats bar 1)
  uint8_t fill[kLanes][kMaxSteps] = {};
  float feel[kLanes] = {}; // ms each lane plays behind the beat
  float loose = 2.5f;      // timing spread, ms
  bool user = false;
  std::string file; // user grooves: their .json
};

inline int lane_of(char c)
{
  for (int i = 0; i < kLanes; ++i)
    if (kCodes[i] == c)
      return i;
  return -1;
}

// "K:9.......9.7..... S:....9.......9..." into a pattern.
inline void parse_pattern(const char* text, uint8_t out[kLanes][kMaxSteps])
{
  std::memset(out, 0, kLanes * kMaxSteps);
  const char* p = text;
  while (*p)
  {
    while (*p == ' ')
      ++p;
    if (!*p)
      break;
    const int lane = lane_of(*p);
    p += (p[1] == ':') ? 2 : 1;
    int s = 0;
    while (*p && *p != ' ')
    {
      if (lane >= 0 && s < kMaxSteps)
        out[lane][s] = vel_of(*p);
      ++s;
      ++p;
    }
  }
}

// "S10 H4": the snare 10 ms and the hi-hat 4 ms behind the beat.
inline void parse_feel(const char* text, float out[kLanes])
{
  for (int i = 0; i < kLanes; ++i)
    out[i] = 0;
  std::istringstream in(text ? text : "");
  std::string w;
  while (in >> w)
    if (w.size() >= 2 && lane_of(w[0]) >= 0)
      out[lane_of(w[0])] = std::clamp(std::strtof(w.c_str() + 1, nullptr), 0.0f, 40.0f);
}

struct GrooveDef
{
  const char* style;
  const char* name;
  int steps, tempo, swing;
  float loose;
  const char* feel;
  const char* main;
  const char* main2; // nullptr: bar 2 repeats bar 1
  const char* fill;
};

// The factory grooves. Velocities are written 1..9; every pattern is one bar.
inline const GrooveDef kBuiltin[] = {
  // Rock
  {"Rock", "Straight 8ths", 16, 112, 50, 2.5f, "",
   "K:9.......9.7..... S:....9.......9... H:8.5.7.5.8.5.7.5.",
   "K:9.....6.9.7..... S:....9.......9..3 H:8.5.7.5.8.5.7... O:..............6.",
   "K:9.......9....... S:....9...5678.... H:8.5.7.5......... T:............87.. M:..............8. F:...............9"},
  {"Rock", "Classic rock", 16, 122, 50, 2.5f, "",
   "K:9......79.6..... S:....9.......9... H:8.5.7.5.8.5.7.5.",
   "K:9......79.6...6. S:....9.......9... H:8.5.7.5.8.5.7.5.",
   "K:9.......9....... S:....9...5678.... H:8.5.7.5......... T:............88.. F:..............99"},
  {"Rock", "Ride rock", 16, 128, 50, 2.5f, "",
   "K:9.......9.7..... S:....9.......9... Y:8.5.7.5.8.5.7.5. P:....6.......6...",
   "K:9.....6.9.7..... S:....9.......9..3 Y:8.5.7.5.8.5.7.5. P:....6.......6...",
   "K:9.......9...9... S:....9...9877.... Y:8.5.7.5......... M:............88.. F:..............99"},
  {"Rock", "Half-time", 16, 140, 50, 2.5f, "",
   "K:9.....6.....7... S:........9....... H:8.5.7.5.8.5.7.5.",
   "K:9.....6...6.7... S:........9......4 H:8.5.7.5.8.5.7... O:..............6.",
   "K:9.....6......... S:........9.7.8.8. H:8.5.7.5......... F:............9.9."},
  {"Rock", "Floor tom groove", 16, 100, 50, 3.0f, "",
   "K:9.....7.9....... S:....9.......9... F:8.6.7.6.8.6.7.6.",
   "K:9.....7.9.7..... S:....9.......9..4 F:8.6.7.6.8.6.7.6.",
   "K:9.......9....... S:....9........... F:8.6.7.6..8.8.9.9 T:........9.8.9.8."},
  // Pop
  {"Pop", "Four on the floor", 16, 124, 50, 2.0f, "",
   "K:9...8...9...8... S:....9.......9... H:8.5.7.5.8.5.7.5.",
   "K:9...8...9...8.5. S:....9.......9... H:8.5.7.5.8.5.7... O:..............7.",
   "K:9...8...9...8... S:....9...6.7.8889 H:8.5.7.5........."},
  {"Pop", "Disco", 16, 118, 50, 2.0f, "",
   "K:9...9...9...9... S:....9.......9... H:5...5...5...5... O:..8...8...8...8.",
   "K:9...9...9...9... S:....9.......9..4 H:5...5...5...5... O:..8...8...8...8.",
   "K:9...9...9...9... S:....9...7.7.7799 H:5...5........... O:..8...8........."},
  {"Pop", "Pop ballad", 16, 70, 50, 3.5f, "C2",
   "K:9.....6...7..... C:....8.......8... H:6.4.5.4.6.4.5.4.",
   "K:9.....6...7..6.. C:....8.......8... H:6.4.5.4.6.4.5... O:..............5.",
   "K:9.......7....... C:....8........... S:........5.6..... H:6.4.5.4.6.4..... T:............76.. M:..............7. F:...............8"},
  {"Pop", "Driving 16ths", 16, 118, 50, 2.0f, "",
   "K:9.....7.9....... S:....9.......9... H:8353635373536353",
   "K:9.....7.9.7....6 S:....9.......9... H:8353635373536353",
   "K:9.......9....... S:....9...6789.... H:835363535353.... T:............88.. F:..............99"},
  {"Pop", "Motown", 16, 124, 50, 2.5f, "",
   "K:9.....7.9.....7. S:7...9...7...9... H:7.5.7.5.7.5.7.5.",
   "K:9.....7.9.7...7. S:7...9...7...9... H:7.5.7.5.7.5.7.5.",
   "K:9.......9....... S:7...9...6.7.8.99 H:7.5.7.5........."},
  // Funk
  {"Funk", "Sixteenths funk", 16, 98, 50, 1.5f, "",
   "K:9.7.......8..7.. S:....9..3.3..9..4 H:8353635373536353",
   "K:9.7....6..8..... S:....9..3.3..9.3. H:83536353735363.. O:..............6.",
   "K:9.7.......8..... S:....9..3..8.9898 H:835363537353...."},
  {"Funk", "Open hat funk", 16, 104, 50, 1.5f, "",
   "K:9..7..8...7..... S:....9.3...3.9.3. H:7.5.7...7.5.7... O:......7.......7.",
   "K:9..7..8...7..6.. S:....9.3...3.9... H:7.5.7...7.5.7... O:......7.......7.",
   "K:9..7..8......... S:....9.3.8.8.9.99 H:7.5.7........... O:......7........."},
  {"Funk", "Linear", 16, 100, 50, 1.5f, "",
   "K:9..7..6...7..... S:....9..3....9..3 H:.46..5..74.5.46.",
   "K:9..7..6...7..... S:....9..3....9... H:.46..5..74.5.4.. O:..............7.",
   "K:9..7..6......... S:....9..37578.... H:.46..5.......... T:............87.. F:..............98"},
  // Soul / R&B
  {"Soul", "Neo-soul", 16, 76, 58, 4.5f, "S14 C14 H3",
   "K:9......7..8..... S:....9..3....9.3. H:6.4.5.4.6.4.5.4.",
   "K:9......7..8...6. S:....9..3....9... H:6.4.5.4.6.4.5... O:..............5.",
   "K:9......7........ S:....9..3.4.6.7.8 H:6.4.5.4.6.4.5..."},
  {"Soul", "Gospel shuffle", 12, 92, 50, 3.0f, "S6",
   "K:9.....8..... S:...9.3...9.3 H:8.57.58.57.5",
   "K:9.....8...6. S:...9.3...9.4 H:8.57.58.57.5",
   "K:9.....8..... S:...9..6.78.9 H:8.57.5......"},
  // Hip-hop
  {"Hip-hop", "Boom bap", 16, 90, 56, 4.0f, "S10 H4",
   "K:9......7..8..... S:....9.......9... H:7.4.6.4.7.4.6.4.",
   "K:9......7..8...7. S:....9..3....9... H:7.4.6.4.7.4.6.4.",
   "K:9......7..8..... S:....9.......9.79 H:7.4.6.4.7.4.6... O:..............6."},
  {"Hip-hop", "Lo-fi", 16, 78, 62, 6.0f, "S16 H6 K4",
   "K:8.....6...8..6.. S:....7.......8... H:5.4.6.4.5.4.6.4.",
   "K:8.....6...8..... S:....7.......8..3 H:5.4.6.4.5.4.6.43",
   "K:8......6..8..... S:....7.......8.5. H:5.4.6.4.5.4..... O:............5..."},
  // Metal
  {"Metal", "Double kick", 16, 160, 50, 1.2f, "",
   "K:8787878787878787 S:....9.......9... B:8...7...8...7...",
   "K:8787878787878787 S:....9.......9... B:8...7...8...7...",
   "K:8787878787878787 S:....9...9999.... T:............99.. F:..............99"},
  {"Metal", "Thrash", 16, 190, 50, 1.2f, "",
   "K:9...7...9...7... S:..9...9...9...9. H:8.6.8.6.8.6.8.6.",
   "K:9...7...9...7... S:..9...9...9...9. H:8.6.8.6.8.6.8.6.",
   "K:9...7...9....... S:..9...9.9999.... T:............99.. F:..............99"},
  {"Metal", "Half-time chug", 16, 100, 50, 1.2f, "",
   "K:9.7...7...9.7... S:........9....... Y:8.5.7.5.8.5.7.5.",
   "K:9.7...7...9.7.77 S:........9....... Y:8.5.7.5.8.5.7.5.",
   "K:9.7...7......... S:........9.8.8.88 M:.........7...7.. F:...........8...9"},
  // Punk
  {"Punk", "Punk", 16, 180, 50, 2.0f, "",
   "K:9.....7.9.....7. S:....9.......9... H:8.6.8.6.8.6.8.6.",
   "K:9.....7.9.7...7. S:....9.......9... H:8.6.8.6.8.6.8.6.",
   "K:9.....7.9....... S:....9...9.9..... T:............9... F:..............9."},
  {"Punk", "Pop punk", 16, 170, 50, 2.0f, "",
   "K:9.7.....9.7..... S:....9.......9... H:9.7.9.7.9.7.9.7.",
   "K:9.7.....9.7...7. S:....9.......9... H:9.7.9.7.9.7.9.7.",
   "K:9.7.....9....... S:....9...8.8.9.9. H:9.7.9.7......... F:.........9...9.."},
  // Latin
  {"Latin", "Bossa nova", 16, 130, 50, 3.0f, "",
   "K:8..68..68..68..6 C:8..7..8...7..7.. H:5.3.5.3.5.3.5.3.",
   "K:8..68..68..68..6 C:..7..7...7..7... H:5.3.5.3.5.3.5.3.",
   "K:8..68..68..68..6 C:8..7..8......... T:..........7.7... M:............6... F:..............66"},
  {"Latin", "Afro 6/8", 12, 110, 50, 3.0f, "",
   "K:8.....7..... P:...6.....6.. B:9.7.88.7.8.7 C:......7.....",
   nullptr,
   "K:8.....7..... B:9.7.88...... T:......887... F:.........998"},
  // Country
  {"Country", "Train beat", 16, 150, 50, 2.5f, "",
   "K:9.......8....... S:4373437343734373",
   "K:9.......8.....6. S:4373437343734373",
   "K:9.......8....... S:437343737.8.8.9."},
  {"Country", "Two-step", 16, 110, 50, 2.5f, "",
   "K:9.......8....... C:....8.......8... H:6.4.6.4.6.4.6.4.",
   "K:9.......8...6... C:....8.......8... H:6.4.6.4.6.4.6.4.",
   "K:9.......8....... C:....8........... T:........7.7..... F:............8.8."},
  {"Country", "Country shuffle", 12, 110, 50, 2.5f, "",
   "K:9.....8..... S:...8.....8.. H:7.46.47.46.4",
   "K:9.....8...6. S:...8.....8.. H:7.46.47.46.4",
   "K:9.....8..... S:...8........ T:......8.7... F:.........989"},
  // Blues
  {"Blues", "Shuffle", 12, 96, 50, 3.0f, "S4",
   "K:9.....8..... S:...9.....9.3 H:8.57.58.57.5",
   "K:9.....8...6. S:...9.....9.3 H:8.57.58.57.5",
   "K:9.....8..... S:...9........ H:8.57.5...... T:......8.7... F:.........989"},
  {"Blues", "Ride shuffle", 12, 112, 50, 3.0f, "S4",
   "K:9.....8..... S:...9.....9.. Y:8.57.58.57.5 P:...6.....6..",
   "K:9.....8...6. S:...9.....9.3 Y:8.57.58.57.5 P:...6.....6..",
   "K:9.....8..... S:...9..7.88.9 Y:8.57.5......"},
  {"Blues", "Slow blues", 12, 60, 50, 4.0f, "S6",
   "K:9.....7..... S:...9.....9.. H:745645745645",
   "K:9.....7...5. S:...9.....9.. H:745645745645",
   "K:9.....7..... S:...9........ H:745645...... T:......7.6... F:.........8.9"},
  // Jazz
  {"Jazz", "Swing", 12, 140, 50, 3.0f, "",
   "K:3..3..3..3.. S:........4... P:...7.....7.. Y:8..7.58..7.5",
   "K:3..3..3..3.. S:.....4.....5 P:...7.....7.. Y:8..7.58..7.5",
   "K:3..3..3..3.. S:......6.57.8 P:...7.....7.. Y:8..7.5......"},
  // Reggae
  {"Reggae", "One drop", 12, 76, 50, 3.0f, "C8 S8",
   "K:......9..... C:......8..... H:6.46.46.46.4",
   "K:......9..... C:......8..... H:6.46.46.46.. O:..........6.",
   "K:......9..... C:......8..... S:.........789"},
  {"Reggae", "Steppers", 16, 120, 54, 2.5f, "C6",
   "K:9...9...9...9... C:........8....... H:6.4.6.4.6.4.6.4.",
   "K:9...9...9...9... C:........8.....5. H:6.4.6.4.6.4.6.4.",
   "K:9...9...9...9... C:........8....... S:..........6.7.8."},
  // Practice
  {"Practice", "Click", 16, 100, 50, 0.0f, "",
   "C:9...6...6...6...", nullptr, "C:9...6...6...6..."},
  {"Practice", "Hi-hat", 16, 100, 50, 0.0f, "",
   "H:7.4.7.4.7.4.7.4. P:....6.......6...", nullptr, "H:7.4.7.4.7.4.7.4. P:....6.......6..."},
};

inline Groove from_def(const GrooveDef& d)
{
  Groove g;
  g.style = d.style;
  g.name = d.name;
  g.steps = d.steps;
  g.tempo = d.tempo;
  g.swing = d.swing;
  g.loose = d.loose;
  parse_feel(d.feel, g.feel);
  parse_pattern(d.main, g.main);
  g.own2 = d.main2 != nullptr;
  parse_pattern(d.main2 ? d.main2 : d.main, g.main2);
  parse_pattern(d.fill, g.fill);
  return g;
}

inline nlohmann::json pattern_json(const uint8_t p[kLanes][kMaxSteps], int steps)
{
  nlohmann::json j = nlohmann::json::object();
  for (int l = 0; l < kLanes; ++l)
  {
    std::string s;
    bool any = false;
    for (int i = 0; i < steps; ++i)
    {
      s += char_of(p[l][i]);
      any = any || p[l][i] != 0;
    }
    if (any)
      j[std::string(1, kCodes[l])] = s;
  }
  return j;
}

inline void pattern_from_json(const nlohmann::json& j, uint8_t out[kLanes][kMaxSteps])
{
  std::memset(out, 0, kLanes * kMaxSteps);
  if (!j.is_object())
    return;
  for (auto it = j.begin(); it != j.end(); ++it)
  {
    if (it.key().size() != 1 || !it.value().is_string())
      continue;
    const int lane = lane_of(it.key()[0]);
    const std::string s = it.value().get<std::string>();
    for (size_t i = 0; lane >= 0 && i < s.size() && i < size_t(kMaxSteps); ++i)
      out[lane][i] = vel_of(s[i]);
  }
}

inline nlohmann::json groove_json(const Groove& g)
{
  nlohmann::json j;
  j["format"] = "namblood-groove";
  j["version"] = 2;
  j["style"] = g.style;
  j["name"] = g.name;
  j["steps"] = g.steps;
  j["tempo"] = g.tempo;
  j["swing"] = g.swing;
  j["main"] = pattern_json(g.main, g.steps);
  if (g.own2)
    j["main2"] = pattern_json(g.main2, g.steps);
  j["fill"] = pattern_json(g.fill, g.steps);
  nlohmann::json feel = nlohmann::json::object();
  for (int l = 0; l < kLanes; ++l)
    if (g.feel[l] > 0)
      feel[std::string(1, kCodes[l])] = std::round(g.feel[l] * 10.0) / 10.0;
  if (!feel.empty())
    j["feel"] = feel;
  j["loose"] = std::round(g.loose * 10.0) / 10.0;
  return j;
}

inline bool groove_from_json(const nlohmann::json& j, Groove& g)
{
  if (!j.is_object() || j.value("format", "") != "namblood-groove")
    return false;
  g.style = j.value("style", "Mine");
  g.name = j.value("name", "Groove");
  g.steps = j.value("steps", 16) == 12 ? 12 : 16;
  g.tempo = std::clamp(j.value("tempo", 100.0), 40.0, 240.0);
  g.swing = std::clamp(j.value("swing", 50.0), 50.0, 75.0);
  pattern_from_json(j.value("main", nlohmann::json::object()), g.main);
  g.own2 = j.contains("main2") && j["main2"].is_object();
  if (g.own2)
    pattern_from_json(j["main2"], g.main2);
  else
    std::memcpy(g.main2, g.main, sizeof(g.main));
  pattern_from_json(j.value("fill", nlohmann::json::object()), g.fill);
  for (auto& f : g.feel)
    f = 0;
  if (j.contains("feel") && j["feel"].is_object())
    for (auto it = j["feel"].begin(); it != j["feel"].end(); ++it)
      if (it.key().size() == 1 && lane_of(it.key()[0]) >= 0 && it.value().is_number())
        g.feel[lane_of(it.key()[0])] = std::clamp(it.value().get<float>(), 0.0f, 40.0f);
  g.loose = std::clamp(j.value("loose", 2.5f), 0.0f, 15.0f);
  return true;
}

// ---------------------------------------------------------------------------
// The drum bus: a gentle feed-forward compressor that glues the kit (slow enough to keep each
// hit's attack), then make-up gain.

struct Glue
{
  double env_db = -120.0, gr_db = 0.0;
  static constexpr double kThreshold = -16.0, kRatio = 2.5, kKnee = 6.0, kMakeup = 2.0;

  void process(double* L, double* R, int n)
  {
    const double att = std::exp(-1.0 / (0.010 * kRate)), rel = std::exp(-1.0 / (0.150 * kRate));
    const double det = std::exp(-1.0 / (0.002 * kRate));
    for (int i = 0; i < n; ++i)
    {
      const double x = std::max(std::fabs(L[i]), std::fabs(R[i]));
      const double xdb = 20.0 * std::log10(x + 1e-9);
      env_db = xdb > env_db ? xdb : det * env_db + (1 - det) * xdb;
      const double over = env_db - kThreshold;
      double want = 0.0;
      if (over > kKnee / 2)
        want = over * (1.0 - 1.0 / kRatio);
      else if (over > -kKnee / 2)
        want = (1.0 - 1.0 / kRatio) * (over + kKnee / 2) * (over + kKnee / 2) / (2.0 * kKnee);
      gr_db = want > gr_db ? att * gr_db + (1 - att) * want : rel * gr_db + (1 - rel) * want;
      const double gn = std::pow(10.0, (kMakeup - gr_db) / 20.0);
      L[i] *= gn;
      R[i] *= gn;
    }
  }
};

// ---------------------------------------------------------------------------
// The sequencer and voices, one per engine. Pattern cells and the feel are atomics the UI thread
// writes; everything else below `audio thread` belongs to the audio thread.

struct Voice
{
  const Hit* hit = nullptr;
  uint32_t pos = 0;
  uint32_t wait = 0; // frames before it sounds (the groove's feel and a human's timing)
  float gain = 0;
  float choke = 1; // < 1 once choked: multiplies itself down to silence
  int lane = 0;
};

struct Machine
{
  std::atomic<uint8_t> cells[kParts][kLanes][kMaxSteps];
  std::atomic<bool> own2{false};
  std::atomic<float> feel[kLanes];
  std::atomic<float> loose{2.5f};
  std::atomic<int> steps{16};
  std::atomic<bool> fill_req{false};
  // A new groove was picked while playing: start it from the top of bar 1 at once.
  std::atomic<bool> restart_req{false};
  std::atomic<int> audition{-1};    // lane * 128 + velocity, played once
  std::atomic<int> pos_meter{-1};   // step + 32 in the fill + 64 if a fill waits + 128 in bar 2; -1 stopped
  std::atomic<double> tempo_meter{0};

  // UI thread: which groove the pattern came from.
  std::string name = "Straight 8ths", style = "Rock";
  bool edited = false;
  bool dirty = false; // to save (standalone)

  // Host transport (audio thread, set just before rendering a host block).
  int host_state = -1; // -1 no transport (own clock), 0 stopped, 1 playing
  double host_beats = 0, host_bpm = 120;
  bool host_fresh = false;

  // Audio thread.
  double beat = 0, prev_end = 0;
  // This block: whether the drums kept time, and the beat it started on (for the metronome).
  bool block_run = false;
  double block_b0 = 0;
  long long last_g = 0;
  bool have_last = false, was_playing = false;
  long long fill_bar = LLONG_MIN;
  Voice voices[64];
  int last_rr[kLanes] = {};
  uint32_t rng = 0x9e3779b9u;
  double level_s = 0.5;
  Glue glue;

  Machine()
  {
    for (auto& part : cells)
      for (auto& lane : part)
        for (auto& c : lane)
          c.store(0);
    for (auto& f : feel)
      f.store(0.0f);
  }

  float rand01()
  {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return float(rng & 0xffffff) / float(0x1000000);
  }

  // About normal, mean 0 and spread 1 (three uniforms).
  float rand_n() { return (rand01() + rand01() + rand01() - 1.5f) * 2.0f; }

  void set_pattern(int part, const uint8_t p[kLanes][kMaxSteps])
  {
    for (int l = 0; l < kLanes; ++l)
      for (int s = 0; s < kMaxSteps; ++s)
        cells[part][l][s].store(p[l][s], std::memory_order_relaxed);
  }

  void get_pattern(int part, uint8_t p[kLanes][kMaxSteps]) const
  {
    for (int l = 0; l < kLanes; ++l)
      for (int s = 0; s < kMaxSteps; ++s)
        p[l][s] = cells[part][l][s].load(std::memory_order_relaxed);
  }

  // UI thread: everything a groove sets but its tempo and swing (those are parameters).
  void load(const Groove& g)
  {
    set_pattern(0, g.main);
    set_pattern(1, g.fill);
    set_pattern(2, g.own2 ? g.main2 : g.main);
    own2.store(g.own2);
    for (int l = 0; l < kLanes; ++l)
      feel[l].store(g.feel[l]);
    loose.store(g.loose);
    steps.store(g.steps);
    name = g.name;
    style = g.style;
  }

  void save(Groove& g) const
  {
    get_pattern(0, g.main);
    get_pattern(1, g.fill);
    g.own2 = own2.load();
    get_pattern(g.own2 ? 2 : 0, g.main2);
    for (int l = 0; l < kLanes; ++l)
      g.feel[l] = feel[l].load();
    g.loose = loose.load();
    g.steps = steps.load();
    g.name = name;
    g.style = style;
  }

  // Audio thread: starts a hit `delay` frames from now.
  void trigger(int lane, int vel, uint32_t delay)
  {
    Kit& k = kit();
    if (lane < 0 || lane >= kLanes || vel <= 0)
      return;
    const std::vector<Hit>* mine = user_sounds().lane[lane].load(std::memory_order_acquire);
    if (mine == nullptr && k.state.load(std::memory_order_acquire) != 2)
      return;
    vel = std::clamp(vel, 1, 127);
    // The layer: soft to 55, medium to 105, hard above; near a border either may sound.
    int layer = vel <= 55 ? 0 : vel <= 105 ? 1 : 2;
    if (layer < 2 && vel > (layer == 0 ? 50 : 100) && rand01() < 0.4f)
      ++layer;
    if (k.hits[lane][layer].empty())
      layer = 1;
    const auto& hits = mine != nullptr ? *mine : k.hits[lane][layer];
    if (hits.empty())
      return;
    int rr = int(rand01() * float(hits.size())) % int(hits.size());
    if (hits.size() > 1 && rr == last_rr[lane])
      rr = (rr + 1) % int(hits.size());
    last_rr[lane] = rr;
    const Hit& h = hits[size_t(rr)];
    // Its loudness: the piece's place in the mix, less what the velocity takes off, whichever
    // layer and round robin this is.
    const double db = kMixLU[lane] + (k.ref_lufs - h.lufs) + kCurve[lane] * 20.0 * std::log10(vel / 127.0);
    // A closed or pedal hi-hat chokes the open one.
    if (lane == Hat || lane == HatPedal)
      for (auto& v : voices)
        if (v.hit != nullptr && v.lane == HatOpen && v.choke >= 1.0f)
          v.choke = 0.999f;
    Voice* slot = nullptr;
    uint32_t oldest = 0;
    for (auto& v : voices)
    {
      if (v.hit == nullptr)
      {
        slot = &v;
        break;
      }
      if (v.pos >= oldest)
      {
        oldest = v.pos;
        slot = &v;
      }
    }
    slot->hit = &h;
    slot->pos = 0;
    slot->wait = delay;
    slot->gain = float(std::pow(10.0, std::clamp(db, -60.0, 18.0) / 20.0));
    slot->choke = 1.0f;
    slot->lane = lane;
  }

  void play_voices(double* L, double* R, int from, int to)
  {
    for (auto& v : voices)
    {
      if (v.hit == nullptr)
        continue;
      int i = from;
      if (v.wait > 0)
      {
        const uint32_t skip = std::min<uint32_t>(v.wait, uint32_t(to - from));
        v.wait -= skip;
        i += int(skip);
      }
      const int16_t* d = v.hit->d.data();
      for (; i < to; ++i)
      {
        if (v.pos >= v.hit->frames || v.choke < 0.0005f)
        {
          v.hit = nullptr;
          break;
        }
        const float gn = v.gain * v.choke * (1.0f / 32768.0f);
        L[i] += d[size_t(v.pos) * 2] * gn;
        R[i] += d[size_t(v.pos) * 2 + 1] * gn;
        ++v.pos;
        if (v.choke < 1.0f)
          v.choke *= 0.9965f; // about 6 ms to silence
      }
    }
  }

  static long long floor_div(long long a, long long b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

  bool is_fill_bar(long long bar, int every) const
  {
    if (bar == fill_bar)
      return true;
    if (every > 0)
    {
      const long long m = ((bar % every) + every) % every;
      return m == every - 1;
    }
    return false;
  }

  // Which part plays in `bar`.
  int part_of(long long bar, int fill_every) const
  {
    if (is_fill_bar(bar, fill_every))
      return 1;
    return (bar & 1) && own2.load(std::memory_order_relaxed) ? 2 : 0;
  }

  // Writes n frames of drums (replacing L and R), at the kit's level: apply_level() follows,
  // after any effects. play: drums on; tempo and swing from the engine's parameters.
  void process(double* L, double* R, int n, bool play, double tempo, double swing, int fill_every)
  {
    for (int i = 0; i < n; ++i)
      L[i] = R[i] = 0.0;
    const int aud = audition.exchange(-1);
    if (aud >= 0)
      trigger(aud / 128, aud % 128, 0);

    bool want = play;
    double bpm = std::clamp(tempo, 40.0, 240.0);
    if (host_state >= 0)
    {
      want = play && host_state == 1;
      if (host_bpm > 0)
        bpm = std::clamp(host_bpm, 20.0, 400.0);
      if (host_fresh)
      {
        if (want)
          beat = host_beats;
        host_fresh = false;
      }
    }
    tempo_meter.store(bpm, std::memory_order_relaxed);
    const int spb = steps.load(std::memory_order_relaxed) == 12 ? 12 : 16;
    const double sb = 4.0 / spb;
    // Restarting only when the drums keep their own time: under a DAW they follow its transport.
    if (restart_req.exchange(false) && want && was_playing && host_state < 0)
    {
      beat = 0;
      have_last = false;
      fill_bar = LLONG_MIN;
    }
    if (want && !was_playing)
    {
      if (host_state < 0)
        beat = 0;
      have_last = false;
      fill_bar = LLONG_MIN;
    }
    was_playing = want;

    struct Ev
    {
      int frame;
      long long g;
    };
    Ev evs[64];
    int nev = 0;
    block_run = want;
    if (want)
    {
      const double b0 = beat;
      block_b0 = b0;
      const double b1 = beat + n * bpm / (60.0 * kRate);
      if (have_last && (b0 < prev_end - 1e-6 || b0 > prev_end + 0.25))
        have_last = false; // the host jumped
      if (fill_req.exchange(false))
        fill_bar = (long long)std::floor(b0 / 4.0) + 1;
      const double off = spb == 16 ? (std::clamp(swing, 50.0, 75.0) / 50.0 - 1.0) * sb : 0.0;
      const long long glo = (long long)std::floor(b0 / sb) - 1, ghi = (long long)std::floor(b1 / sb);
      for (long long gi = glo; gi <= ghi && nev < 64; ++gi)
      {
        const double t = gi * sb + ((gi & 1) ? off : 0.0);
        if (t >= b0 && t < b1 && (!have_last || gi > last_g))
        {
          evs[nev++] = {std::clamp(int((t - b0) / (b1 - b0) * n), 0, n - 1), gi};
          last_g = gi;
          have_last = true;
        }
      }
      beat = b1;
      prev_end = b1;
      const long long bar = (long long)std::floor(b0 / 4.0);
      const long long cur_g = (long long)std::floor(b0 / sb);
      const int step = int(((cur_g % spb) + spb) % spb);
      const bool fill_now = is_fill_bar(bar, fill_every);
      pos_meter.store(step + (fill_now ? 32 : 0) + (fill_bar > bar ? 64 : 0) + (!fill_now && (bar & 1) ? 128 : 0),
                      std::memory_order_relaxed);
    }
    else
    {
      pos_meter.store(-1, std::memory_order_relaxed);
    }

    // A human's timing: every hit a little behind the grid (never ahead, so a DAW's grid holds),
    // spread by the groove's looseness, plus how far behind its feel puts each lane.
    const float spread = loose.load(std::memory_order_relaxed);
    int at = 0;
    for (int e = 0; e < nev; ++e)
    {
      play_voices(L, R, at, evs[e].frame);
      at = evs[e].frame;
      const long long gi = evs[e].g;
      const long long bar = floor_div(gi, spb);
      const int s = int(gi - bar * spb);
      const int part = part_of(bar, fill_every);
      bool crash_here = false;
      for (int l = 0; l < kLanes; ++l)
      {
        const int v = cells[part][l][s].load(std::memory_order_relaxed);
        if (v <= 0)
          continue;
        const float ms = std::max(0.0f, 2.0f * (spread > 0 ? 1.0f : 0.0f) + feel[l].load(std::memory_order_relaxed) + spread * 0.5f * rand_n());
        const int human = spread > 0 ? int(std::lround(rand_n() * spread * 1.6f)) : 0;
        trigger(l, std::clamp(v + human, 1, 127), uint32_t(ms * 0.001f * float(kRate)));
        crash_here = crash_here || l == Crash;
      }
      // The bar after a fill opens with a crash.
      if (s == 0 && !crash_here && is_fill_bar(bar - 1, fill_every) && part != 1)
        trigger(Crash, 118, uint32_t(0.002 * kRate));
    }
    play_voices(L, R, at, n);
    glue.process(L, R, n);
  }

  // The drum level (dB), smoothed.
  void apply_level(double* L, double* R, int n, double level_db)
  {
    const double target = std::pow(10.0, std::clamp(level_db, -60.0, 12.0) / 20.0);
    const double smooth = std::exp(-1.0 / (0.010 * kRate));
    for (int i = 0; i < n; ++i)
    {
      level_s = smooth * level_s + (1 - smooth) * target;
      L[i] *= level_s;
      R[i] *= level_s;
    }
  }
};

} // namespace namb_drums
