// A minimal CLAP host that checks the built plugin the way a DAW uses it:
//   make plugin-test CAPTURE=/path/to/capture.nam
// Loads the .clap, plays a guitar-like tone through a rig at 44.1 kHz (so the rate conversion
// runs), moves a parameter as automation, saves and restores the project state, and talks to
// the instance over its link socket as the editor would.

#include <clap/clap.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <dlfcn.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace
{
int failures = 0;
#define CHECK(cond, ...)                                                                                              \
  do                                                                                                                  \
  {                                                                                                                   \
    if (!(cond))                                                                                                      \
    {                                                                                                                 \
      std::printf("  FAIL %s:%d  ", __FILE__, __LINE__);                                                             \
      std::printf(__VA_ARGS__);                                                                                       \
      std::printf("\n");                                                                                              \
      ++failures;                                                                                                     \
    }                                                                                                                 \
    else                                                                                                              \
    {                                                                                                                 \
      std::printf("  ok   ");                                                                                         \
      std::printf(__VA_ARGS__);                                                                                       \
      std::printf("\n");                                                                                              \
    }                                                                                                                 \
  } while (0)

std::atomic<bool> callback_requested{false};

const void* host_ext(const clap_host_t*, const char*) { return nullptr; }
void host_noop(const clap_host_t*) {}
void host_callback(const clap_host_t*) { callback_requested = true; }

clap_host_t host = {CLAP_VERSION_INIT, nullptr, "NAM Blood test host", "test", "", "1.0", host_ext, host_noop, host_noop, host_callback};

struct Events
{
  std::vector<clap_event_param_value_t> evs;
  static uint32_t size(const clap_input_events_t* l) { return uint32_t(static_cast<Events*>(l->ctx)->evs.size()); }
  static const clap_event_header_t* get(const clap_input_events_t* l, uint32_t i)
  {
    return &static_cast<Events*>(l->ctx)->evs[i].header;
  }
};

struct MidiEvents
{
  std::vector<clap_event_midi_t> evs;
  static uint32_t size(const clap_input_events_t* l) { return uint32_t(static_cast<MidiEvents*>(l->ctx)->evs.size()); }
  static const clap_event_header_t* get(const clap_input_events_t* l, uint32_t i)
  {
    return &static_cast<MidiEvents*>(l->ctx)->evs[i].header;
  }
};

clap_event_midi_t midi(uint8_t a, uint8_t b, uint8_t c)
{
  clap_event_midi_t m{};
  m.header = {sizeof(m), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_MIDI, 0};
  m.port_index = 0;
  m.data[0] = a;
  m.data[1] = b;
  m.data[2] = c;
  return m;
}

bool out_push(const clap_output_events_t*, const clap_event_header_t*) { return true; }

struct Stream
{
  std::string data;
  size_t pos = 0;
};
int64_t s_write(const clap_ostream_t* s, const void* buf, uint64_t n)
{
  static_cast<Stream*>(s->ctx)->data.append(static_cast<const char*>(buf), size_t(n));
  return int64_t(n);
}
int64_t s_read(const clap_istream_t* s, void* buf, uint64_t n)
{
  auto* st = static_cast<Stream*>(s->ctx);
  const size_t k = std::min<size_t>(size_t(n), st->data.size() - st->pos);
  std::memcpy(buf, st->data.data() + st->pos, k);
  st->pos += k;
  return int64_t(k);
}

double rms(const std::vector<float>& v)
{
  double e = 0;
  for (float x : v)
    e += double(x) * x;
  return std::sqrt(e / std::max<size_t>(1, v.size()));
}

std::string read_line(int fd, int timeout_ms)
{
  std::string line;
  char c;
  while (true)
  {
    pollfd p{fd, POLLIN, 0};
    if (::poll(&p, 1, timeout_ms) <= 0)
      return line;
    if (::read(fd, &c, 1) != 1)
      return line;
    if (c == '\n')
      return line;
    line.push_back(c);
  }
}

// Reads lines until one starts with `prefix`, answering main-thread callbacks meanwhile.
std::string wait_for(int fd, const clap_plugin_t* p, const char* prefix)
{
  for (int i = 0; i < 200; ++i)
  {
    if (callback_requested.exchange(false))
      p->on_main_thread(p);
    const std::string l = read_line(fd, 20);
    if (l.rfind(prefix, 0) == 0)
      return l;
  }
  return "";
}
} // namespace

int main(int argc, char** argv)
{
  if (argc < 3)
  {
    std::fprintf(stderr, "usage: test_host <NAM Blood.clap> <capture.nam>\n");
    return 2;
  }
  const std::string bundle = argv[1];
  const std::string capture = argv[2];
  const std::string bin = bundle + "/Contents/MacOS/NAM Blood";
  void* lib = dlopen(bin.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!lib)
  {
    std::printf("could not load %s: %s\n", bin.c_str(), dlerror());
    return 1;
  }
  auto* entry = static_cast<const clap_plugin_entry_t*>(dlsym(lib, "clap_entry"));
  CHECK(entry && entry->init(bundle.c_str()), "the bundle exports a CLAP entry");
  auto* factory = static_cast<const clap_plugin_factory_t*>(entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
  CHECK(factory && factory->get_plugin_count(factory) == 1, "one plugin in the factory");
  const clap_plugin_t* p = factory->create_plugin(factory, &host, "org.namblood.plugin");
  CHECK(p && p->init(p), "the plugin initializes");

  auto* params = static_cast<const clap_plugin_params_t*>(p->get_extension(p, CLAP_EXT_PARAMS));
  auto* state = static_cast<const clap_plugin_state_t*>(p->get_extension(p, CLAP_EXT_STATE));
  auto* latency = static_cast<const clap_plugin_latency_t*>(p->get_extension(p, CLAP_EXT_LATENCY));
  auto* gui = static_cast<const clap_plugin_gui_t*>(p->get_extension(p, CLAP_EXT_GUI));
  CHECK(params && state && latency && gui, "params, state, latency and gui are offered");
  CHECK(params->count(p) == 8, "eight automatable parameters (%u)", params->count(p));

  // A rig with one capture, as a DAW project would restore it.
  std::string rig = std::string("{\"format\":\"namblood-preset\",\"name\":\"Test rig\",\"blocks\":[{\"file\":\"") + capture +
                    "\",\"row\":0,\"col\":0}]}";
  Stream in_state{rig};
  clap_istream_t is{&in_state, s_read};
  CHECK(state->load(p, &is), "the state loads a rig with a capture");

  const double rate = 44100.0;
  const uint32_t block = 512;
  CHECK(p->activate(p, rate, 1, block), "activates at 44.1 kHz");
  CHECK(p->start_processing(p), "starts processing");
  const uint32_t lat = latency->get(p);
  CHECK(lat > 0 && lat < 512, "reports the rate conversion's latency (%u frames)", lat);

  std::vector<float> inl(block), inr(block), outl(block), outr(block), all_out;
  float* ins[2] = {inl.data(), inr.data()};
  float* outs[2] = {outl.data(), outr.data()};
  clap_audio_buffer_t ain{ins, nullptr, 2, 0, 0};
  clap_audio_buffer_t aout{outs, nullptr, 2, 0, 0};
  Events events;
  clap_input_events_t iev{&events, Events::size, Events::get};
  clap_output_events_t oev{nullptr, out_push};
  clap_process_t proc{};
  proc.frames_count = block;
  proc.audio_inputs = &ain;
  proc.audio_inputs_count = 1;
  proc.audio_outputs = &aout;
  proc.audio_outputs_count = 1;
  proc.in_events = &iev;
  proc.out_events = &oev;

  auto run = [&](int blocks, std::vector<float>& sink) {
    static double phase = 0;
    for (int b = 0; b < blocks; ++b)
    {
      for (uint32_t i = 0; i < block; ++i)
      {
        // A decaying low E with some harmonics.
        const double x = 0.25 * (std::sin(phase) + 0.4 * std::sin(2 * phase) + 0.2 * std::sin(3 * phase));
        inl[i] = inr[i] = float(x);
        phase += 2 * M_PI * 82.41 / rate;
      }
      p->process(p, &proc);
      events.evs.clear();
      sink.insert(sink.end(), outl.begin(), outl.end());
    }
  };

  run(int(rate / block * 2), all_out); // two seconds
  bool finite = true;
  for (float x : all_out)
    finite = finite && std::isfinite(x);
  const double level = rms(std::vector<float>(all_out.end() - long(rate), all_out.end()));
  CHECK(finite, "the output is finite");
  CHECK(level > 1e-4, "the capture plays (rms %.4f)", level);

  // Automation: the volume to -40 dB.
  clap_event_param_value_t ev{};
  ev.header = {sizeof(ev), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
  ev.param_id = 1; // NAMB_P_OUTPUT_DB
  ev.value = -40.0;
  events.evs.push_back(ev);
  std::vector<float> quiet;
  run(int(rate / block), quiet);
  const double quiet_level = rms(std::vector<float>(quiet.end() - long(rate / 2), quiet.end()));
  CHECK(quiet_level < level * 0.05, "automation turns the volume down (rms %.5f)", quiet_level);
  double v = 0;
  CHECK(params->get_value(p, 1, &v) && std::fabs(v + 40.0) < 1e-6, "the parameter reads back -40 dB");

  // The project state holds the rig.
  Stream out_state;
  clap_ostream_t os{&out_state, s_write};
  CHECK(state->save(p, &os) && out_state.data.find(capture) != std::string::npos, "the saved state holds the capture");
  CHECK(out_state.data.find("Test rig") != std::string::npos, "and the rig's name");

  // The editor's side of the link.
  char path[256];
  const char* tmp = std::getenv("TMPDIR");
  std::string dir = tmp && *tmp ? tmp : "/tmp/";
  if (dir.back() != '/')
    dir.push_back('/');
  std::snprintf(path, sizeof(path), "%snamblood-%d-0.sock", dir.c_str(), int(getpid()));
  int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
  CHECK(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "an editor can connect to the instance");
  const std::string hi = wait_for(fd, p, "{\"host\"");
  CHECK(hi.find("NAM Blood test host") != std::string::npos, "the plugin says which DAW it is in");
  const std::string st = wait_for(fd, p, "{\"t\":\"state\"");
  CHECK(st.find(capture) != std::string::npos, "and sends the editor its rig (%.120s)", st.c_str());
  const std::string meters = wait_for(fd, p, "{\"block\"");
  CHECK(!meters.empty(), "and meters");

  // The editor turns the volume to -6 dB.
  const std::string msg = "{\"t\":\"p\",\"id\":1,\"v\":-6.0}\n";
  CHECK(::write(fd, msg.data(), msg.size()) == ssize_t(msg.size()), "the editor sends a change");
  for (int i = 0; i < 100 && !(params->get_value(p, 1, &v) && std::fabs(v + 6.0) < 1e-6); ++i)
  {
    if (callback_requested.exchange(false))
      p->on_main_thread(p);
    usleep(10000);
  }
  CHECK(std::fabs(v + 6.0) < 1e-6, "which plays in the plugin (volume %.1f dB)", v);

  // MIDI from the DAW: the editor asks to learn the volume, a controller moves, and from then on
  // it sets the volume. The mappings are kept in a folder of the test's own.
  {
    const auto* notes = static_cast<const clap_plugin_note_ports_t*>(p->get_extension(p, CLAP_EXT_NOTE_PORTS));
    clap_note_port_info_t info{};
    CHECK(notes && notes->count(p, true) == 1 && notes->get(p, 0, true, &info) && (info.supported_dialects & CLAP_NOTE_DIALECT_MIDI),
          "the plugin takes MIDI in");
    const char* was_home = std::getenv("HOME");
    const std::string home_saved = was_home ? was_home : "";
    const std::string midi_home = dir + "namblood-midi-test-" + std::to_string(getpid());
    setenv("HOME", midi_home.c_str(), 1);
    const std::string learn = "{\"t\":\"ml\",\"target\":1}\n";
    ::write(fd, learn.data(), learn.size());
    for (int i = 0; i < 20; ++i)
    {
      if (callback_requested.exchange(false))
        p->on_main_thread(p);
      usleep(10000);
    }
    MidiEvents mev;
    clap_input_events_t miev{&mev, MidiEvents::size, MidiEvents::get};
    proc.in_events = &miev;
    std::vector<float> sink;
    auto send = [&](std::vector<clap_event_midi_t> evs) {
      mev.evs = std::move(evs);
      p->process(p, &proc);
      mev.evs.clear();
      for (int i = 0; i < 20 && !callback_requested.load(); ++i)
        usleep(5000);
      if (callback_requested.exchange(false))
        p->on_main_thread(p);
    };
    send({midi(0xB0, 21, 64)}); // learned
    send({midi(0xB0, 21, 127)});
    CHECK(params->get_value(p, 1, &v) && v > 11.9, "a learned controller turns the volume up (%.1f dB)", v);
    send({midi(0xB0, 21, 0)});
    CHECK(params->get_value(p, 1, &v) && v < -39.9, "and down (%.1f dB)", v);
    send({midi(0xB1, 21, 127)});
    CHECK(params->get_value(p, 1, &v) && v < -39.9, "on its own channel only");
    send({midi(0xC0, 4, 0)});
    const std::string pc_line = wait_for(fd, p, "{\"t\":\"pc\"");
    CHECK(pc_line.find("\"v\":4") != std::string::npos, "a program change asks the editor for preset 5");
    std::error_code ec;
    CHECK(std::filesystem::exists(midi_home + "/Library/Application Support/NAM Blood/midi.json"), "the mapping is kept");
    std::filesystem::remove_all(midi_home, ec);
    setenv("HOME", home_saved.c_str(), 1);
    proc.in_events = &iev;
    params->get_value(p, 1, &v);
  }

  // The editor replaces the rig: an empty one.
  const std::string empty = "{\"t\":\"state\",\"rig\":{\"format\":\"namblood-preset\",\"name\":\"Empty\",\"blocks\":[]}}\n";
  ::write(fd, empty.data(), empty.size());
  for (int i = 0; i < 50; ++i)
  {
    if (callback_requested.exchange(false))
      p->on_main_thread(p);
    usleep(10000);
  }
  Stream after;
  clap_ostream_t os2{&after, s_write};
  state->save(p, &os2);
  CHECK(after.data.find(capture) == std::string::npos && after.data.find("\"Empty\"") != std::string::npos,
        "a rig from the editor replaces the plugin's");
  std::vector<float> dry;
  run(8, dry);
  bool dry_finite = true;
  for (float x : dry)
    dry_finite = dry_finite && std::isfinite(x);
  CHECK(dry_finite, "and the plugin keeps playing through the swap");

  // The drums, sent by the editor, follow the DAW's transport: silent while it is stopped,
  // a kick on every beat at 120 BPM while it plays.
  const std::string drums =
      "{\"t\":\"d\",\"drums\":{\"format\":\"namblood-groove\",\"name\":\"Test\",\"style\":\"Mine\",\"steps\":16,"
      "\"tempo\":90,\"swing\":50,\"main\":{\"K\":\"X...X...X...X...\"},\"fill\":{},\"level\":0,\"play\":1}}\n";
  CHECK(::write(fd, drums.data(), drums.size()) == ssize_t(drums.size()), "the editor turns the drums on");
  std::fill(inl.begin(), inl.end(), 0.0f);
  std::fill(inr.begin(), inr.end(), 0.0f);
  clap_event_transport_t tr{};
  tr.header = {sizeof(tr), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_TRANSPORT, 0};
  tr.flags = CLAP_TRANSPORT_HAS_TEMPO | CLAP_TRANSPORT_HAS_BEATS_TIMELINE;
  tr.tempo = 120.0;
  proc.transport = &tr;
  std::vector<float> stopped;
  // The kit loads on its own thread the first time the drums are on: wait for it in real time.
  for (int i = 0; i < 300; ++i)
  {
    if (callback_requested.exchange(false))
      p->on_main_thread(p);
    p->process(p, &proc);
    stopped.insert(stopped.end(), outl.begin(), outl.end());
    usleep(10000);
  }
  // (The first half second still carries the dry test's tail through the rate converter.)
  const std::vector<float> still(stopped.begin() + long(rate / 2), stopped.end());
  CHECK(rms(still) < 1e-6, "the drums wait while the DAW is stopped (rms %.6f)", rms(still));
  tr.flags |= CLAP_TRANSPORT_IS_PLAYING;
  std::vector<float> playing;
  double beats = 0;
  const int play_blocks = int(rate * 2 / block);
  for (int b = 0; b < play_blocks; ++b)
  {
    tr.song_pos_beats = clap_beattime(std::llround(beats * double(CLAP_BEATTIME_FACTOR)));
    p->process(p, &proc);
    playing.insert(playing.end(), outl.begin(), outl.end());
    beats += block / rate * 2.0;
  }
  // Hits: 5 ms windows whose peak jumps well above the window 10 ms before.
  const size_t win = size_t(rate * 0.005);
  std::vector<double> peaks;
  for (size_t i = 0; i + win <= playing.size(); i += win)
  {
    double pk = 0;
    for (size_t k = i; k < i + win; ++k)
      pk = std::max(pk, double(std::fabs(playing[k])));
    peaks.push_back(pk);
  }
  std::vector<double> hits;
  double last_hit = -1;
  for (size_t k = 0; k < peaks.size(); ++k)
  {
    const double before = k >= 2 ? peaks[k - 2] : 0.0;
    const double t = double(k * win) / rate;
    if (peaks[k] > 0.1 && peaks[k] > before * 3 && (last_hit < 0 || t - last_hit > 0.3))
    {
      hits.push_back(t);
      last_hit = t;
    }
  }
  const double delay = double(lat) / rate;
  bool on_beat = hits.size() == 4;
  for (size_t i = 0; i < hits.size(); ++i)
    on_beat = on_beat && std::fabs(hits[i] - 0.5 * double(i) - delay) < 0.012;
  CHECK(on_beat, "the drums play on the DAW's beats at its tempo (%zu hits, first %.3f s, last %.3f s)", hits.size(),
        hits.empty() ? -1.0 : hits.front(), hits.empty() ? -1.0 : hits.back());
  tr.flags &= ~CLAP_TRANSPORT_IS_PLAYING;
  proc.transport = nullptr;

  // The tuner, turned on by the editor: the plugin hears the low E, reports its pitch back, and
  // mutes the guitar meanwhile.
  const std::string tune = "{\"t\":\"p\",\"id\":12,\"v\":0}\n{\"t\":\"p\",\"id\":18,\"v\":1}\n{\"t\":\"p\",\"id\":17,\"v\":1}\n";
  CHECK(::write(fd, tune.data(), tune.size()) == ssize_t(tune.size()), "the editor turns the tuner on");
  std::vector<float> tuning;
  double heard = 0.0;
  for (int i = 0; i < 150 && heard <= 0.0; ++i)
  {
    if (callback_requested.exchange(false))
      p->on_main_thread(p);
    run(1, tuning);
    usleep(5000);
    for (std::string l = read_line(fd, 0); !l.empty(); l = read_line(fd, 0))
      if (l.rfind("{\"t\":\"m\"", 0) == 0 || l.find("\"t\":\"m\"") != std::string::npos)
      {
        const auto at = l.find("\"th\":");
        if (at != std::string::npos)
          heard = std::atof(l.c_str() + at + 5);
      }
  }
  const double cents = heard > 0 ? 1200.0 * std::log2(heard / 82.41) : 9999.0;
  CHECK(std::fabs(cents) < 3.0, "the editor sees the low E's pitch (%.3f Hz, %+.2f cents)", heard, cents);
  // (The drums were just stopped: let their last hits ring out first.)
  std::vector<float> ring, muted;
  run(int(rate / block * 4), ring);
  run(int(rate / block / 2), muted);
  CHECK(rms(muted) < 1e-4, "the guitar is muted while tuning (rms %.6f)", rms(muted));

  // Closing the plugin closes the editor's link.
  p->stop_processing(p);
  p->deactivate(p);
  p->destroy(p);
  char c;
  pollfd pf{fd, POLLIN, 0};
  bool closed = false;
  // Meters may still be queued ahead of the close.
  for (int i = 0; i < 100000 && !closed; ++i)
  {
    if (::poll(&pf, 1, 50) <= 0)
      break;
    closed = ::read(fd, &c, 1) == 0;
  }
  CHECK(closed, "removing the plugin closes the editor's link");
  ::close(fd);

  // --hold SECONDS: keep one instance running, like a DAW, for an editor to link to by hand.
  if (argc > 4 && std::strcmp(argv[3], "--hold") == 0)
  {
    const clap_plugin_t* q = factory->create_plugin(factory, &host, "org.namblood.plugin");
    q->init(q);
    Stream again{rig};
    clap_istream_t is2{&again, s_read};
    state->load(q, &is2);
    q->activate(q, rate, 1, block);
    q->start_processing(q);
    std::printf("holding: link %snamblood-%d-1.sock\n", dir.c_str(), int(getpid()));
    std::fflush(stdout);
    std::string last;
    const int seconds = std::atoi(argv[4]);
    for (int i = 0; i < seconds * 100; ++i)
    {
      if (callback_requested.exchange(false))
        q->on_main_thread(q);
      proc.frames_count = block;
      q->process(q, &proc);
      if (i % 50 == 0)
      {
        Stream now;
        clap_ostream_t os3{&now, s_write};
        state->save(q, &os3);
        if (now.data != last)
        {
          double vol = 0;
          params->get_value(q, 1, &vol);
          std::printf("rig: %zu bytes, volume %.1f dB\n", now.data.size(), vol);
          std::fflush(stdout);
          last = now.data;
        }
      }
      usleep(10000);
    }
    q->stop_processing(q);
    q->deactivate(q);
    q->destroy(q);
    std::printf("released\n");
  }
  entry->deinit();
  std::printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
