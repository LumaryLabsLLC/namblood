// NAM Blood as a plugin: CLAP here, VST3 and AU through clap-wrapper. Two of them, on the same
// engine: the effect, and the synth alone as an instrument.
//
// Each instance owns a NAM Blood engine and runs it on the host's audio thread. The full editor
// is the NAM Blood app, opened from the plugin's window and linked to this instance over a local
// socket (native/namb_link.cpp): what you change there plays here, and the rig is saved in the
// DAW project as the same JSON a NAM Blood preset holds.

#include "nam_blood_clap.h"
#ifndef __APPLE__
#include "plugin_gui.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <clap/clap.h>
#ifdef __APPLE__
#include <clapwrapper/auv2.h>
#endif

#include "../native/namb.h"

namespace
{

// The engine calls that name no instance act on the one set last, for the whole process. A DAW
// calls the plugin from one main thread, but clap-wrapper's VST3 on Linux also has a thread that
// stands in for it, so they take turns.
std::recursive_mutex main_mu;

enum class Unit
{
  Plain,
  OnOff,
  Db,
  Gate, // dB, off at the bottom
  Hz,
  Seconds,
  Percent,
  Swing, // percent either way
  Pan,
};

struct ParamInfo
{
  clap_id id = 0;
  std::string name;
  std::string module;
  double min = 0, max = 1, def = 0; // in the engine's unit
  Unit unit = Unit::Plain;
  // Frequencies and times are heard in ratios: the DAW gets those as 0..1, evenly spread.
  bool ratio = false;

  bool stepped() const { return unit == Unit::OnOff; }
  double to_host(double v) const { return ratio ? std::log(std::clamp(v, min, max) / min) / std::log(max / min) : v; }
  double to_engine(double v) const
  {
    if (ratio)
      return min * std::pow(max / min, std::clamp(v, 0.0, 1.0));
    return std::clamp(v, min, max);
  }
};

// The ids are the engine's parameter ids. A DAW project knows a parameter by its id, and some DAWs
// by its place: new ones go at the end.
std::vector<ParamInfo> master_params()
{
  return {
      {NAMB_P_INPUT_DB, "Input", "Input", -24.0, 24.0, 0.0, Unit::Db},
      {NAMB_P_GATE_DB, "Gate", "Input", -100.0, -20.0, -100.0, Unit::Gate},
      {NAMB_P_TONE_ON, "EQ", "EQ", 0.0, 1.0, 1.0, Unit::OnOff},
      {NAMB_P_BASS, "Bass", "EQ", 0.0, 10.0, 5.0},
      {NAMB_P_MID, "Middle", "EQ", 0.0, 10.0, 5.0},
      {NAMB_P_TREBLE, "Treble", "EQ", 0.0, 10.0, 5.0},
      {NAMB_P_OUTPUT_DB, "Volume", "Output", -40.0, 12.0, 0.0, Unit::Db},
      {NAMB_P_BYPASS, "Bypass", "Output", 0.0, 1.0, 0.0, Unit::OnOff},
  };
}

std::vector<ParamInfo> synth_params()
{
  const int base = NAMB_P_SYNTH;
  std::vector<ParamInfo> list = {
      {clap_id(base + NAMB_SY_PLAY), "Synth play", "Synth", 0.0, 1.0, 0.0, Unit::OnOff},
      {clap_id(base + NAMB_SY_LEVEL), "Synth level", "Synth", -40.0, 6.0, -6.0, Unit::Db},
  };
  for (int part = 0; part < NAMB_SY_PARTS; ++part)
  {
    const std::string name = "Part " + std::to_string(part + 1);
    auto add = [&](int id, const char* what, double min, double max, double def, Unit unit, bool ratio = false) {
      list.push_back({clap_id(base + part * NAMB_SY_STRIDE + id), name + " " + what, "Synth/" + name, min, max, def, unit, ratio});
    };
    add(NAMB_SY_ON, "on", 0.0, 1.0, part == 0 ? 1.0 : 0.0, Unit::OnOff);
    add(NAMB_SY_VOLUME, "volume", -40.0, 6.0, 0.0, Unit::Db);
    add(NAMB_SY_PAN, "pan", -1.0, 1.0, 0.0, Unit::Pan);
    add(NAMB_SY_CUTOFF, "cutoff", 40.0, 18000.0, 4000.0, Unit::Hz, true);
    add(NAMB_SY_RESO, "resonance", 0.0, 1.0, 0.1, Unit::Percent);
    add(NAMB_SY_SWEEP, "filter sweep", -1.0, 1.0, 0.0, Unit::Swing);
    add(NAMB_SY_ATTACK, "attack", 0.001, 3.0, 0.005, Unit::Seconds, true);
    add(NAMB_SY_DECAY, "decay", 0.02, 4.0, 0.4, Unit::Seconds, true);
    add(NAMB_SY_SUSTAIN, "sustain", 0.0, 1.0, 0.7, Unit::Percent);
    add(NAMB_SY_RELEASE, "release", 0.01, 5.0, 0.2, Unit::Seconds, true);
    add(NAMB_SY_DRIVE, "drive", 0.0, 1.0, 0.0, Unit::Percent);
    add(NAMB_SY_CHORUS, "chorus", 0.0, 1.0, 0.0, Unit::Percent);
    add(NAMB_SY_DELAY, "delay", 0.0, 1.0, 0.0, Unit::Percent);
    add(NAMB_SY_REVERB, "reverb", 0.0, 1.0, 0.0, Unit::Percent);
  }
  return list;
}

// What one of the two plugins offers. The instrument leads with the synth, and leaves out what
// only a guitar needs; the rest still shapes a synth sent through the rig.
struct ParamList
{
  std::vector<ParamInfo> all;
  std::array<int, NAMB_P_COUNT> at{}; // by id, or -1

  explicit ParamList(bool synth)
  {
    all = synth ? synth_params() : master_params();
    for (ParamInfo& p : synth ? master_params() : synth_params())
      if (!synth || (p.id != NAMB_P_GATE_DB && p.id != NAMB_P_BYPASS))
        all.push_back(std::move(p));
    at.fill(-1);
    for (size_t i = 0; i < all.size(); ++i)
      at[all[i].id] = int(i);
  }
  const ParamInfo* find(clap_id id) const { return id < at.size() && at[id] >= 0 ? &all[size_t(at[id])] : nullptr; }
};

const ParamList& param_list(bool synth)
{
  static const ParamList effect(false), instrument(true);
  return synth ? instrument : effect;
}

const char* kFeatures[] = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CLAP_PLUGIN_FEATURE_DISTORTION, CLAP_PLUGIN_FEATURE_STEREO, nullptr};

const char* kSynthFeatures[] = {CLAP_PLUGIN_FEATURE_INSTRUMENT, CLAP_PLUGIN_FEATURE_SYNTHESIZER, CLAP_PLUGIN_FEATURE_STEREO, nullptr};

const clap_plugin_descriptor_t kDescriptor = {
    CLAP_VERSION_INIT,
    "org.namblood.plugin",
    "NAM Blood",
    "NAM Blood",
    "https://github.com/LumaryLabsLLC/namblood",
    "",
    "",
    "0.1.2",
    "Neural Amp Modeler captures in a Quad Cortex-style grid",
    kFeatures,
};

const clap_plugin_descriptor_t kSynthDescriptor = {
    CLAP_VERSION_INIT,
    "org.namblood.synth",
    "NAM Blood Synth",
    "NAM Blood",
    "https://github.com/LumaryLabsLLC/namblood",
    "",
    "",
    "0.1.2",
    "NAM Blood's synth: three parts, loops and effects, played from MIDI",
    kSynthFeatures,
};

struct Plugin
{
  clap_plugin_t plugin{};
  const clap_host_t* host = nullptr;
  const clap_host_params_t* host_params = nullptr;
  const clap_host_state_t* host_state = nullptr;
  const clap_host_latency_t* host_latency = nullptr;
  void* engine = nullptr;
  void* link = nullptr;
  void* gui = nullptr;
  bool synth = false; // the instrument
  const ParamList* params = nullptr;
  double rate = 48000.0;
#ifdef __linux__
  // An X11 window is served from the host's loop: its connection, and a timer.
  const clap_host_timer_support_t* host_timer = nullptr;
  const clap_host_posix_fd_support_t* host_fd = nullptr;
  clap_id timer = CLAP_INVALID_ID;
  int gui_fd = -1;
#endif
  // Automation the audio thread saw, for the editor (sent from the main thread).
  std::atomic<double> automated[NAMB_P_COUNT];
  std::atomic<bool> automated_dirty[NAMB_P_COUNT];
  std::atomic<bool> any_automated{false};
  std::atomic<bool> midi_waiting{false};
  int32_t latency = 0;
  bool active = false;
  std::vector<float> in_copy; // sized on activate: the input of a host that processes in place, or silence
};

Plugin* self(const clap_plugin_t* p) { return static_cast<Plugin*>(p->plugin_data); }

// The engine call that follow act on this instance (main thread).
void use(Plugin* pl) { namb_instance_use(pl->engine); }

void keep_live_input(Plugin* pl)
{
  // The DAW feeds the plugin: no DI loop, and the guitar on the first channel.
  namb_instance_set_param(pl->engine, NAMB_P_SOURCE, 0.0);
  namb_instance_set_param(pl->engine, NAMB_P_IN_CHANNEL, 0.0);
}

void wake_main(void* ctx)
{
  auto* pl = static_cast<Plugin*>(ctx);
  pl->host->request_callback(pl->host);
}

void apply_event(Plugin* pl, const clap_event_header_t* ev)
{
  if (ev->space_id != CLAP_CORE_EVENT_SPACE_ID)
    return;
  // MIDI, for the mappings: the main thread acts on it.
  if (ev->type == CLAP_EVENT_MIDI)
  {
    const auto* m = reinterpret_cast<const clap_event_midi_t*>(ev);
    namb_instance_midi(pl->engine, m->data[0], m->data[1], m->data[2]);
    pl->midi_waiting.store(true);
    return;
  }
  if (ev->type == CLAP_EVENT_NOTE_ON || ev->type == CLAP_EVENT_NOTE_OFF || ev->type == CLAP_EVENT_NOTE_CHOKE)
  {
    const auto* nt = reinterpret_cast<const clap_event_note_t*>(ev);
    const bool on = ev->type == CLAP_EVENT_NOTE_ON;
    const int ch = nt->channel >= 0 ? nt->channel & 15 : 0;
    if (nt->key > 127 || (nt->key < 0 && on))
      return;
    if (nt->key < 0) // every note: MIDI's all notes off
      namb_instance_midi(pl->engine, 0xB0 | ch, 123, 0);
    else
      namb_instance_midi(pl->engine, (on ? 0x90 : 0x80) | ch, nt->key, on ? std::clamp(int(std::lround(nt->velocity * 127.0)), 1, 127) : 0);
    pl->midi_waiting.store(true);
    return;
  }
  if (ev->type != CLAP_EVENT_PARAM_VALUE)
    return;
  const auto* pv = reinterpret_cast<const clap_event_param_value_t*>(ev);
  const ParamInfo* info = pl->params->find(pv->param_id);
  if (info == nullptr)
    return;
  const double v = info->to_engine(pv->value);
  namb_instance_set_param(pl->engine, int32_t(pv->param_id), v);
  pl->automated[pv->param_id].store(v);
  pl->automated_dirty[pv->param_id].store(true);
  pl->any_automated.store(true);
}

// The main thread has something to pass on.
void ask_main(Plugin* pl)
{
  if (pl->any_automated.load() || pl->midi_waiting.load())
    pl->host->request_callback(pl->host);
}

// ---------------------------------------------------------------------------
// Plugin

void gui_destroy(const clap_plugin_t* p);

bool p_init(const clap_plugin_t* p)
{
  auto* pl = self(p);
  std::lock_guard<std::recursive_mutex> lock(main_mu);
  void* was = namb_instance_current();
  pl->engine = namb_instance_new();
  // The instrument answers to MIDI as it comes. A project loaded into it says for itself.
  if (pl->synth)
    namb_instance_set_param(pl->engine, int(NAMB_P_SYNTH) + NAMB_SY_KEYS, 1.0);
  namb_history_reset();
  keep_live_input(pl);
  namb_instance_use(was);
  for (auto& a : pl->automated)
    a.store(0.0);
  for (auto& d : pl->automated_dirty)
    d.store(false);
  pl->host_params = static_cast<const clap_host_params_t*>(pl->host->get_extension(pl->host, CLAP_EXT_PARAMS));
  pl->host_state = static_cast<const clap_host_state_t*>(pl->host->get_extension(pl->host, CLAP_EXT_STATE));
  pl->host_latency = static_cast<const clap_host_latency_t*>(pl->host->get_extension(pl->host, CLAP_EXT_LATENCY));
#ifdef __linux__
  pl->host_timer = static_cast<const clap_host_timer_support_t*>(pl->host->get_extension(pl->host, CLAP_EXT_TIMER_SUPPORT));
  pl->host_fd = static_cast<const clap_host_posix_fd_support_t*>(pl->host->get_extension(pl->host, CLAP_EXT_POSIX_FD_SUPPORT));
#endif
  pl->link = namb_link_serve(pl->engine, wake_main, pl, pl->host->name);
  if (pl->synth)
    namb_link_set_synth(pl->link);
  return pl->engine != nullptr;
}

void p_destroy(const clap_plugin_t* p)
{
  auto* pl = self(p);
  if (pl->gui)
    gui_destroy(p);
#ifndef __APPLE__
  namb_gui::forget(pl);
#endif
  std::lock_guard<std::recursive_mutex> lock(main_mu);
  namb_link_close(pl->link); // the editor closes with the plugin
  if (pl->engine)
  {
    namb_host_stop(pl->engine);
    if (namb_instance_current() == pl->engine)
      namb_instance_use(nullptr);
    namb_instance_free(pl->engine);
  }
  delete pl;
}

bool p_activate(const clap_plugin_t* p, double rate, uint32_t, uint32_t max_frames)
{
  auto* pl = self(p);
  if (namb_host_start(pl->engine, rate, int32_t(max_frames)) != 0)
    return false;
  pl->active = true;
  pl->rate = rate;
  pl->in_copy.assign(size_t(std::max<uint32_t>(max_frames, 16)), 0.0f);
  const int32_t lat = namb_host_latency(pl->engine);
  if (lat != pl->latency)
  {
    pl->latency = lat;
    if (pl->host_latency)
      pl->host_latency->changed(pl->host);
  }
  return true;
}

void p_deactivate(const clap_plugin_t* p)
{
  auto* pl = self(p);
  namb_host_stop(pl->engine);
  pl->active = false;
}

bool p_start_processing(const clap_plugin_t*) { return true; }
void p_stop_processing(const clap_plugin_t*) {}
void p_reset(const clap_plugin_t* p)
{
  // A note held when the host lets go of the plugin would sound on after it.
  if (self(p)->synth)
    namb_instance_midi(self(p)->engine, 0xB0, 123, 0);
  namb_host_reset(self(p)->engine);
}

// Notes are played by the engine from the start of what it renders next, so a block is cut where
// they fall. Pieces are no shorter than this.
constexpr uint32_t kMinPiece = 16;

bool cuts_block(const clap_event_header_t* ev)
{
  return ev->space_id == CLAP_CORE_EVENT_SPACE_ID && (ev->type == CLAP_EVENT_MIDI || ev->type == CLAP_EVENT_NOTE_ON ||
                                                      ev->type == CLAP_EVENT_NOTE_OFF || ev->type == CLAP_EVENT_NOTE_CHOKE);
}

clap_process_status p_process(const clap_plugin_t* p, const clap_process_t* proc)
{
  auto* pl = self(p);
  const uint32_t n = proc->frames_count;
  const clap_input_events_t* events = proc->in_events;
  const uint32_t count = events ? events->size(events) : 0;
  if (proc->audio_outputs_count < 1 || proc->audio_outputs[0].channel_count < 1)
  {
    for (uint32_t i = 0; i < count; ++i)
      apply_event(pl, events->get(events, i));
    ask_main(pl);
    return CLAP_PROCESS_CONTINUE;
  }
  const clap_audio_buffer_t& out = proc->audio_outputs[0];
  float* ol = out.data32[0];
  float* orr = out.channel_count > 1 ? out.data32[1] : nullptr;
  const float* in = nullptr;
  if (pl->synth)
  {
    // Nothing plays into the instrument.
    if (n <= pl->in_copy.size())
      in = pl->in_copy.data();
  }
  else if (proc->audio_inputs_count > 0 && proc->audio_inputs[0].channel_count > 0)
    in = proc->audio_inputs[0].data32[0];
  // The output is written as the input is read: copy the input when the host shares buffers.
  if (in != nullptr && (in == ol || in == orr) && n <= pl->in_copy.size())
  {
    std::memcpy(pl->in_copy.data(), in, n * sizeof(float));
    in = pl->in_copy.data();
  }
  // The drums and the synth follow the DAW: its tempo, and its position while it plays.
  const clap_event_transport_t* t = proc->transport;
  const bool playing = t && (t->flags & CLAP_TRANSPORT_IS_PLAYING) != 0;
  const double beats = t && (t->flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE) ? double(t->song_pos_beats) / double(CLAP_BEATTIME_FACTOR) : 0.0;
  const double bpm = t && (t->flags & CLAP_TRANSPORT_HAS_TEMPO) ? t->tempo : 0.0;
  auto render = [&](uint32_t from, uint32_t to) {
    if (to <= from)
      return;
    if (t)
      namb_host_transport(pl->engine, playing ? 1 : 0, playing ? beats + from * bpm / (60.0 * pl->rate) : beats, bpm);
    else
      namb_host_transport(pl->engine, -1, 0.0, 0.0);
    namb_host_process(pl->engine, in ? in + from : nullptr, ol + from, orr ? orr + from : nullptr, int32_t(to - from));
  };
  uint32_t at = 0;
  for (uint32_t i = 0; i < count; ++i)
  {
    const clap_event_header_t* ev = events->get(events, i);
    const uint32_t time = std::min(ev->time, n);
    if (cuts_block(ev) && time >= at + kMinPiece)
    {
      render(at, time);
      at = time;
    }
    apply_event(pl, ev);
  }
  render(at, n);
  // More channels than the two there are stay silent.
  for (uint32_t c = 2; c < out.channel_count; ++c)
    std::fill(out.data32[c], out.data32[c] + n, 0.0f);
  ask_main(pl);
  return CLAP_PROCESS_CONTINUE;
}

void p_on_main_thread(const clap_plugin_t* p)
{
  auto* pl = self(p);
  int32_t bits = 0;
  {
    std::lock_guard<std::recursive_mutex> lock(main_mu);
    // What the editor changed.
    bits = namb_link_pump(pl->link);
    use(pl);
    // What MIDI changed: the editor and the DAW hear of it.
    if (pl->midi_waiting.exchange(false))
    {
      double was[NAMB_P_COUNT];
      for (int id = 0; id < NAMB_P_COUNT; ++id)
        was[id] = namb_instance_get_param(pl->engine, id);
      if (namb_midi_pump() > 0)
      {
        namb_link_push_state(pl->link);
        // A controller can be mapped to about any of them: those that moved go to the editor.
        for (int id = 0; id < NAMB_P_COUNT; ++id)
          if (const double now = namb_instance_get_param(pl->engine, id); now != was[id])
            namb_link_push_param(pl->link, id, now);
        bits |= 3;
      }
      const int32_t preset = namb_midi_take_preset();
      if (preset >= 0)
        namb_link_push_preset(pl->link, preset);
    }
    // What was played by hand goes into the synth's loop when that is on.
    if (namb_synth_take() == 1)
    {
      namb_link_push_synth(pl->link);
      bits |= 2;
    }
    if (bits != 0)
      keep_live_input(pl);
    // What automation changed, for the editor.
    if (pl->any_automated.exchange(false))
      for (int id = 0; id < NAMB_P_COUNT; ++id)
        if (pl->automated_dirty[id].exchange(false))
          namb_link_push_param(pl->link, id, pl->automated[id].load());
  }
  if ((bits & 1) && pl->host_params)
    pl->host_params->rescan(pl->host, CLAP_PARAM_RESCAN_VALUES);
  if ((bits & 2) && pl->host_state)
    pl->host_state->mark_dirty(pl->host);
  if (pl->gui && bits != 0)
    namb_plugin_gui_refresh(pl->gui);
}

// ---------------------------------------------------------------------------
// One MIDI input, for the synth's keys and the mappings (MIDI Learn in the editor).

uint32_t notes_count(const clap_plugin_t*, bool is_input) { return is_input ? 1 : 0; }

bool notes_get(const clap_plugin_t*, uint32_t index, bool is_input, clap_note_port_info_t* info)
{
  if (!is_input || index != 0)
    return false;
  info->id = 0;
  info->supported_dialects = CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_CLAP;
  info->preferred_dialect = CLAP_NOTE_DIALECT_MIDI;
  std::snprintf(info->name, sizeof info->name, "MIDI in");
  return true;
}

const clap_plugin_note_ports_t kNotePorts = {notes_count, notes_get};

// ---------------------------------------------------------------------------
// Audio ports: stereo in (the guitar on the first channel) unless it is the instrument, stereo out.

uint32_t ports_count(const clap_plugin_t* p, bool is_input) { return is_input && self(p)->synth ? 0 : 1; }

bool ports_get(const clap_plugin_t* p, uint32_t index, bool is_input, clap_audio_port_info_t* info)
{
  if (index >= ports_count(p, is_input))
    return false;
  info->id = is_input ? 0 : 1;
  std::snprintf(info->name, sizeof(info->name), "%s", is_input ? "Guitar in" : "Out");
  info->flags = CLAP_AUDIO_PORT_IS_MAIN;
  info->channel_count = 2;
  info->port_type = CLAP_PORT_STEREO;
  info->in_place_pair = CLAP_INVALID_ID;
  return true;
}

const clap_plugin_audio_ports_t kPorts = {ports_count, ports_get};

// ---------------------------------------------------------------------------
// Parameters

uint32_t params_count(const clap_plugin_t* p) { return uint32_t(self(p)->params->all.size()); }

bool params_info(const clap_plugin_t* plugin, uint32_t index, clap_param_info_t* info)
{
  const auto& all = self(plugin)->params->all;
  if (index >= all.size())
    return false;
  const ParamInfo& p = all[index];
  std::memset(info, 0, sizeof(*info));
  info->id = p.id;
  info->flags = CLAP_PARAM_IS_AUTOMATABLE | (p.stepped() ? CLAP_PARAM_IS_STEPPED : 0) |
                (p.id == NAMB_P_BYPASS ? CLAP_PARAM_IS_BYPASS : 0);
  std::snprintf(info->name, sizeof(info->name), "%s", p.name.c_str());
  std::snprintf(info->module, sizeof(info->module), "%s", p.module.c_str());
  info->min_value = p.ratio ? 0.0 : p.min;
  info->max_value = p.ratio ? 1.0 : p.max;
  info->default_value = p.to_host(p.def);
  return true;
}

bool params_value(const clap_plugin_t* p, clap_id id, double* value)
{
  const ParamInfo* info = self(p)->params->find(id);
  if (info == nullptr)
    return false;
  *value = info->to_host(namb_instance_get_param(self(p)->engine, int32_t(id)));
  return true;
}

bool params_to_text(const clap_plugin_t* plugin, clap_id id, double host, char* out, uint32_t cap)
{
  const ParamInfo* p = self(plugin)->params->find(id);
  if (p == nullptr)
    return false;
  const double v = p->to_engine(host);
  switch (p->unit)
  {
    case Unit::OnOff: std::snprintf(out, cap, "%s", v >= 0.5 ? "On" : "Off"); break;
    case Unit::Gate:
      if (v <= -99.5)
      {
        std::snprintf(out, cap, "Off");
        break;
      }
      [[fallthrough]];
    case Unit::Db: std::snprintf(out, cap, "%+.1f dB", v); break;
    case Unit::Hz:
      if (v < 999.5)
        std::snprintf(out, cap, "%.0f Hz", v);
      else
        std::snprintf(out, cap, v < 9995 ? "%.2f kHz" : "%.1f kHz", v / 1000.0);
      break;
    case Unit::Seconds:
      if (v < 0.9995)
        std::snprintf(out, cap, v < 0.00995 ? "%.1f ms" : "%.0f ms", v * 1000.0);
      else
        std::snprintf(out, cap, "%.2f s", v);
      break;
    case Unit::Percent: std::snprintf(out, cap, "%.0f %%", v * 100.0); break;
    case Unit::Swing: std::snprintf(out, cap, "%+.0f %%", v * 100.0); break;
    case Unit::Pan:
      if (std::fabs(v) < 0.005)
        std::snprintf(out, cap, "Center");
      else
        std::snprintf(out, cap, "%.0f %s", std::fabs(v) * 100.0, v < 0 ? "L" : "R");
      break;
    default: std::snprintf(out, cap, "%.1f", v); break;
  }
  return true;
}

// Reads what params_to_text writes, and what people type: "1.2 kHz", "1.2k", "350 ms", "30 L".
bool params_from_text(const clap_plugin_t* plugin, clap_id id, const char* text, double* out)
{
  const ParamInfo* p = self(plugin)->params->find(id);
  if (p == nullptr || text == nullptr)
    return false;
  std::string t(text);
  for (auto& c : t)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  if (t == "off" || t == "on")
  {
    *out = p->to_host(t == "on" ? p->max : p->min);
    return true;
  }
  if (p->unit == Unit::Pan && !t.empty() && t[0] == 'c')
  {
    *out = 0.0;
    return true;
  }
  char* end = nullptr;
  double v = std::strtod(t.c_str(), &end);
  if (end == t.c_str())
    return false;
  const std::string rest(end);
  switch (p->unit)
  {
    case Unit::Hz: v *= rest.find('k') != std::string::npos ? 1000.0 : 1.0; break;
    case Unit::Seconds: v *= rest.find('m') != std::string::npos ? 0.001 : 1.0; break;
    case Unit::Percent:
    case Unit::Swing: v /= 100.0; break;
    case Unit::Pan: v *= rest.find('l') != std::string::npos ? -0.01 : 0.01; break;
    default: break;
  }
  *out = p->to_host(std::clamp(v, p->min, p->max));
  return true;
}

void params_flush(const clap_plugin_t* p, const clap_input_events_t* in, const clap_output_events_t*)
{
  const uint32_t n = in ? in->size(in) : 0;
  for (uint32_t i = 0; i < n; ++i)
    apply_event(self(p), in->get(in, i));
  ask_main(self(p));
}

const clap_plugin_params_t kParamsExt = {params_count, params_info, params_value, params_to_text, params_from_text, params_flush};

// ---------------------------------------------------------------------------
// State: the rig, as NAM Blood preset JSON.

bool state_save(const clap_plugin_t* p, const clap_ostream_t* stream)
{
  auto* pl = self(p);
  std::string text;
  {
    std::lock_guard<std::recursive_mutex> lock(main_mu);
    use(pl);
    text.resize(size_t(namb_state(nullptr, 0)));
    namb_state(reinterpret_cast<uint8_t*>(text.data()), text.size());
  }
  size_t off = 0;
  while (off < text.size())
  {
    const int64_t n = stream->write(stream, text.data() + off, text.size() - off);
    if (n <= 0)
      return false;
    off += size_t(n);
  }
  return true;
}

bool state_load(const clap_plugin_t* p, const clap_istream_t* stream)
{
  auto* pl = self(p);
  std::string text;
  char buf[8192];
  for (;;)
  {
    const int64_t n = stream->read(stream, buf, sizeof(buf));
    if (n < 0)
      return false;
    if (n == 0)
      break;
    text.append(buf, size_t(n));
  }
  {
    std::lock_guard<std::recursive_mutex> lock(main_mu);
    use(pl);
    if (namb_state_apply(reinterpret_cast<const uint8_t*>(text.data()), text.size()) != 0)
      return false;
    namb_history_reset();
    keep_live_input(pl);
    namb_link_push_state(pl->link);
  }
  if (pl->host_params)
    pl->host_params->rescan(pl->host, CLAP_PARAM_RESCAN_VALUES);
  if (pl->gui)
    namb_plugin_gui_refresh(pl->gui);
  return true;
}

const clap_plugin_state_t kState = {state_save, state_load};

// ---------------------------------------------------------------------------
// Latency: the sample-rate conversion's, when the host does not run at 48 kHz.

uint32_t latency_get(const clap_plugin_t* p) { return uint32_t(std::max(0, self(p)->latency)); }

const clap_plugin_latency_t kLatency = {latency_get};

// ---------------------------------------------------------------------------
// Tail: impulse responses and reverbs ring on after the input stops; hosts that pause silent
// plugins wait this long first.

uint32_t tail_get(const clap_plugin_t* p)
{
  const double rate = namb_instance_meter(self(p)->engine, NAMB_M_RATE);
  return uint32_t((rate > 0 ? rate : 48000.0) * 5.0);
}

const clap_plugin_tail_t kTail = {tail_get};

// ---------------------------------------------------------------------------
// GUI: a small window that opens the editor (plugin_gui_mac.mm, plugin_gui_win.cpp,
// plugin_gui_x11.cpp).

#if defined(__APPLE__)
const char* const kWindowApi = CLAP_WINDOW_API_COCOA;
#elif defined(_WIN32)
const char* const kWindowApi = CLAP_WINDOW_API_WIN32;
#else
const char* const kWindowApi = CLAP_WINDOW_API_X11;
#endif

bool gui_supported(const clap_plugin_t*, const char* api, bool floating) { return !floating && std::strcmp(api, kWindowApi) == 0; }

bool gui_preferred(const clap_plugin_t*, const char** api, bool* floating)
{
  *api = kWindowApi;
  *floating = false;
  return true;
}

bool gui_create(const clap_plugin_t* p, const char* api, bool floating)
{
  auto* pl = self(p);
  if (!gui_supported(p, api, floating))
    return false;
  if (pl->gui == nullptr)
    pl->gui = namb_plugin_gui_create(pl);
#ifdef __linux__
  if (pl->gui)
  {
    if (pl->host_timer && !pl->host_timer->register_timer(pl->host, 50, &pl->timer))
      pl->timer = CLAP_INVALID_ID;
    pl->gui_fd = namb_plugin_gui_fd(pl->gui);
    if (pl->host_fd && !pl->host_fd->register_fd(pl->host, pl->gui_fd, CLAP_POSIX_FD_READ))
      pl->gui_fd = -1;
  }
#endif
  return pl->gui != nullptr;
}

void gui_destroy(const clap_plugin_t* p)
{
  auto* pl = self(p);
#ifdef __linux__
  if (pl->host_timer && pl->timer != CLAP_INVALID_ID)
    pl->host_timer->unregister_timer(pl->host, pl->timer);
  if (pl->host_fd && pl->gui_fd >= 0)
    pl->host_fd->unregister_fd(pl->host, pl->gui_fd);
  pl->timer = CLAP_INVALID_ID;
  pl->gui_fd = -1;
#endif
  if (pl->gui)
    namb_plugin_gui_destroy(pl->gui);
  pl->gui = nullptr;
}

#ifdef __linux__
void on_timer(const clap_plugin_t* p, clap_id)
{
  if (self(p)->gui)
    namb_plugin_gui_tick(self(p)->gui);
}

void on_fd(const clap_plugin_t* p, int, clap_posix_fd_flags_t)
{
  if (self(p)->gui)
    namb_plugin_gui_tick(self(p)->gui);
}

const clap_plugin_timer_support_t kTimer = {on_timer};
const clap_plugin_posix_fd_support_t kFd = {on_fd};
#endif

#ifdef __APPLE__
// Cocoa scales by itself.
bool gui_set_scale(const clap_plugin_t*, double) { return true; }

bool gui_get_size(const clap_plugin_t*, uint32_t* w, uint32_t* h)
{
  *w = NAMB_PLUGIN_GUI_W;
  *h = NAMB_PLUGIN_GUI_H;
  return true;
}
#else
bool gui_set_scale(const clap_plugin_t* p, double scale) { return self(p)->gui && namb_plugin_gui_scale(self(p)->gui, scale); }

bool gui_get_size(const clap_plugin_t* p, uint32_t* w, uint32_t* h)
{
  if (self(p)->gui == nullptr)
    return false;
  namb_plugin_gui_size(self(p)->gui, w, h);
  return true;
}
#endif

bool gui_can_resize(const clap_plugin_t*) { return false; }
bool gui_hints(const clap_plugin_t*, clap_gui_resize_hints_t*) { return false; }
bool gui_adjust(const clap_plugin_t* p, uint32_t* w, uint32_t* h) { return gui_get_size(p, w, h); }
bool gui_set_size(const clap_plugin_t*, uint32_t, uint32_t) { return true; }

bool gui_set_parent(const clap_plugin_t* p, const clap_window_t* window)
{
  auto* pl = self(p);
#ifdef __linux__
  // The X11 window's id, a number, takes the place of a pointer.
  return pl->gui && namb_plugin_gui_attach(pl->gui, reinterpret_cast<void*>(uintptr_t(window->x11)));
#else
  return pl->gui && namb_plugin_gui_attach(pl->gui, window->ptr);
#endif
}

bool gui_set_transient(const clap_plugin_t*, const clap_window_t*) { return false; }
void gui_suggest_title(const clap_plugin_t*, const char*) {}
bool gui_show(const clap_plugin_t*) { return true; }
bool gui_hide(const clap_plugin_t*) { return true; }

const clap_plugin_gui_t kGui = {gui_supported, gui_preferred, gui_create, gui_destroy, gui_set_scale, gui_get_size,
                                gui_can_resize, gui_hints, gui_adjust, gui_set_size, gui_set_parent, gui_set_transient,
                                gui_suggest_title, gui_show, gui_hide};

const void* p_get_extension(const clap_plugin_t*, const char* id)
{
  if (!std::strcmp(id, CLAP_EXT_AUDIO_PORTS))
    return &kPorts;
  if (!std::strcmp(id, CLAP_EXT_PARAMS))
    return &kParamsExt;
  if (!std::strcmp(id, CLAP_EXT_NOTE_PORTS))
    return &kNotePorts;
  if (!std::strcmp(id, CLAP_EXT_STATE))
    return &kState;
  if (!std::strcmp(id, CLAP_EXT_LATENCY))
    return &kLatency;
  if (!std::strcmp(id, CLAP_EXT_GUI))
    return &kGui;
  if (!std::strcmp(id, CLAP_EXT_TAIL))
    return &kTail;
#ifdef __linux__
  if (!std::strcmp(id, CLAP_EXT_TIMER_SUPPORT))
    return &kTimer;
  if (!std::strcmp(id, CLAP_EXT_POSIX_FD_SUPPORT))
    return &kFd;
#endif
  return nullptr;
}

// ---------------------------------------------------------------------------
// Factory and entry

const clap_plugin_descriptor_t* const kPlugins[] = {&kDescriptor, &kSynthDescriptor};

uint32_t f_count(const clap_plugin_factory_t*) { return 2; }

const clap_plugin_descriptor_t* f_descriptor(const clap_plugin_factory_t*, uint32_t index) { return index < 2 ? kPlugins[index] : nullptr; }

const clap_plugin_t* f_create(const clap_plugin_factory_t*, const clap_host_t* host, const char* id)
{
  if (!clap_version_is_compatible(host->clap_version))
    return nullptr;
  const clap_plugin_descriptor_t* desc = nullptr;
  for (const auto* d : kPlugins)
    if (std::strcmp(id, d->id) == 0)
      desc = d;
  if (desc == nullptr)
    return nullptr;
  auto* pl = new Plugin();
  pl->host = host;
  pl->synth = desc == &kSynthDescriptor;
  pl->params = &param_list(pl->synth);
  pl->plugin.desc = desc;
  pl->plugin.plugin_data = pl;
  pl->plugin.init = p_init;
  pl->plugin.destroy = p_destroy;
  pl->plugin.activate = p_activate;
  pl->plugin.deactivate = p_deactivate;
  pl->plugin.start_processing = p_start_processing;
  pl->plugin.stop_processing = p_stop_processing;
  pl->plugin.reset = p_reset;
  pl->plugin.process = p_process;
  pl->plugin.get_extension = p_get_extension;
  pl->plugin.on_main_thread = p_on_main_thread;
  return &pl->plugin;
}

const clap_plugin_factory_t kFactory = {f_count, f_descriptor, f_create};

#ifdef __APPLE__
// The Audio Units' codes. A project finds its plugin by them: they never change.
bool au_info(const clap_plugin_factory_as_auv2*, uint32_t index, clap_plugin_info_as_auv2_t* info)
{
  if (index > 1)
    return false;
  std::snprintf(info->au_type, sizeof(info->au_type), "%s", index == 0 ? "aumf" : "aumu");
  std::snprintf(info->au_subt, sizeof(info->au_subt), "%s", index == 0 ? "NmBd" : "NmSy");
  return true;
}

const clap_plugin_factory_as_auv2_t kAuFactory = {"NmBl", "NAM Blood", au_info};
#endif

} // namespace

// ---------------------------------------------------------------------------
// For the window.

extern "C" int32_t namb_plugin_editor_open(void* plugin) { return namb_link_clients(static_cast<Plugin*>(plugin)->link); }

extern "C" uint64_t namb_plugin_link_path(void* plugin, uint8_t* buf, size_t cap)
{
  return namb_link_path(static_cast<Plugin*>(plugin)->link, buf, cap);
}

extern "C" void namb_plugin_editor_front(void* plugin) { namb_link_front(static_cast<Plugin*>(plugin)->link); }

extern "C" int32_t namb_plugin_is_synth(void* plugin) { return static_cast<Plugin*>(plugin)->synth ? 1 : 0; }

// The window's timer does the main thread's work too: a VST3 host that is not playing never asks
// for it, and an editor may be linking.
extern "C" void namb_plugin_work(void* plugin) { p_on_main_thread(&static_cast<Plugin*>(plugin)->plugin); }

extern "C" uint64_t namb_plugin_rig_name(void* plugin, uint8_t* buf, size_t cap)
{
  auto* pl = static_cast<Plugin*>(plugin);
  std::lock_guard<std::recursive_mutex> lock(main_mu);
  void* was = namb_instance_current();
  use(pl);
  const uint64_t n = namb_preset_name(buf, cap);
  const int32_t blocks = namb_chain_count();
  namb_instance_use(was);
  const char* none = pl->synth ? "Plays from MIDI" : "Empty rig";
  const size_t len = std::strlen(none);
  if (n == 0 && blocks == 0 && buf != nullptr && cap >= len)
  {
    std::memcpy(buf, none, len);
    return len;
  }
  return n;
}

extern "C" int32_t namb_plugin_block_count(void* plugin)
{
  auto* pl = static_cast<Plugin*>(plugin);
  std::lock_guard<std::recursive_mutex> lock(main_mu);
  void* was = namb_instance_current();
  use(pl);
  const int32_t n = namb_chain_count();
  namb_instance_use(was);
  return n;
}

bool namb_clap_init(const char*) { return true; }
void namb_clap_deinit(void) {}
const void* namb_clap_get_factory(const char* id)
{
#ifdef __APPLE__
  if (std::strcmp(id, CLAP_PLUGIN_FACTORY_INFO_AUV2) == 0)
    return &kAuFactory;
#endif
  return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &kFactory : nullptr;
}
