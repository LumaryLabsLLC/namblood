// pedal_test: designed pedals inside the engine: blocks, presets, undo, files, rewiring while
// playing. make circuit-test runs it with a HOME of its own.
#include "namb.h"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

static int bad = 0;
static void check(bool ok, const std::string& what)
{
  printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
  bad += !ok;
}
static const uint8_t* u(const std::string& s) { return reinterpret_cast<const uint8_t*>(s.data()); }
template <class F>
static std::string text(F&& f)
{
  std::vector<uint8_t> b(size_t(f(nullptr, 0)));
  f(b.data(), b.size());
  return {b.begin(), b.end()};
}
static std::string pedal(int i) { return text([&](uint8_t* b, size_t n) { return namb_pedal_text(i, b, n); }); }
static std::string info(int i) { return text([&](uint8_t* b, size_t n) { return namb_block_info(i, b, n); }); }
static std::string starter(int i) { return text([&](uint8_t* b, size_t n) { return namb_pedal_starter(i, b, n); }); }
static std::string examine(const std::string& t) { return text([&](uint8_t* b, size_t n) { return namb_pedal_examine(u(t), t.size(), b, n); }); }
static bool has(const std::string& s, const std::string& what) { return s.find(what) != std::string::npos; }

int main()
{
  void* inst = namb_instance_new();
  const int kBlock = 128;
  namb_host_start(inst, 48000, kBlock);
  double phase = 0;
  // Plays a note through the rig: its level at the output, and nothing may stop being a number.
  auto level = [&](int blocks) {
    double sum = 0;
    bool fine = true;
    float in[kBlock], l[kBlock], r[kBlock];
    for (int k = 0; k < blocks; ++k)
    {
      for (float& x : in)
        x = float(0.1 * std::sin(phase += 2 * M_PI * 220 / 48000));
      namb_host_process(inst, in, l, r, kBlock);
      for (int i = 0; i < kBlock; ++i)
      {
        fine = fine && std::isfinite(l[i]) && std::isfinite(r[i]);
        if (k >= blocks / 2)
          sum += 0.5 * (l[i] * l[i] + r[i] * r[i]);
      }
    }
    return fine ? std::sqrt(sum / (blocks / 2 * kBlock)) : -1.0;
  };
  const double dry = level(200);

  const std::string boost = starter(1), drive = starter(2);
  check(namb_pedal_insert(0, 0, u(boost), boost.size()) == 0, "a starter goes into a slot");
  check(has(info(0), "kind=pedal") && has(info(0), "name=Clean boost") && has(info(0), "knob0=kGain"), "and says what it is");
  namb_history_commit();
  const double volume = namb_block_get(0, NAMB_B_KNOB + 1);
  namb_block_set(0, NAMB_B_KNOB + 1, 10);
  namb_block_set(0, NAMB_B_KNOB, 0);
  const double low = level(400);
  namb_block_set(0, NAMB_B_KNOB, 5);
  const double mid = level(400);
  check(std::abs(low / dry - 1.0) < 0.05, "with no gain it passes the note as it came");
  check(mid > 2 * low, "its knob is heard while it plays");
  check(has(pedal(0), " 0 5 Gain") && has(pedal(0), " 1 10 Volume"), "its text has the knobs where they are");
  namb_history_commit();

  // Rewired while it plays.
  const std::string before = info(0);
  check(namb_pedal_set(0, u(drive), drive.size()) == 0 && has(info(0), "name=Soft drive"), "it can be rewired");
  check(info(0).substr(info(0).find("uid="), 6) == before.substr(before.find("uid="), 6), "and stays the same block");
  check(level(400) > 0.01, "and plays on");
  namb_history_commit();
  check(namb_undo() == 0 && has(info(0), "name=Clean boost") && std::abs(namb_block_get(0, NAMB_B_KNOB) - 5) < 1e-9, "undo brings the old wiring back");
  check(namb_undo() == 0 && std::abs(namb_block_get(0, NAMB_B_KNOB + 1) - volume) < 1e-9 && volume != 10, "undo turns the knobs back");
  check(namb_redo() == 0 && namb_redo() == 0 && has(info(0), "name=Soft drive"), "redo");

  // Nonsense is refused and changes nothing; a circuit that can't play passes the signal.
  const std::string junk = "nbpedal 1\npart 1 tube 0 0 0 0 - 0 -1 0\n";
  check(namb_pedal_set(0, u(junk), junk.size()) == -1 && has(info(0), "name=Soft drive"), "nonsense is refused");
  const std::string half = "nbpedal 1\nname Half\ncolor 0\npart 1 in 0 0 0 0 - 0 -1 0\n";
  check(namb_pedal_set(0, u(half), half.size()) == 0 && std::abs(level(200) / dry - 1.0) < 0.05, "a half-made pedal lets the guitar through");
  check(has(examine(half), "playable\t0") && has(examine(half), "Add the output"), "and says what is missing");
  const std::string tried = examine(drive);
  check(has(tried, "playable\t1") && has(tried, "curve\t") && has(tried, "out\t") && has(tried, "volt\t6\t2\t4.5"), "a finished one reports its curves and voltages");

  // In a preset, whole.
  namb_pedal_set(0, u(drive), drive.size());
  namb_block_set(0, NAMB_B_KNOB, 7.5);
  const std::string file = "pedal_test.nbpreset", name = "T";
  check(namb_preset_save(u(file), file.size(), u(name), name.size()) == 0, "a preset takes it along");
  const std::string was = pedal(0);
  const double loud = level(400);
  namb_chain_clear();
  check(namb_preset_load(u(file), file.size()) == 0 && namb_chain_count() == 1 && pedal(0) == was, "and brings it back, knobs and all");
  check(std::abs(level(400) / loud - 1.0) < 0.02, "sounding the same");
  std::remove(file.c_str());

  // Behind a pan it runs in stereo.
  namb_chain_clear();
  namb_pedal_insert(0, 0, u(boost), boost.size());
  namb_pedal_insert(1, 0, u(drive), drive.size());
  namb_route_set(NAMB_R_SPLIT_A, 0);
  namb_route_set(NAMB_R_MERGE_A, 2);
  check(namb_pedal_insert(0, 4, u(drive), drive.size()) >= 0 && level(300) > 0.01, "it runs in stereo after two rows join");

  // The designer's samples stand in for the input, whatever comes in, and leave no trace.
  {
    namb_chain_clear();
    float in[kBlock], l[kBlock], r[kBlock];
    // Renders `blocks` with a loud steady input and gives back what came out.
    auto play = [&](int blocks) {
      std::vector<float> out;
      for (int k = 0; k < blocks; ++k)
      {
        for (float& x : in)
          x = 0.5f;
        namb_host_process(inst, in, l, r, kBlock);
        out.insert(out.end(), l, l + kBlock);
      }
      return out;
    };
    auto rms = [](const std::vector<float>& x, size_t from) {
      double sum = 0;
      for (size_t i = from; i < x.size(); ++i)
        sum += double(x[i]) * x[i];
      return std::sqrt(sum / double(x.size() - from));
    };
    // Steadiness of the input's 0.5: how far it is from a constant.
    auto wander = [](const std::vector<float>& x, size_t from) {
      float lo = 1e9f, hi = -1e9f;
      for (size_t i = from; i < x.size(); ++i)
        lo = std::min(lo, x[i]), hi = std::max(hi, x[i]);
      return double(hi - lo);
    };
    const std::string state = text([](uint8_t* b, size_t n) { return namb_state(b, n); });
    const double through = play(400).back();
    bool all = true, sound = true, steady = true, again = true;
    for (int i = 0; i < NAMB_RIFFS; ++i)
    {
      all = all && namb_riff(i) == 0 && namb_riff_playing() == i;
      const auto once = play(700); // about 1.9 s
      const double level = rms(once, 4800);
      sound = sound && level > 0.01 && level < 0.3 && wander(once, 4800) > 0.05;
      all = all && namb_riff(i) == 0;
      const auto twice = play(700);
      double off = 0;
      for (size_t k = 4800; k < once.size(); ++k)
        off = std::max(off, double(std::abs(once[k] - twice[k])));
      again = again && off < 1e-3;
      namb_riff(-1);
      const auto after = play(400);
      steady = steady && wander(after, 24000) < 1e-3 && std::abs(after.back() - through) < 1e-3;
    }
    check(all, "every sample is there and starts");
    check(sound, "it plays in place of the input");
    check(again, "and starts from its beginning each time");
    check(steady && namb_riff_playing() == -1, "stopped, the input is back");
    namb_riff(2);
    check(text([](uint8_t* b, size_t n) { return namb_state(b, n); }) == state && namb_get_param(NAMB_P_SOURCE) == 0.0, "the rig knows nothing of it");
    // Every sample comes round, without a jump at the seam.
    double jump = 0;
    for (int i = 0; i < NAMB_RIFFS; ++i)
    {
      namb_riff(i);
      const size_t frames[NAMB_RIFFS] = {480000, 443077, 377705, 500870, 480000, 365714, 640000, 333913, 490213, 523636};
      const auto x = play(int(frames[i] / 128) + 40);
      for (size_t k = frames[i] - 2; k < frames[i] + 3; ++k)
        jump = std::max(jump, double(std::abs(x[k] - x[k - 1])));
    }
    check(jump < 0.006, "and it comes round without a click");
    namb_riff(-1);
    play(100);
  }

  // An echo: a short note, and then what comes after it. The noise gate, which closes on the note's
  // end, leaves the echoes alone.
  {
    const std::string echo = starter(7);
    check(has(examine(echo), "echo\t10\t316"), "a delay chip's time is told");
    check(has(examine(starter(8)), "tail\t9\t1.7"), "and how long a reverb unit rings on");
    namb_chain_clear();
    namb_pedal_insert(0, 0, u(echo), echo.size());
    auto after = [&](double gate) {
      namb_set_param(NAMB_P_GATE_DB, gate);
      float in[kBlock], l[kBlock], r[kBlock];
      double loud[2] = {0, 0}; // in the first echo's place, and just before it
      for (int k = 0; k < 1000; ++k) // 2.7 s, for the echoes before to go
      {
        std::fill(in, in + kBlock, 0.0f);
        namb_host_process(inst, in, l, r, kBlock);
      }
      for (int k = 0; k < 200; ++k)
      {
        for (float& x : in)
          x = k < 30 ? float(0.3 * std::sin(phase += 2 * M_PI * 220 / 48000)) : 0.0f; // 80 ms
        namb_host_process(inst, in, l, r, kBlock);
        for (float x : l)
          if ((k > 60 && k < 115) || (k > 120 && k < 150))
            loud[k > 120] = std::max(loud[k > 120], double(std::abs(x)));
      }
      return std::pair<double, double>(loud[0], loud[1]);
    };
    for (double gate : {-100.0, -50.0})
    {
      const auto [between, echoed] = after(gate);
      check(echoed > 0.03 && echoed > 5 * between, (std::string("the echo comes") + (gate > -99 ? " through the noise gate" : "") + ": " + std::to_string(echoed) +
                                                       ", " + std::to_string(between) + " before it").c_str());
    }
    namb_set_param(NAMB_P_GATE_DB, -100);
  }

  // Watched as it plays.
  {
    namb_chain_clear();
    check(namb_pedal_insert(0, 0, u(boost), boost.size()) == 0, "a pedal to watch");
    auto live = [] { return text([](uint8_t* b, size_t n) { return namb_pedal_live(b, n); }); };
    float in[kBlock], l[kBlock], r[kBlock];
    double at = 0;
    auto play = [&](double hz, double loud, int blocks) {
      for (int k = 0; k < blocks; ++k)
      {
        for (float& x : in)
          x = float(loud * std::sin(at += 2 * M_PI * hz / 48000));
        namb_host_process(inst, in, l, r, kBlock);
      }
    };
    auto line = [&](const std::string& all, const std::string& key) {
      std::vector<double> out;
      std::istringstream rows(all);
      for (std::string row; std::getline(rows, row);)
        if (row.rfind(key + "\t", 0) == 0)
        {
          std::istringstream w(row.substr(key.size()));
          for (double v; w >> v;)
            out.push_back(v);
        }
      return out;
    };
    play(196, 0.1, 100);
    check(live() == "level\t0\t0\n", "nothing before anyone asks");
    namb_pedal_watch(0);
    play(196, 0.1, 100);
    const std::string all = live();
    const auto level = line(all, "level"), w = line(all, "in"), y = line(all, "out"), spec = line(all, "spec");
    check(level.size() == 2 && w.size() == 120 && y.size() == 120 && spec.size() == 60, "its picture is whole");
    if (level.size() == 2 && w.size() == 120 && y.size() == 120 && spec.size() == 60)
    {
      check(std::abs(level[0] - 0.3) < 0.01 && level[1] > level[0], "as loud as it is: " + std::to_string(level[0]) + " V in, " + std::to_string(level[1]) + " V out");
      double off = 0;
      for (int i = 0; i < 120; ++i)
        off = std::max(off, std::abs(w[size_t(i)] - 0.3 * std::sin(4 * M_PI * i / 119)));
      check(off < 0.03, "two waves from where one begins, " + std::to_string(off) + " V off at most");
      const int top = int(std::max_element(spec.begin(), spec.end()) - spec.begin());
      check(std::abs(30 * std::pow(500.0, top / 59.0) / 196 - 1) < 0.08 && std::abs(spec[size_t(top)] - 20 * std::log10(level[1])) < 2.0, "the note stands out where it is");
    }
    play(196, 0.1, 3);
    const auto again = line(live(), "in");
    double moved = 0;
    for (size_t i = 0; i < again.size() && i < w.size(); ++i)
      moved = std::max(moved, std::abs(again[i] - w[i]));
    check(again.size() == 120 && moved < 0.03, "and the picture stands still while the note holds: " + std::to_string(moved));
    play(0, 0, 200);
    check(live().rfind("level\t0\t0", 0) == 0, "silence shows nothing");
    play(110, 0.1, 100);
    for (int i = 0; i < 8; ++i)
      live();
    check(live() == "level\t0\t0\n", "nor does a pedal that has stopped");
    const auto begin = std::chrono::steady_clock::now();
    for (int i = 0; i < 200; ++i)
    {
      play(110, 0.1, 1);
      live();
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count() / 200;
    check(ms < 3.0, "a look takes " + std::to_string(ms) + " ms, playing included");
    namb_pedal_watch(-1);
  }

  // As a file.
  check(namb_pedal_save(u(drive), drive.size()) == 0, "it can be saved");
  const std::string files = text([](uint8_t* b, size_t n) { return namb_pedal_files(b, n); });
  check(has(files, "Soft drive\t"), "and is listed");
  const std::string path = files.substr(files.find('\t') + 1, files.find('\n') - files.find('\t') - 1);
  check(text([&](uint8_t* b, size_t n) { return namb_pedal_read(u(path), path.size(), b, n); }) == drive, "and read back");
  // Passed on, and passed on to us.
  auto import = [&](const std::string& f) { return text([&](uint8_t* b, size_t n) { return namb_pedal_import(u(f), f.size(), b, n); }); };
  auto stored = [&](const std::string& f) { return text([&](uint8_t* b, size_t n) { return namb_pedal_read(u(f), f.size(), b, n); }); };
  auto count = [&] {
    const std::string all = text([](uint8_t* b, size_t n) { return namb_pedal_files(b, n); });
    return std::count(all.begin(), all.end(), '\n');
  };
  const std::string out = "passed on.nbpedal", bare = "passed on";
  check(namb_pedal_export(u(drive), drive.size(), u(out), out.size()) == 0 && stored(out) == drive, "it can be exported");
  check(namb_pedal_export(u(boost), boost.size(), u(bare), bare.size()) == -1 && stored(out) == drive, "and one without an ending in its name takes no other's place");
  const auto had = count();
  check(import(out) == path && count() == had, "the pedal we have already is not added twice");
  std::string other = drive;
  other.replace(other.find("color 3"), 7, "color 6");
  check(namb_pedal_export(u(other), other.size(), u(out), out.size()) == 0, "a changed one");
  const std::string second = import(out);
  check(has(second, "Soft drive 2.nbpedal") && has(stored(second), "name Soft drive 2\ncolor 6") && stored(path) == drive && count() == had + 1,
        "comes in under another name");
  check(import(out) == second && count() == had + 1, "once");
  {
    FILE* f = std::fopen(out.c_str(), "wb");
    std::fputs("{\"nam\": 1}", f);
    std::fclose(f);
  }
  check(import(out).empty() && import("not there.nbpedal").empty() && count() == had + 1, "something else is refused");
  std::remove(second.c_str());
  std::remove(out.c_str());
  namb_chain_clear();
  check(namb_chain_insert(-1, u(path), path.size()) == 0 && has(info(0), "kind=pedal"), "its file opens like any other block");

  namb_host_stop(inst);
  namb_instance_free(inst);
  printf(bad ? "%d checks FAILED\n" : "all checks passed\n", bad);
  return bad ? 1 : 0;
}
