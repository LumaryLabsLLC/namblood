// A minimal CLAP host that checks the built plugin the way a DAW uses it:
//   make plugin-test CAPTURE=/path/to/capture.nam
// Loads the .clap, plays a guitar-like tone through a rig at 44.1 kHz (so the rate conversion
// runs), moves a parameter as automation, saves and restores the project state, and talks to
// the instance over its link socket as the editor would. Then the instrument: played from MIDI.

#include <clap/clap.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "../native/namb.h"
#include "../native/namb_paths.h"
#include "test_sys.h"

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

std::string read_line(test::Sock fd, int timeout_ms)
{
  std::string line;
  char c;
  while (test::readable(fd, timeout_ms) && test::read(fd, &c, 1) == 1 && c != '\n')
    line.push_back(c);
  return line;
}

// Reads lines until one starts with `prefix`, answering main-thread callbacks meanwhile.
std::string wait_for(test::Sock fd, const clap_plugin_t* p, const char* prefix)
{
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
  while (std::chrono::steady_clock::now() < until)
  {
    if (callback_requested.exchange(false))
      p->on_main_thread(p);
    const std::string l = read_line(fd, 20);
    if (l.rfind(prefix, 0) == 0)
      return l;
  }
  return "";
}

// A while of the host's main thread.
void idle(const clap_plugin_t* p, int ms)
{
  for (int i = 0; i < ms; i += 10)
  {
    if (callback_requested.exchange(false))
      p->on_main_thread(p);
    test::sleep_ms(10);
  }
}

// An instance with stereo buffers, run a block at a time with whatever events are waiting.
struct Player
{
  const clap_plugin_t* p;
  uint32_t block;
  std::vector<float> l, r;
  std::vector<clap_event_note_t> notes;
  std::vector<clap_event_midi_t> midis;
  std::vector<clap_event_param_value_t> params;
  std::vector<const clap_event_header_t*> order;
  const clap_event_transport_t* transport = nullptr;

  Player(const clap_plugin_t* plugin, uint32_t frames)
  : p(plugin)
  , block(frames)
  , l(frames)
  , r(frames)
  {
  }
  static uint32_t size(const clap_input_events_t* e) { return uint32_t(static_cast<Player*>(e->ctx)->order.size()); }
  static const clap_event_header_t* get(const clap_input_events_t* e, uint32_t i) { return static_cast<Player*>(e->ctx)->order[i]; }

  void note(uint16_t type, uint32_t time, int key, double velocity)
  {
    clap_event_note_t n{};
    n.header = {sizeof(n), time, CLAP_CORE_EVENT_SPACE_ID, type, 0};
    n.note_id = -1;
    n.key = int16_t(key);
    n.velocity = velocity;
    notes.push_back(n);
  }
  void param(clap_id id, double value)
  {
    clap_event_param_value_t e{};
    e.header = {sizeof(e), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_PARAM_VALUE, 0};
    e.param_id = id;
    e.value = value;
    params.push_back(e);
  }

  // Left and right added up, `blocks` long.
  std::vector<float> run(int blocks)
  {
    std::vector<float> all;
    for (int b = 0; b < blocks; ++b)
    {
      order.clear();
      for (const auto& e : params)
        order.push_back(&e.header);
      for (const auto& e : notes)
        order.push_back(&e.header);
      for (const auto& e : midis)
        order.push_back(&e.header);
      std::stable_sort(order.begin(), order.end(), [](auto* a, auto* c) { return a->time < c->time; });
      clap_input_events_t ev{this, size, get};
      clap_output_events_t oev{nullptr, out_push};
      float* outs[2] = {l.data(), r.data()};
      clap_audio_buffer_t aout{outs, nullptr, 2, 0, 0};
      clap_process_t proc{};
      proc.frames_count = block;
      proc.audio_outputs = &aout;
      proc.audio_outputs_count = 1;
      proc.in_events = &ev;
      proc.out_events = &oev;
      proc.transport = transport;
      p->process(p, &proc);
      params.clear();
      notes.clear();
      midis.clear();
      for (uint32_t i = 0; i < block; ++i)
        all.push_back(l[i] + r[i]);
      if (callback_requested.exchange(false))
        p->on_main_thread(p);
    }
    return all;
  }
};

// The first sample louder than `level`, or -1.
long first_over(const std::vector<float>& v, double level)
{
  for (size_t i = 0; i < v.size(); ++i)
    if (std::fabs(v[i]) > level)
      return long(i);
  return -1;
}

std::string saved(const clap_plugin_t* p)
{
  Stream s;
  clap_ostream_t os{&s, s_write};
  static_cast<const clap_plugin_state_t*>(p->get_extension(p, CLAP_EXT_STATE))->save(p, &os);
  return s.data;
}

std::string text_of(const clap_plugin_t* p, clap_id id, double v)
{
  char buf[64] = {};
  static_cast<const clap_plugin_params_t*>(p->get_extension(p, CLAP_EXT_PARAMS))->value_to_text(p, id, v, buf, sizeof buf);
  return buf;
}

constexpr clap_id synth_id(int part, int what) { return clap_id(int(NAMB_P_SYNTH) + part * NAMB_SY_STRIDE + what); }

// The synth as a plugin of its own: MIDI in, stereo out. `instance` counts those made so far.
void instrument(const clap_plugin_factory_t* factory, const std::string& sockets, int instance)
{
  std::printf("the instrument\n");
  const auto* desc = factory->get_plugin_descriptor(factory, 1);
  CHECK(desc && std::string(desc->id) == "org.namblood.synth" && std::string(desc->features[0]) == CLAP_PLUGIN_FEATURE_INSTRUMENT,
        "the second plugin is an instrument");
  const clap_plugin_t* p = factory->create_plugin(factory, &host, "org.namblood.synth");
  CHECK(p && p->init(p), "it initializes");
  auto* ports = static_cast<const clap_plugin_audio_ports_t*>(p->get_extension(p, CLAP_EXT_AUDIO_PORTS));
  auto* notes = static_cast<const clap_plugin_note_ports_t*>(p->get_extension(p, CLAP_EXT_NOTE_PORTS));
  auto* params = static_cast<const clap_plugin_params_t*>(p->get_extension(p, CLAP_EXT_PARAMS));
  auto* latency = static_cast<const clap_plugin_latency_t*>(p->get_extension(p, CLAP_EXT_LATENCY));
  CHECK(ports->count(p, true) == 0 && ports->count(p, false) == 1 && notes->count(p, true) == 1, "no audio in, stereo out, notes in");
  clap_param_info_t info{};
  CHECK(params->count(p) == 50 && params->get_info(p, 0, &info) && info.id == synth_id(0, NAMB_SY_PLAY), "its parameters start with the synth's (%u)",
        params->count(p));

  for (const double rate : {48000.0, 44100.0, 96000.0})
  {
    const uint32_t block = 512;
    const auto blocks = [&](double secs) { return int(rate * secs / block); };
    p->activate(p, rate, 1, block);
    p->start_processing(p);
    const double delay = latency->get(p);
    Player play(p, block);
    // At once and dry, to see where a note starts and ends.
    for (const int what : {NAMB_SY_ATTACK, NAMB_SY_CHORUS, NAMB_SY_DELAY, NAMB_SY_REVERB})
      play.param(synth_id(0, what), 0.0);
    play.param(synth_id(0, NAMB_SY_RELEASE), 0.3);
    CHECK(rms(play.run(blocks(0.3))) < 1e-5, "silent until a note comes (%.0f Hz)", rate);
    play.note(CLAP_EVENT_NOTE_ON, 301, 57, 0.9);
    const auto on = play.run(blocks(0.5));
    const long at = first_over(on, 1e-4);
    // (The rate conversion works in small pieces: half a millisecond either way.)
    CHECK(at >= 301 + long(delay) - long(rate * 0.0005) && at < 301 + long(delay) + long(rate * 0.004), "a note sounds where it falls in the block (sample %ld, asked for 301 with %.0f of latency)",
          at, delay);
    CHECK(rms(on) > 1e-3, "and is heard (rms %.4f)", rms(on));
    play.note(CLAP_EVENT_NOTE_OFF, 100, 57, 0);
    play.run(blocks(2));
    double quiet = rms(play.run(blocks(0.5)));
    CHECK(quiet < 1e-4, "letting go ends it (rms %.6f)", quiet);
    play.midis.push_back(midi(0x90, 60, 100));
    CHECK(rms(play.run(blocks(0.5))) > 1e-3, "MIDI notes play it too");
    play.midis.push_back(midi(0xB0, 123, 0));
    play.run(blocks(2));
    CHECK(rms(play.run(blocks(0.3))) < 1e-4, "until all notes off");
    play.note(CLAP_EVENT_NOTE_ON, 0, 60, 0.8);
    CHECK(rms(play.run(blocks(0.3))) > 1e-3, "another note");
    play.note(CLAP_EVENT_NOTE_CHOKE, 0, -1, 0);
    play.run(blocks(2));
    CHECK(rms(play.run(blocks(0.3))) < 1e-4, "ends when the host chokes everything");
    // Many notes a few samples apart, in blocks of an odd size.
    Player odd(p, 97);
    for (int k = 0; k < 40; ++k)
    {
      for (int i = 0; i < 12; ++i)
        odd.note(i % 2 ? CLAP_EVENT_NOTE_OFF : CLAP_EVENT_NOTE_ON, uint32_t(i * 8), 48 + i / 2, 0.7);
      odd.run(1);
    }
    const auto rest = odd.run(int(rate * 2 / 97));
    bool finite = true;
    for (float x : rest)
      finite = finite && std::isfinite(x);
    CHECK(finite && std::fabs(rest.back()) < 1e-4, "a flurry of notes ends cleanly");
    p->stop_processing(p);
    p->deactivate(p);
  }

  // Automation, in the DAW's terms, and what it reads like.
  {
    const clap_id cutoff = synth_id(0, NAMB_SY_CUTOFF), volume2 = synth_id(1, NAMB_SY_VOLUME), release = synth_id(0, NAMB_SY_RELEASE);
    p->activate(p, 48000, 1, 512);
    Player play(p, 512);
    double v = 0, back = 0;
    play.param(cutoff, 0.25);
    play.param(volume2, -12.0);
    play.run(1);
    CHECK(params->get_value(p, cutoff, &v) && std::fabs(v - 0.25) < 1e-9, "automation moves the cutoff");
    CHECK(params->get_value(p, volume2, &v) && std::fabs(v + 12.0) < 1e-9, "and the second part's volume");
    CHECK(text_of(p, cutoff, 0.0) == "40 Hz" && text_of(p, cutoff, 1.0) == "18.0 kHz", "a cutoff reads %s to %s", text_of(p, cutoff, 0.0).c_str(),
          text_of(p, cutoff, 1.0).c_str());
    CHECK(params->text_to_value(p, cutoff, "1.2 kHz", &back) && text_of(p, cutoff, back) == "1.20 kHz", "1.2 kHz is read and written");
    CHECK(params->text_to_value(p, release, "350 ms", &back) && text_of(p, release, back) == "350 ms", "so is 350 ms");
    CHECK(text_of(p, synth_id(0, NAMB_SY_LEVEL), -6.0) == "-6.0 dB", "and -6.0 dB");
    CHECK(params->text_to_value(p, synth_id(0, NAMB_SY_PAN), "30 L", &back) && std::fabs(back + 0.3) < 1e-9, "and a pan");
    std::string bad;
    for (uint32_t i = 0; i < params->count(p); ++i)
    {
      params->get_info(p, i, &info);
      const double some = info.flags & CLAP_PARAM_IS_STEPPED ? info.max_value : info.min_value + 0.37 * (info.max_value - info.min_value);
      const std::string text = text_of(p, info.id, some);
      if (info.default_value < info.min_value || info.default_value > info.max_value || !params->text_to_value(p, info.id, text.c_str(), &back) ||
          text_of(p, info.id, back) != text)
        bad += std::string(" ") + info.name + " (" + text + ")";
    }
    CHECK(bad.empty(), "every value's text reads back%s", bad.c_str());
    p->deactivate(p);
  }

  // A project, restored into another instance: also one that says no MIDI.
  {
    std::string rig = saved(p);
    const clap_plugin_t* q = factory->create_plugin(factory, &host, "org.namblood.synth");
    q->init(q);
    Stream in{rig};
    clap_istream_t is{&in, s_read};
    auto* state = static_cast<const clap_plugin_state_t*>(q->get_extension(q, CLAP_EXT_STATE));
    double v = 0;
    CHECK(state->load(q, &is) && params->get_value(q, synth_id(1, NAMB_SY_VOLUME), &v) && std::fabs(v + 12.0) < 1e-6, "a project brings its settings back");
    CHECK(saved(q) == rig, "and saves the same again");
    q->destroy(q);
  }

  // The editor's side.
  {
    p->activate(p, 48000, 1, 512);
    Player play(p, 512);
    bool ok = false;
    const test::Sock fd = test::link(sockets + "namblood-" + std::to_string(test::pid()) + "-" + std::to_string(instance) + ".sock", ok);
    CHECK(ok, "an editor links to it");
    const std::string hi = wait_for(fd, p, "{\"host\"");
    CHECK(hi.find("\"synth\":1") != std::string::npos, "and is told it is the synth (%s)", hi.c_str());
    wait_for(fd, p, "{\"t\":\"state\"");
    const std::string meters = wait_for(fd, p, "{\"block\"");
    const size_t sm = meters.find("\"sm\":[");
    CHECK(sm != std::string::npos && std::count(meters.begin() + long(sm), meters.begin() + long(meters.find(']', sm)), ',') == 4 * NAMB_SY_PARTS - 1,
          "with meters for its three parts");
    play.run(100);
    test::write(fd, "{\"t\":\"sk\",\"n\":64,\"v\":100,\"part\":0}\n");
    idle(p, 200);
    CHECK(rms(play.run(30)) > 1e-3, "a key pressed in the editor plays");
    test::write(fd, "{\"t\":\"sk\",\"n\":64,\"v\":0,\"part\":0}\n");
    idle(p, 200);
    play.run(200);
    CHECK(rms(play.run(30)) < 1e-4, "until it is let go");
    // Played into the loop while the DAW plays: the editor gets the new loop.
    clap_event_transport_t tr{};
    tr.header = {sizeof(tr), 0, CLAP_CORE_EVENT_SPACE_ID, CLAP_EVENT_TRANSPORT, 0};
    tr.flags = CLAP_TRANSPORT_HAS_TEMPO | CLAP_TRANSPORT_HAS_BEATS_TIMELINE | CLAP_TRANSPORT_IS_PLAYING;
    tr.tempo = 120.0;
    play.transport = &tr;
    play.param(synth_id(0, NAMB_SY_PLAY), 1.0);
    test::write(fd, "{\"id\":" + std::to_string(synth_id(0, NAMB_SY_RECORD)) + ",\"t\":\"p\",\"v\":1}\n");
    idle(p, 200);
    for (int b = 0; b < 200; ++b)
    {
      tr.song_pos_beats = clap_beattime(std::llround(b * 512 / 48000.0 * 2.0 * double(CLAP_BEATTIME_FACTOR)));
      if (b == 40)
        play.note(CLAP_EVENT_NOTE_ON, 0, 60, 0.8);
      if (b == 70)
        play.note(CLAP_EVENT_NOTE_OFF, 0, 60, 0.0);
      play.run(1);
    }
    const std::string sy = wait_for(fd, p, "{\"t\":\"sy\"");
    CHECK(!sy.empty(), "what is played with recording on reaches the editor as a loop (%.80s)", sy.c_str());
    test::close(fd);
    p->deactivate(p);
  }
  p->destroy(p);
}
} // namespace

int main(int argc, char** argv)
{
  if (argc < 3)
  {
    std::fprintf(stderr, "usage: test_host <NAM Blood.clap> <capture.nam>\n");
    return 2;
  }
  const std::vector<std::string> args = test::args(argc, argv);
  const std::string bundle = args[1];
  std::string capture = args[2];
  const bool hold = argc > 4 && std::strcmp(argv[3], "--hold") == 0;
  const std::string sockets = test::temp();
  std::unique_ptr<test::OwnHome> home;
  if (!hold)
  {
    home = std::make_unique<test::OwnHome>("namblood-host-test");
    capture = home->copy(capture);
  }
  // On macOS a plugin is a folder.
  const std::string bin = std::filesystem::is_directory(namb_paths::to_path(bundle)) ? bundle + "/Contents/MacOS/NAM Blood" : bundle;
  void* lib = test::load(bin);
  if (!lib)
  {
    std::printf("could not load %s: %s\n", bin.c_str(), test::load_error().c_str());
    return 1;
  }
  auto* entry = static_cast<const clap_plugin_entry_t*>(test::symbol(lib, "clap_entry"));
  CHECK(entry && entry->init(bundle.c_str()), "the bundle exports a CLAP entry");
  auto* factory = static_cast<const clap_plugin_factory_t*>(entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
  CHECK(factory && factory->get_plugin_count(factory) == 2, "two plugins in the factory");
  const clap_plugin_t* p = factory->create_plugin(factory, &host, "org.namblood.plugin");
  CHECK(p && p->init(p), "the plugin initializes");

  auto* params = static_cast<const clap_plugin_params_t*>(p->get_extension(p, CLAP_EXT_PARAMS));
  auto* state = static_cast<const clap_plugin_state_t*>(p->get_extension(p, CLAP_EXT_STATE));
  auto* latency = static_cast<const clap_plugin_latency_t*>(p->get_extension(p, CLAP_EXT_LATENCY));
  auto* gui = static_cast<const clap_plugin_gui_t*>(p->get_extension(p, CLAP_EXT_GUI));
  CHECK(params && state && latency && gui, "params, state, latency and gui are offered");
  CHECK(params->count(p) == 52, "52 automatable parameters (%u)", params->count(p));
  {
    // Projects from before the synth's came find the first eight where they were.
    const clap_id first[] = {NAMB_P_INPUT_DB, NAMB_P_GATE_DB, NAMB_P_TONE_ON, NAMB_P_BASS, NAMB_P_MID, NAMB_P_TREBLE, NAMB_P_OUTPUT_DB, NAMB_P_BYPASS};
    bool same = true;
    clap_param_info_t info{};
    for (uint32_t i = 0; i < 8; ++i)
      same = same && params->get_info(p, i, &info) && info.id == first[i];
    CHECK(same, "the first eight in their old places");
  }

  // A rig with one capture, as a DAW project would restore it.
  std::string shown = capture; // as JSON writes it
  for (size_t at = 0; (at = shown.find('\\', at)) != std::string::npos; at += 2)
    shown.insert(at, 1, '\\');
  std::string rig = std::string("{\"format\":\"namblood-preset\",\"name\":\"Test rig\",\"blocks\":[{\"file\":\"") + shown +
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
  CHECK(state->save(p, &os) && out_state.data.find(shown) != std::string::npos, "the saved state holds the capture");
  CHECK(out_state.data.find("Test rig") != std::string::npos, "and the rig's name");

  // The editor's side of the link.
  bool linked = false;
  const test::Sock fd = test::link(sockets + "namblood-" + std::to_string(test::pid()) + "-0.sock", linked);
  CHECK(linked, "an editor can connect to the instance");
  const std::string hi = wait_for(fd, p, "{\"host\"");
  CHECK(hi.find("NAM Blood test host") != std::string::npos, "the plugin says which DAW it is in");
  const std::string st = wait_for(fd, p, "{\"t\":\"state\"");
  CHECK(st.find(shown) != std::string::npos, "and sends the editor its rig (%.120s)", st.c_str());
  const std::string meters = wait_for(fd, p, "{\"block\"");
  CHECK(!meters.empty(), "and meters");

  // The editor turns the volume to -6 dB.
  const std::string msg = "{\"t\":\"p\",\"id\":1,\"v\":-6.0}\n";
  CHECK(test::write(fd, msg), "the editor sends a change");
  for (int i = 0; i < 100 && !(params->get_value(p, 1, &v) && std::fabs(v + 6.0) < 1e-6); ++i)
  {
    if (callback_requested.exchange(false))
      p->on_main_thread(p);
    test::sleep_ms(10);
  }
  CHECK(std::fabs(v + 6.0) < 1e-6, "which plays in the plugin (volume %.1f dB)", v);

  // MIDI from the DAW: the editor asks to learn the volume, a controller moves, and from then on
  // it sets the volume. The mappings are kept in a folder of the test's own.
  {
    const auto* notes = static_cast<const clap_plugin_note_ports_t*>(p->get_extension(p, CLAP_EXT_NOTE_PORTS));
    clap_note_port_info_t info{};
    CHECK(notes && notes->count(p, true) == 1 && notes->get(p, 0, true, &info) && (info.supported_dialects & CLAP_NOTE_DIALECT_MIDI),
          "the plugin takes MIDI in");
    const std::string learn = "{\"t\":\"ml\",\"target\":1}\n";
    test::write(fd, learn);
    for (int i = 0; i < 20; ++i)
    {
      if (callback_requested.exchange(false))
        p->on_main_thread(p);
      test::sleep_ms(10);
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
        test::sleep_ms(5);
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
    CHECK(std::filesystem::exists(namb_paths::to_path(namb_paths::config() + "/midi.json")), "the mapping is kept");
    proc.in_events = &iev;
    params->get_value(p, 1, &v);
  }

  // The editor replaces the rig: an empty one.
  const std::string empty = "{\"t\":\"state\",\"rig\":{\"format\":\"namblood-preset\",\"name\":\"Empty\",\"blocks\":[]}}\n";
  test::write(fd, empty);
  for (int i = 0; i < 50; ++i)
  {
    if (callback_requested.exchange(false))
      p->on_main_thread(p);
    test::sleep_ms(10);
  }
  Stream after;
  clap_ostream_t os2{&after, s_write};
  state->save(p, &os2);
  CHECK(after.data.find(shown) == std::string::npos && after.data.find("\"Empty\"") != std::string::npos,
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
  CHECK(test::write(fd, drums), "the editor turns the drums on");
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
    test::sleep_ms(10);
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
  CHECK(test::write(fd, tune), "the editor turns the tuner on");
  std::vector<float> tuning;
  double heard = 0.0;
  for (int i = 0; i < 150 && heard <= 0.0; ++i)
  {
    if (callback_requested.exchange(false))
      p->on_main_thread(p);
    run(1, tuning);
    test::sleep_ms(5);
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
  bool closed = false;
  // Meters may still be queued ahead of the close.
  for (int i = 0; i < 100000 && !closed && test::readable(fd, 50); ++i)
    closed = test::read(fd, &c, 1) <= 0;
  CHECK(closed, "removing the plugin closes the editor's link");
  test::close(fd);

  if (!hold)
    instrument(factory, sockets, 1);

  // --hold SECONDS [synth]: keep one instance running, like a DAW, for an editor to link to by hand.
  if (hold)
  {
    const bool synth = argc > 5 && std::strcmp(argv[5], "synth") == 0;
    const clap_plugin_t* q = factory->create_plugin(factory, &host, synth ? "org.namblood.synth" : "org.namblood.plugin");
    q->init(q);
    Stream again{rig};
    clap_istream_t is2{&again, s_read};
    if (!synth) // (the synth starts as a DAW adds it, so that all there is to hear is what is played)
      state->load(q, &is2);
    q->activate(q, rate, 1, block);
    q->start_processing(q);
    std::printf("holding: link %snamblood-%d-1.sock\n", sockets.c_str(), test::pid());
    std::fflush(stdout);
    std::string last;
    const int seconds = std::atoi(argv[4]);
    float loudest = 0.0f;
    int quiet = 0;
    bool sounding = false;
    // As a sound card would ask for them: by the clock, since a short sleep is long on Windows.
    const auto t0 = std::chrono::steady_clock::now();
    const auto passed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    for (int i = 0; passed() < seconds; ++i)
    {
      if (callback_requested.exchange(false))
        q->on_main_thread(q);
      proc.frames_count = block;
      q->process(q, &proc);
      // When it starts and stops sounding, for whoever plays it from the editor.
      float peak = 0.0f;
      for (uint32_t k = 0; k < block; ++k)
        peak = std::max({peak, std::fabs(outl[k]), std::fabs(outr[k])});
      loudest = std::max(loudest, peak);
      quiet = peak < 0.0005f ? quiet + 1 : 0;
      if (peak >= 0.0005f && !sounding)
      {
        std::printf("%.2f s: sound\n", passed());
        std::fflush(stdout);
        sounding = true;
        loudest = peak;
      }
      else if (sounding && quiet == 10)
      {
        std::printf("%.2f s: silence (it reached %.3f)\n", passed() - 9 * block / rate, double(loudest));
        std::fflush(stdout);
        sounding = false;
      }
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
      while (passed() < (i + 1) * block / rate)
        test::sleep_ms(1);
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
