// Both ends of the link in one process: an "editor" engine whose setters and finished changes
// reach a "plugin" engine. make link-test
#include "../native/namb.h"
#include "nam_blood_clap.h"
#include "test_sys.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int failures = 0;
#define CHECK(c, msg)                                                                                                 \
  do                                                                                                                  \
  {                                                                                                                   \
    const bool pass_ = (c);                                                                                           \
    std::printf("  %s %s\n", pass_ ? "ok  " : "FAIL", msg);                                                          \
    if (!pass_)                                                                                                       \
      ++failures;                                                                                                     \
  } while (0)

static void wake(void*) {}

static void settle(void* srv, int ms)
{
  for (int i = 0; i < ms / 10; ++i)
  {
    namb_link_pump(srv);
    test::sleep_ms(10);
  }
}

int main(int argc, char** argv)
{
  test::OwnHome home("namblood-link-test");
  const std::string capture = argc > 1 ? home.copy(test::args(argc, argv)[1]) : "";
  void* plugin = namb_instance_new();
  void* srv = namb_link_serve(plugin, wake, nullptr, "Link Test DAW");
  namb_link_set_synth(srv);
  char path[512] = {0};
  namb_link_path(srv, reinterpret_cast<uint8_t*>(path), sizeof(path) - 1);

  void* editor = namb_instance_new(); // the app's engine; current from here on
  CHECK(namb_link_connect(reinterpret_cast<const uint8_t*>(path), std::strlen(path)) == 0, "the editor links");
  namb_instance_use(editor);
  settle(srv, 200);
  int bits = namb_link_poll();
  CHECK(bits & 1, "and takes the plugin's rig");
  char host[64] = {0};
  namb_link_host(reinterpret_cast<uint8_t*>(host), sizeof(host) - 1);
  CHECK(std::string(host) == "Link Test DAW", "and learns the DAW's name");
  CHECK(namb_link_wants_synth() == 1, "and that it is the synth");
  CHECK(namb_audio_running() == 1, "the editor shows audio running (in the DAW)");

  namb_set_param(NAMB_P_OUTPUT_DB, -12.0);
  namb_set_param(NAMB_P_BASS, 7.5);
  settle(srv, 200);
  CHECK(std::fabs(namb_instance_get_param(plugin, NAMB_P_OUTPUT_DB) + 12.0) < 1e-9, "a knob turned in the editor reaches the plugin");
  CHECK(std::fabs(namb_instance_get_param(plugin, NAMB_P_BASS) - 7.5) < 1e-9, "every knob");

  if (!capture.empty())
  {
    namb_history_commit();
    namb_instance_use(editor);
    CHECK(namb_slot_insert(0, 2, reinterpret_cast<const uint8_t*>(capture.data()), capture.size()) == 0, "the editor adds a capture");
    namb_history_commit(); // a finished change: the whole rig goes over
    int waited = 0;
    for (; waited < 300; ++waited)
    {
      namb_link_pump(srv);
      namb_instance_use(plugin);
      const int n = namb_chain_count();
      namb_instance_use(editor);
      if (n == 1)
        break;
      test::sleep_ms(10);
    }
    namb_instance_use(plugin);
    CHECK(namb_chain_count() == 1, "and the plugin loads it");
    namb_instance_use(editor);
    namb_block_set(0, NAMB_B_MIX, 0.25);
    settle(srv, 200);
    namb_instance_use(plugin);
    CHECK(std::fabs(namb_block_get(0, NAMB_B_MIX) - 0.25) < 1e-9, "block knobs reach it too");
    namb_instance_use(editor);
    CHECK(namb_undo() == 0, "undo in the editor (the knob)");
    settle(srv, 400);
    namb_instance_use(plugin);
    const double pmix = namb_block_get(0, NAMB_B_MIX);
    namb_instance_use(editor);
    CHECK(std::fabs(pmix - 1.0) < 1e-9, "undoes the knob in the plugin");
    namb_instance_use(editor);
    CHECK(namb_undo() == 0, "undo again (the capture)");
    settle(srv, 400);
    namb_instance_use(plugin);
    CHECK(namb_chain_count() == 0, "removes it in the plugin");
  }

  // The pedal designer's samples play in the plugin.
  {
    auto in_plugin = [&] {
      namb_instance_use(plugin);
      const int r = namb_riff_playing();
      namb_instance_use(editor);
      return r;
    };
    namb_instance_use(editor);
    CHECK(namb_riff(4) == 0, "the editor starts a sample");
    settle(srv, 200);
    CHECK(in_plugin() == 4, "and the plugin plays it");
    namb_riff(-1);
    settle(srv, 200);
    CHECK(in_plugin() == -1, "until the editor stops it");
  }

  // A pedal wired up in the editor plays in the plugin, knobs and rewiring included.
  {
    namb_instance_use(editor);
    std::vector<uint8_t> boost(size_t(namb_pedal_starter(1, nullptr, 0))), drive(size_t(namb_pedal_starter(2, nullptr, 0)));
    namb_pedal_starter(1, boost.data(), boost.size());
    namb_pedal_starter(2, drive.data(), drive.size());
    auto name_in_plugin = [&] {
      namb_instance_use(plugin);
      std::vector<uint8_t> t(size_t(namb_pedal_text(0, nullptr, 0)));
      namb_pedal_text(0, t.data(), t.size());
      namb_instance_use(editor);
      return std::string(t.begin(), t.end());
    };
    CHECK(namb_pedal_insert(0, 0, boost.data(), boost.size()) == 0, "the editor adds a pedal");
    namb_history_commit();
    settle(srv, 400);
    CHECK(name_in_plugin().find("name Clean boost") != std::string::npos, "and the plugin plays it");
    namb_block_set(0, NAMB_B_KNOB, 8.0);
    settle(srv, 200);
    CHECK(name_in_plugin().find(" 0 8 Gain") != std::string::npos, "its knobs reach the plugin");
    CHECK(namb_pedal_set(0, drive.data(), drive.size()) == 0, "the editor rewires it");
    namb_history_commit();
    settle(srv, 400);
    CHECK(name_in_plugin().find("name Soft drive") != std::string::npos, "and the plugin follows");

    // The editor watches it play in the plugin.
    {
      namb_host_start(plugin, 48000, 128);
      namb_pedal_watch(0);
      settle(srv, 200);
      auto play = [&] {
        namb_instance_use(plugin);
        static double at = 0;
        float in[128], l[128], r[128];
        for (int k = 0; k < 60; ++k)
        {
          for (float& x : in)
            x = float(0.1 * std::sin(at += 2 * M_PI * 196 / 48000));
          namb_host_process(plugin, in, l, r, 128);
        }
        namb_instance_use(editor);
      };
      auto live = [] {
        std::vector<uint8_t> t(8192);
        const size_t n = size_t(namb_pedal_live(t.data(), t.size()));
        return std::string(t.begin(), t.begin() + long(std::min(n, t.size())));
      };
      std::string seen;
      for (int i = 0; i < 20 && seen.find("spec\t") == std::string::npos; ++i)
      {
        play();
        settle(srv, 60);
        seen = live();
      }
      CHECK(seen.find("\nin\t") != std::string::npos && seen.find("\nspec\t") != std::string::npos, "the editor sees the pedal play in the plugin");
      namb_pedal_watch(-1);
      settle(srv, 200);
      namb_host_stop(plugin);
    }

    // On the board nothing is a step in the history yet, and it is still heard.
    CHECK(namb_pedal_set(0, boost.data(), boost.size()) == 0, "a change on the board");
    settle(srv, 200);
    CHECK(name_in_plugin().find("name Clean boost") != std::string::npos, "is heard in the plugin at once");
    namb_chain_clear();
    namb_link_sync();
    settle(srv, 300);
    CHECK(name_in_plugin().empty(), "so is taking the pedal away");
    CHECK(namb_pedal_insert(0, 0, drive.data(), drive.size()) == 0, "and putting one there");
    namb_link_sync();
    settle(srv, 300);
    CHECK(name_in_plugin().find("name Soft drive") != std::string::npos, "before it is done");
    namb_chain_clear();
    namb_history_commit();
    settle(srv, 300);
  }

  // The drums: a groove picked and a step set in the editor play in the plugin.
  namb_instance_use(editor);
  CHECK(namb_drum_groove_load(1) == 0, "the editor picks a groove");
  namb_drum_set_cell(0, 0, 3, 127);
  namb_set_param(NAMB_P_DRUM_PLAY, 1.0);
  char ename[128] = {0};
  namb_drum_name(reinterpret_cast<uint8_t*>(ename), sizeof(ename) - 1);
  const double etempo = namb_get_param(NAMB_P_DRUM_TEMPO);
  settle(srv, 300);
  namb_instance_use(plugin);
  char pname[128] = {0};
  namb_drum_name(reinterpret_cast<uint8_t*>(pname), sizeof(pname) - 1);
  const int pcell = namb_drum_cell(0, 0, 3);
  const int pedited = namb_drum_edited();
  namb_instance_use(editor);
  CHECK(std::string(pname) == ename, "the plugin plays the same groove");
  CHECK(pcell == 127 && pedited == 1, "with the editor's step (accent on the kick)");
  CHECK(std::fabs(namb_instance_get_param(plugin, NAMB_P_DRUM_TEMPO) - etempo) < 1e-9, "at the groove's tempo");
  CHECK(namb_instance_get_param(plugin, NAMB_P_DRUM_PLAY) > 0.5, "and the drums are on in the plugin");
  // The synth: its knobs, a sound picked and notes drawn.
  {
    auto text = [](auto f) {
      std::vector<uint8_t> t(65536);
      return std::string(t.begin(), t.begin() + long(f(t.data(), t.size())));
    };
    auto state = [&] { return text([](uint8_t* b, size_t n) { return namb_synth_state(b, n); }); };
    namb_instance_use(editor);
    const std::string drawn = "0,4,3,100;8,8,7,90";
    CHECK(namb_synth_pick(0, 5) == 0, "the editor picks a synth sound");
    namb_synth_set_notes(reinterpret_cast<const uint8_t*>(drawn.data()), drawn.size());
    namb_set_param(int(NAMB_P_SYNTH) + NAMB_SY_CUTOFF, 777.0);
    namb_set_param(int(NAMB_P_SYNTH) + NAMB_SY_PLAY, 1.0);
    const std::string mine = state();
    settle(srv, 300);
    namb_instance_use(plugin);
    const std::string theirs = state();
    namb_instance_use(editor);
    CHECK(theirs == mine && mine.find("0,4,3,100;8,8,7,90") != std::string::npos, "and the plugin has the same synth");
    CHECK(namb_instance_get_param(plugin, int(NAMB_P_SYNTH) + NAMB_SY_PLAY) > 0.5, "playing");
    // It plays there, and the editor follows it.
    namb_host_start(plugin, 48000, 128);
    double pos = -1;
    for (int i = 0; i < 20 && pos <= 0; ++i)
    {
      float in[128] = {0}, l[128], r[128];
      namb_instance_use(plugin);
      for (int k = 0; k < 60; ++k)
        namb_host_process(plugin, in, l, r, 128);
      namb_instance_use(editor);
      settle(srv, 60);
      pos = namb_meter(NAMB_M_SYNTH_POS);
    }
    CHECK(pos > 0 && namb_meter(NAMB_M_SYNTH_LEVEL) > 0, "the editor sees where it is");
    namb_host_stop(plugin);
    settle(srv, 100);
    namb_set_param(int(NAMB_P_SYNTH) + NAMB_SY_PLAY, 0.0);
    settle(srv, 200);
  }
  // Changed in the plugin by playing: the editor follows, and does not send it back.
  {
    settle(srv, 200);
    namb_instance_use(editor);
    namb_link_poll();
    namb_instance_use(plugin);
    const std::string played = "0,2,5,80;4,2,9,110";
    namb_synth_set_notes(reinterpret_cast<const uint8_t*>(played.data()), played.size());
    namb_link_push_synth(srv);
    settle(srv, 200); // (both ends share this process: the change went out from the editor's too)
    namb_instance_use(editor);
    const int got = namb_link_poll();
    std::string here(size_t(namb_synth_state(nullptr, 0)), ' ');
    namb_synth_state(reinterpret_cast<uint8_t*>(here.data()), here.size());
    CHECK((got & 8) && here.find(played) != std::string::npos, "what was played in the DAW shows in the editor");
    test::sleep_ms(100);
    CHECK(namb_link_pump(srv) == 0, "and is not sent back");
    // The keys play the part picked in the editor.
    namb_synth_part(2);
    namb_synth_key(60, 100);
    settle(srv, 200);
    namb_instance_use(plugin);
    CHECK(namb_synth_part(-1) == 2, "a key plays the part picked in the editor");
    namb_instance_use(editor);
    namb_synth_key(60, 0);
    namb_synth_part(0);
    settle(srv, 100);
  }
  const int drum_echo = namb_link_pump(srv) & 2;
  (void)drum_echo;

  namb_instance_set_param(plugin, NAMB_P_TREBLE, 2.0); // automation in the DAW
  namb_link_push_param(srv, NAMB_P_TREBLE, 2.0);
  test::sleep_ms(200);
  namb_instance_use(editor);
  bits = namb_link_poll();
  CHECK((bits & 1) && std::fabs(namb_get_param(NAMB_P_TREBLE) - 2.0) < 1e-9, "automation in the DAW shows in the editor");
  test::sleep_ms(100);
  const int echo = namb_link_pump(srv);
  CHECK(echo == 0, "without echoing back as a change");

  // An editor that goes without a word (a crash) leaves no sample playing.
  {
    bool ok = false;
    const test::Sock fd = test::link(path, ok);
    CHECK(ok, "another editor links");
    CHECK(test::write(fd, "{\"t\":\"rf\",\"i\":1}\n"), "and starts a sample");
    settle(srv, 300);
    namb_instance_use(plugin);
    const int on = namb_riff_playing();
    test::close(fd);
    settle(srv, 300);
    namb_instance_use(plugin);
    CHECK(on == 1 && namb_riff_playing() == -1, "which stops when it is gone");
    namb_instance_use(editor);
  }

  // One that hangs, never reading: the plugin goes on as ever, and can be closed.
  {
    void* other = namb_instance_new();
    void* s2 = namb_link_serve(other, wake, nullptr, "Link Test DAW");
    char p2[512] = {0};
    namb_link_path(s2, reinterpret_cast<uint8_t*>(p2), sizeof(p2) - 1);
    bool ok = false;
    const test::Sock fd = test::link(p2, ok);
    settle(s2, 200);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 5000; ++i)
      namb_link_push_state(s2);
    namb_link_close(s2);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 5000;
    char msg[128];
    std::snprintf(msg, sizeof msg, "an editor that hangs holds nothing up (%.2f ms a rig)", ms);
    CHECK(ok && ms < 2.0, msg);
    test::close(fd);
    namb_instance_use(editor);
  }

  namb_link_close(srv);
  test::sleep_ms(200);
  namb_instance_use(editor);
  CHECK(namb_link_poll() & 2, "closing the plugin tells the editor to close");
  std::printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
