// Both ends of the link in one process: an "editor" engine whose setters and finished changes
// reach a "plugin" engine. make link-test
#include "../native/namb.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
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

  namb_link_close(srv);
  usleep(200000);
  namb_instance_use(editor);
  CHECK(namb_link_poll() & 2, "closing the plugin tells the editor to close");
  std::printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
