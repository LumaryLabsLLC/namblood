// The looping synth in the whole engine: where it comes out, whose time it keeps, what is saved.
// It makes a home of its own, for what is saved.
#include "namb.h"
#include "../plugin/test_sys.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

static int failures = 0;
static void check(bool ok, const char* what)
{
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  failures += ok ? 0 : 1;
}

static const uint8_t* u(const std::string& s) { return reinterpret_cast<const uint8_t*>(s.data()); }
template <class F>
static std::string text(F f)
{
  std::vector<uint8_t> t(1 << 17);
  const size_t n = size_t(f(t.data(), t.size()));
  return std::string(t.begin(), t.begin() + long(n));
}
static std::string name(int which) { return text([&](uint8_t* b, size_t n) { return namb_synth_name(which, b, n); }); }
static std::string notes() { return text([](uint8_t* b, size_t n) { return namb_synth_notes(b, n); }); }
static std::string state() { return text([](uint8_t* b, size_t n) { return namb_synth_state(b, n); }); }
static int find(int which, const std::string& want)
{
  const std::string all = text([&](uint8_t* b, size_t n) { return namb_synth_list(which, b, n); });
  int at = 0;
  for (size_t i = 0; i < all.size(); ++at)
  {
    const size_t e = all.find('\n', i);
    if (all.substr(i, e - i).find("\t" + want + "\t") != std::string::npos)
      return at;
    i = e + 1;
  }
  return -1;
}
static void sy(int f, double v) { namb_set_param(int(NAMB_P_SYNTH) + f, v); }

int main()
{
  const test::OwnHome own("namblood-synth-test");
  const std::string home = namb_paths::home();
  // The drums come from a folder there too.
  std::filesystem::copy("assets/drums", namb_paths::to_path(home + "/drums"));
  test::set_env("NAMB_DRUMS_DIR", home + "/drums");
  void* inst = namb_instance_new();
  constexpr int kBlock = 128;
  namb_host_start(inst, 48000, kBlock);
  std::vector<float> out;
  double beat = 0;
  int host = -1;
  const auto play = [&](double secs) {
    out.clear();
    float in[kBlock] = {0}, l[kBlock], r[kBlock];
    for (int k = int(secs * 48000 / kBlock); k > 0; --k)
    {
      if (host >= 0)
        namb_host_transport(inst, host, beat, 120);
      namb_host_process(inst, in, l, r, kBlock);
      if (host == 1)
        beat += kBlock * 2.0 / 48000;
      out.insert(out.end(), l, l + kBlock);
    }
    double e = 0;
    for (const float x : out)
      e += double(x) * x;
    return std::sqrt(e / double(out.size()));
  };

  check(play(0.5) < 1e-5, "silent until it is played");
  sy(NAMB_SY_PLAY, 1);
  play(1);
  const double beside = play(2);
  check(beside > 0.01, "played, it is heard");
  check(namb_instance_meter(inst, NAMB_M_SYNTH_POS) > 0 && namb_instance_meter(inst, NAMB_M_SYNTH_LEVEL) > 0, "and says where it is");
  namb_set_param(NAMB_P_OUTPUT_DB, -30);
  play(0.3);
  const double turned = play(2);
  check(turned > 0.5 * beside, "the rig's volume leaves it alone");
  sy(NAMB_SY_ROUTE, 1);
  play(0.5);
  const double through = play(2);
  check(through > 1e-4 && through < 0.1 * beside, "unless it goes through the rig");
  namb_set_param(NAMB_P_OUTPUT_DB, 0);
  sy(NAMB_SY_ROUTE, 0);

  // With the drums.
  namb_set_param(NAMB_P_DRUM_TEMPO, 120);
  play(0.77);
  namb_set_param(NAMB_P_DRUM_PLAY, 1);
  play(1.0);
  const double d0 = std::fmod(namb_instance_meter(inst, NAMB_M_SYNTH_POS), 16), d1 = std::fmod(namb_instance_meter(inst, NAMB_M_DRUM_POS), 16);
  check(std::fabs(d0 - 8) < 1.1 && std::fabs(d1 - 8) < 1.1, "the drums start, and it starts with them");
  namb_set_param(NAMB_P_DRUM_PLAY, 0);

  // In a DAW: with the song, wherever it is.
  sy(NAMB_SY_BARS, 4);
  host = 1;
  beat = 9;
  play(0.5);
  check(std::fabs(namb_instance_meter(inst, NAMB_M_SYNTH_POS) - 40) < 0.3, "in a DAW it is where the song is");
  host = 0;
  play(8);
  check(play(1) < 1e-4, "and quiet while the song stands still");
  host = -1;

  // Sounds and loops.
  check(namb_synth_pick(0, find(0, "Acid")) == 0 && name(0) == "Acid" && !namb_synth_edited(0), "a sound is picked");
  check(name(1) == "Four chords", "and the loop stays");
  sy(NAMB_SY_CUTOFF, 900);
  check(namb_synth_edited(0) == 1 && namb_synth_edited(1) == 1, "a turned knob marks it changed");
  check(namb_synth_pick(1, find(1, "Climb")) == 0 && !namb_synth_edited(1), "a loop is picked");
  const std::string climb = notes();
  sy(NAMB_SY_SCALE, 0);
  const std::string major = notes();
  check(!climb.empty() && major != climb, "another scale moves its notes");
  const std::string mine = "0,4,0,100;4,4,7,90;8,8,12,80";
  namb_synth_set_notes(u(mine), mine.size());
  check(notes() == mine, "notes are drawn");
  sy(NAMB_SY_KEY, 4);
  const std::string tune = "My tune", sound = "My/ sound", taken = "warm pad";
  check(namb_synth_save(1, u(tune), tune.size()) >= 0 && namb_synth_save(0, u(sound), sound.size()) >= 0, "both are saved");
  check(namb_synth_save(0, u(taken), taken.size()) == -1 && namb_synth_save(0, u(taken), 0) == -1, "but not over a built-in one, or without a name");
  const std::string kept = state();
  const std::string rig = text([](uint8_t* b, size_t n) { return namb_state(b, n); });

  namb_synth_pick(0, find(0, "Bells"));
  namb_synth_pick(1, find(1, "Hook"));
  check(notes() != mine, "others are picked");
  check(namb_get_param(int(NAMB_P_SYNTH) + NAMB_SY_KEY) == 4, "a built-in loop plays in the key that is set");
  sy(NAMB_SY_KEY, 0);
  check(namb_synth_state_apply(u(kept), kept.size()) == 0 && state() == kept, "everything goes back to how it was");
  namb_synth_pick(0, find(0, "Bells"));
  sy(NAMB_SY_KEY, 0);
  check(namb_synth_pick(1, find(1, "My tune")) == 0 && notes() == mine && namb_get_param(int(NAMB_P_SYNTH) + NAMB_SY_KEY) == 4, "a loop of one's own comes back in its key");
  check(namb_synth_pick(0, find(0, "My/ sound")) == 0 && std::fabs(namb_get_param(int(NAMB_P_SYNTH) + NAMB_SY_CUTOFF) - 900) < 1e-6, "and a sound with its knobs");
  check(namb_synth_delete(0, find(0, "Bells")) == -1 && namb_synth_delete(0, find(0, "My/ sound")) == 0 && find(0, "My/ sound") == -1, "only one's own can be deleted");

  // A DAW's project brings it back.
  void* other = namb_instance_new();
  check(name(0) == "Warm pad", "another plugin has a synth of its own");
  check(namb_state_apply(u(rig), rig.size()) == 0 && state() == kept, "a DAW's project brings the synth back");
  for (int i = 0; i < 50; ++i)
  {
    namb_synth_surprise(0);
    namb_synth_surprise(1);
    if (notes().empty() || name(0).empty())
      check(false, "a surprise has notes and a name");
  }
  namb_instance_free(other);
  namb_instance_use(inst);
  const std::string junk = "{\"sound\":3,\"loop\":[]}";
  const std::string was = state();
  namb_synth_state_apply(u(junk), junk.size());
  check(state() == was, "nonsense changes nothing");

  // Three parts, each with its sound and its loop.
  {
    void* p = namb_instance_new();
    namb_host_start(p, 48000, kBlock);
    inst = p;
    const auto part = [](int k, int f, double v) { namb_set_param(int(NAMB_P_SYNTH) + k * NAMB_SY_STRIDE + f, v); };
    check(namb_synth_part(1) == 1 && namb_synth_pick(0, find(0, "Acid")) == 0 && name(0) == "Acid", "the second part has a sound of its own");
    check(namb_synth_part(0) == 0 && name(0) == "Warm pad", "and the first keeps its own");
    sy(NAMB_SY_PLAY, 1);
    play(1);
    const double one = play(2);
    check(namb_instance_meter(p, NAMB_M_SYNTH_LEVEL + 4) < 1e-4, "a part that is off is silent");
    part(1, NAMB_SY_ON, 1);
    part(1, NAMB_SY_VOLUME, 6);
    play(1);
    const double two = play(2);
    check(two > 1.2 * one && namb_instance_meter(p, NAMB_M_SYNTH_LEVEL + 4) > 0.01, "turned on, it plays along");
    part(1, NAMB_SY_BARS, 1);
    part(0, NAMB_SY_BARS, 4);
    play(5);
    const double a = namb_instance_meter(p, NAMB_M_SYNTH_POS), b = namb_instance_meter(p, NAMB_M_SYNTH_POS + 4);
    check(std::fabs(std::fmod(a, 16) - b) < 0.01, "loops of different lengths stay together");
    part(2, NAMB_SY_KEY, 5);
    check(namb_get_param(int(NAMB_P_SYNTH) + NAMB_SY_KEY) == 5, "they share the key");
    const std::string was = notes();
    namb_synth_part(2);
    const std::string was1 = notes();
    part(1, NAMB_SY_SCALE, 0);
    const bool moved1 = notes() != was1;
    namb_synth_part(0);
    check(moved1 && notes() != was, "another scale moves them all");
    check(namb_synth_pick(2, find(2, "House party")) == 0 && name(2) == "House party" && !namb_synth_edited(2) && name(0) == "Clav", "a set brings all three");
    part(2, NAMB_SY_VOLUME, -20);
    check(namb_synth_edited(2) == 1, "and knows when it is changed");
    const std::string mine = "My set";
    check(namb_synth_save(2, u(mine), mine.size()) >= 0 && find(2, "My set") >= 0 && !namb_synth_edited(2), "a set is saved");
    const std::string kept3 = state();
    namb_synth_pick(2, find(2, "Dub"));
    check(namb_synth_state_apply(u(kept3), kept3.size()) == 0 && state() == kept3, "and comes back");

    // The state from before there were three parts.
    const std::string old = R"({"format":"namblood-synth","version":1,"level":-9,"route":1,"sound_edited":true,"loop_edited":false,"sound":{"name":"Old one","settings":{"cutoff":777}},"loop":{"name":"Old loop","key":2,"scale":0,"bars":2,"arp":0,"arp_rate":1,"notes":"0,4,0,100"}})";
    check(namb_synth_state_apply(u(old), old.size()) == 0 && name(0) == "Old one" && name(1) == "Old loop" && namb_synth_edited(0) == 1 &&
              namb_get_param(int(NAMB_P_SYNTH) + NAMB_SY_CUTOFF) == 777 && namb_get_param(int(NAMB_P_SYNTH) + NAMB_SY_LEVEL) == -9 &&
              namb_get_param(int(NAMB_P_SYNTH) + NAMB_SY_KEY) == 2 && namb_get_param(int(NAMB_P_SYNTH) + NAMB_SY_STRIDE + NAMB_SY_ON) == 0,
          "what was saved with one part comes back as the first");

    // Its own chain, beside the guitar's and the drums'.
    namb_synth_pick(2, find(2, "Night drive"));
    sy(NAMB_SY_LEVEL, 0);
    sy(NAMB_SY_ROUTE, 0);
    play(1);
    const double bare = play(2);
    const std::string cap = own.copy("third_party/NeuralAmpModelerCore/example_models/wavenet.nam");
    const int amp = namb_slot_insert(NAMB_SYNTH_ROW, 0, u(cap), cap.size());
    check(amp >= 0, "an amp goes into the synth's chain");
    play(1);
    const double amped = play(2);
    check(amped > 1e-3 && std::fabs(amped - bare) > 0.05 * bare, "and the synth plays through it");
    namb_block_set(amp, NAMB_B_ENABLED, 0);
    play(1);
    const double passed = play(2);
    check(std::fabs(passed - bare) < 0.1 * bare, "bypassed, it sounds as it did");
    namb_block_set(amp, NAMB_B_ENABLED, 1);
    sy(NAMB_SY_PLAY, 0);
    play(8);
    const double hush = play(1);
    check(hush < 1e-3, "stopped, its chain is quiet");
    // A guitar preset leaves it be.
    const std::string file = home + "/rig.nambpreset", pname = "Rig";
    const int before = namb_chain_count();
    check(namb_preset_save(u(file), file.size(), u(pname), pname.size()) == 0, "a preset is saved");
    namb_slot_insert(0, 0, u(cap), cap.size());
    check(namb_chain_count() == before + 1 && namb_preset_load(u(file), file.size()) == 0 && namb_chain_count() == before, "a guitar preset leaves the synth's chain alone");
    const std::string whole = text([](uint8_t* b, size_t n) { return namb_state(b, n); });
    void* q = namb_instance_new();
    check(namb_state_apply(u(whole), whole.size()) == 0 && namb_chain_count() == before, "a DAW's project brings its chain back");
    namb_instance_free(q);
    namb_instance_use(p);

    // Played from a keyboard, as a DAW sends it.
    sy(NAMB_SY_KEYS, 1);
    namb_instance_midi(p, 0x90, 60, 100);
    const double key = play(0.5);
    namb_instance_midi(p, 0x80, 60, 0);
    play(8);
    const double off = play(0.5);
    check(key > 0.003 && off < 1e-3, "a keyboard plays it while it stands still");
    sy(NAMB_SY_KEYS, 0);
    namb_instance_midi(p, 0x90, 60, 100);
    check(play(0.5) < 1e-3, "unless it is told not to listen");
    namb_instance_midi(p, 0x80, 60, 0);
    namb_midi_pump();
    // Recorded into the second part's loop.
    sy(NAMB_SY_KEYS, 2);
    namb_synth_part(1);
    namb_synth_set_notes(nullptr, 0);
    part(1, NAMB_SY_BARS, 1);
    namb_set_param(NAMB_P_DRUM_TEMPO, 120);
    sy(NAMB_SY_RECORD, 1);
    sy(NAMB_SY_PLAY, 1);
    play(0.5);
    namb_instance_midi(p, 0x90, 60, 100);
    play(0.5);
    namb_instance_midi(p, 0x80, 60, 0);
    play(0.1);
    const int low = 48 + int(namb_get_param(int(NAMB_P_SYNTH) + NAMB_SY_KEY));
    check(namb_synth_take() == 1 && notes() == "4,4," + std::to_string(60 - low) + ",100", "what is played is recorded");
    check(namb_synth_take() == 0, "once");
    sy(NAMB_SY_RECORD, 0);

    // Knobs and pedals: each part has its own targets, apart from the blocks'.
    const auto map = [&](int target, int cc) {
      namb_midi_learn(target);
      namb_midi_event(0xB0, cc, 100);
    };
    namb_midi_set_programs(0);
    const auto of = [](int k, int f) { return k == 0 ? int(NAMB_P_SYNTH) + f : NAMB_MIDI_SYNTH + k * NAMB_SY_STRIDE + f; };
    const auto value = [](int k, int f) { return namb_get_param(int(NAMB_P_SYNTH) + k * NAMB_SY_STRIDE + f); };
    bool mapped = true;
    for (int k = 0; k < NAMB_SY_PARTS; ++k)
    {
      map(of(k, NAMB_SY_ON), 20 + k);
      map(of(k, NAMB_SY_VOLUME), 30 + k);
      map(of(k, NAMB_SY_CUTOFF), 40 + k);
      const double on = value(k, NAMB_SY_ON);
      namb_midi_event(0xB0, 20 + k, 0);
      namb_midi_event(0xB0, 20 + k, 127);
      mapped &= value(k, NAMB_SY_ON) != on;
      namb_midi_event(0xB0, 30 + k, 127);
      namb_midi_event(0xB0, 40 + k, 127);
      mapped &= std::fabs(value(k, NAMB_SY_VOLUME) - 6) < 1e-6 && std::fabs(value(k, NAMB_SY_CUTOFF) - 18000) < 1;
      namb_midi_event(0xB0, 30 + k, 0);
      namb_midi_event(0xB0, 40 + k, 0);
      mapped &= std::fabs(value(k, NAMB_SY_VOLUME) + 40) < 1e-6 && std::fabs(value(k, NAMB_SY_CUTOFF) - 40) < 1;
    }
    check(mapped, "MIDI controls turn each part on and off, and its volume and filter");
    while (namb_midi_count() > 0)
      namb_midi_remove(0);

    // The drums, played above, from a folder whose name is not all ASCII.
    for (int i = 0; i < 400 && namb_instance_meter(p, NAMB_M_DRUM_KIT) == 1; ++i)
      test::sleep_ms(10);
    check(namb_instance_meter(p, NAMB_M_DRUM_KIT) == 2, "the drums are loaded");
    // Settings, in a home whose name is not all ASCII.
    namb_set_ui_zoom(125);
    std::error_code none;
    check(namb_ui_zoom() == 125 && std::filesystem::exists(namb_paths::to_path(namb_paths::config() + "/ui-zoom"), none), "a setting is kept");
    std::string kept;
    if (std::ifstream f(namb_paths::to_path(file)); f)
      kept.assign(std::istreambuf_iterator<char>(f), {});
    check(kept.find("Rig") != std::string::npos && namb_paths::message(kept) == kept, "the preset is where it was put, in UTF-8");

    // Files.
    const std::string mid = home + "/loop.mid", wav = home + "/loop é.wav";
    namb_synth_pick(2, find(2, "Night drive"));
    const std::string st = state();
    check(namb_synth_export(0, u(mid), mid.size()) == 0, "the loops are written as MIDI");
    const auto size_of = [](const std::string& f) {
      std::error_code ec;
      const auto n = std::filesystem::file_size(namb_paths::to_path(f), ec);
      return ec ? -1L : long(n);
    };
    check(size_of(mid) > 200, "with notes in it");
    check(namb_synth_export(1, u(wav), wav.size()) == 0 && state() == st, "and as sound, changing nothing");
    // Four bars at 120: 8 seconds of stereo floats.
    check(std::labs(size_of(wav) - 8L * 48000 * 8) < 400, "as long as the loop");
    check(play(1) > 0.003, "while it goes on playing");
    namb_instance_free(p);
  }

  std::printf(failures ? "%d failed\n" : "all checks passed\n", failures);
  return failures ? 1 : 0;
}
