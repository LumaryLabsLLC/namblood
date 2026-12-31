// Both ends of the link in one process: an "editor" engine whose setters and finished changes
// reach a "plugin" engine. make link-test
#include "../native/namb.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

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
    usleep(10000);
  }
}

int main(int argc, char** argv)
{
  const std::string capture = argc > 1 ? argv[1] : "";
  void* plugin = namb_instance_new();
  void* srv = namb_link_serve(plugin, wake, nullptr, "Link Test DAW");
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
      usleep(10000);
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
  const int drum_echo = namb_link_pump(srv) & 2;
  (void)drum_echo;

  namb_instance_set_param(plugin, NAMB_P_TREBLE, 2.0); // automation in the DAW
  namb_link_push_param(srv, NAMB_P_TREBLE, 2.0);
  usleep(200000);
  namb_instance_use(editor);
  bits = namb_link_poll();
  CHECK((bits & 1) && std::fabs(namb_get_param(NAMB_P_TREBLE) - 2.0) < 1e-9, "automation in the DAW shows in the editor");
  usleep(100000);
  const int echo = namb_link_pump(srv);
  CHECK(echo == 0, "without echoing back as a change");

  // An editor that goes without a word (a crash) leaves no sample playing.
  {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    CHECK(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "another editor links");
    const std::string line = "{\"t\":\"rf\",\"i\":1}\n";
    CHECK(::write(fd, line.data(), line.size()) == ssize_t(line.size()), "and starts a sample");
    settle(srv, 300);
    namb_instance_use(plugin);
    const int on = namb_riff_playing();
    ::close(fd);
    settle(srv, 300);
    namb_instance_use(plugin);
    CHECK(on == 1 && namb_riff_playing() == -1, "which stops when it is gone");
    namb_instance_use(editor);
  }

  namb_link_close(srv);
  usleep(200000);
  namb_instance_use(editor);
  CHECK(namb_link_poll() & 2, "closing the plugin tells the editor to close");
  std::printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
