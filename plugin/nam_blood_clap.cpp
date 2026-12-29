// NAM Blood as a plugin: CLAP here, VST3 and AU through clap-wrapper.
//
// Each instance owns a NAM Blood engine and runs it on the host's audio thread. The full editor
// is the NAM Blood app, opened from the plugin's window and linked to this instance over a local
// socket (native/namb_link.cpp): what you change there plays here, and the rig is saved in the
// DAW project as the same JSON a NAM Blood preset holds.

#include "nam_blood_clap.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <clap/clap.h>

#include "../native/namb.h"

namespace
{

struct ParamInfo
{
  clap_id id;
  const char* name;
  const char* module;
  double min, max, def;
  bool stepped;
};

// The master strip; ids are the engine's parameter ids.
const ParamInfo kParams[] = {
    {NAMB_P_INPUT_DB, "Input", "Input", -24.0, 24.0, 0.0, false},
    {NAMB_P_GATE_DB, "Gate", "Input", -100.0, -20.0, -100.0, false},
    {NAMB_P_TONE_ON, "EQ", "EQ", 0.0, 1.0, 1.0, true},
    {NAMB_P_BASS, "Bass", "EQ", 0.0, 10.0, 5.0, false},
    {NAMB_P_MID, "Middle", "EQ", 0.0, 10.0, 5.0, false},
    {NAMB_P_TREBLE, "Treble", "EQ", 0.0, 10.0, 5.0, false},
    {NAMB_P_OUTPUT_DB, "Volume", "Output", -40.0, 12.0, 0.0, false},
    {NAMB_P_BYPASS, "Bypass", "Output", 0.0, 1.0, 0.0, true},
};
constexpr uint32_t kParamCount = sizeof(kParams) / sizeof(kParams[0]);

const ParamInfo* find_param(clap_id id)
{
  for (const auto& p : kParams)
    if (p.id == id)
      return &p;
  return nullptr;
}

const char* kFeatures[] = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CLAP_PLUGIN_FEATURE_DISTORTION, CLAP_PLUGIN_FEATURE_STEREO, nullptr};

const clap_plugin_descriptor_t kDescriptor = {
    CLAP_VERSION_INIT,
    "org.namblood.plugin",
    "NAM Blood",
    "NAM Blood",
    "https://github.com/LumaryLabsLLC/namblood",
    "",
    "",
    "0.1.1",
    "Neural Amp Modeler captures in a Quad Cortex-style grid",
    kFeatures,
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
  // Automation the audio thread saw, for the editor (sent from the main thread).
  std::atomic<double> automated[NAMB_P_COUNT];
  std::atomic<bool> automated_dirty[NAMB_P_COUNT];
  std::atomic<bool> any_automated{false};
  std::atomic<bool> midi_waiting{false};
  int32_t latency = 0;
  bool active = false;
  std::vector<float> in_copy; // sized on activate, for hosts that process in place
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
  if (ev->type == CLAP_EVENT_NOTE_ON || ev->type == CLAP_EVENT_NOTE_OFF)
  {
    const auto* nt = reinterpret_cast<const clap_event_note_t*>(ev);
    if (nt->key < 0 || nt->key > 127)
      return;
    const int ch = nt->channel >= 0 ? nt->channel & 15 : 0;
    const int vel = ev->type == CLAP_EVENT_NOTE_ON ? std::clamp(int(std::lround(nt->velocity * 127.0)), 1, 127) : 0;
    namb_instance_midi(pl->engine, (ev->type == CLAP_EVENT_NOTE_ON ? 0x90 : 0x80) | ch, nt->key, vel);
    pl->midi_waiting.store(true);
    return;
  }
  if (ev->type != CLAP_EVENT_PARAM_VALUE)
    return;
  const auto* pv = reinterpret_cast<const clap_event_param_value_t*>(ev);
  const ParamInfo* info = find_param(pv->param_id);
  if (info == nullptr)
    return;
  const double v = std::clamp(pv->value, info->min, info->max);
  namb_instance_set_param(pl->engine, int32_t(pv->param_id), v);
  pl->automated[pv->param_id].store(v);
  pl->automated_dirty[pv->param_id].store(true);
  pl->any_automated.store(true);
}

void apply_events(Plugin* pl, const clap_input_events_t* in)
{
  if (in == nullptr)
    return;
  const uint32_t n = in->size(in);
  for (uint32_t i = 0; i < n; ++i)
    apply_event(pl, in->get(in, i));
  if (pl->any_automated.load() || pl->midi_waiting.load())
    pl->host->request_callback(pl->host);
}

// ---------------------------------------------------------------------------
// Plugin

bool p_init(const clap_plugin_t* p)
{
  auto* pl = self(p);
  void* was = namb_instance_current();
  pl->engine = namb_instance_new();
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
  pl->link = namb_link_serve(pl->engine, wake_main, pl, pl->host->name);
  return pl->engine != nullptr;
}

void p_destroy(const clap_plugin_t* p)
{
  auto* pl = self(p);
  if (pl->gui)
    namb_plugin_gui_destroy(pl->gui);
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
void p_reset(const clap_plugin_t* p) { namb_host_reset(self(p)->engine); }

clap_process_status p_process(const clap_plugin_t* p, const clap_process_t* proc)
{
  auto* pl = self(p);
  apply_events(pl, proc->in_events);
  const uint32_t n = proc->frames_count;
  if (proc->audio_outputs_count < 1 || proc->audio_outputs[0].channel_count < 1)
    return CLAP_PROCESS_CONTINUE;
  const clap_audio_buffer_t& out = proc->audio_outputs[0];
  float* ol = out.data32[0];
  float* orr = out.channel_count > 1 ? out.data32[1] : nullptr;
  const float* in = nullptr;
  if (proc->audio_inputs_count > 0 && proc->audio_inputs[0].channel_count > 0)
    in = proc->audio_inputs[0].data32[0];
  // The output is written as the input is read: copy the input when the host shares buffers.
  if (in != nullptr && (in == ol || in == orr) && n <= pl->in_copy.size())
  {
    std::memcpy(pl->in_copy.data(), in, n * sizeof(float));
    in = pl->in_copy.data();
  }
  // The drums follow the DAW: its tempo, and its position while it plays.
  if (const clap_event_transport_t* t = proc->transport)
  {
    const bool playing = (t->flags & CLAP_TRANSPORT_IS_PLAYING) != 0;
    const double beats = (t->flags & CLAP_TRANSPORT_HAS_BEATS_TIMELINE) ? double(t->song_pos_beats) / double(CLAP_BEATTIME_FACTOR) : 0.0;
    const double bpm = (t->flags & CLAP_TRANSPORT_HAS_TEMPO) ? t->tempo : 0.0;
    namb_host_transport(pl->engine, playing ? 1 : 0, beats, bpm);
  }
  else
    namb_host_transport(pl->engine, -1, 0.0, 0.0);
  namb_host_process(pl->engine, in, ol, orr, int32_t(n));
  return CLAP_PROCESS_CONTINUE;
}

void p_on_main_thread(const clap_plugin_t* p)
{
  auto* pl = self(p);
  // What the editor changed.
  int32_t bits = namb_link_pump(pl->link);
  // What MIDI changed: the editor and the DAW hear of it.
  if (pl->midi_waiting.exchange(false))
  {
    use(pl);
    if (namb_midi_pump() > 0)
    {
      namb_link_push_state(pl->link);
      for (int id : {NAMB_P_DRUM_PLAY, NAMB_P_DRUM_TEMPO, NAMB_P_DRUM_LEVEL, NAMB_P_METRO, NAMB_P_METRO_DB, NAMB_P_TUNER})
        namb_link_push_param(pl->link, id, namb_instance_get_param(pl->engine, id));
      bits |= 3;
    }
    const int32_t preset = namb_midi_take_preset();
    if (preset >= 0)
      namb_link_push_preset(pl->link, preset);
  }
  if (bits != 0)
    keep_live_input(pl);
  if ((bits & 1) && pl->host_params)
    pl->host_params->rescan(pl->host, CLAP_PARAM_RESCAN_VALUES);
  if ((bits & 2) && pl->host_state)
    pl->host_state->mark_dirty(pl->host);
  // What automation changed, for the editor.
  if (pl->any_automated.exchange(false))
    for (int id = 0; id < NAMB_P_COUNT; ++id)
      if (pl->automated_dirty[id].exchange(false))
        namb_link_push_param(pl->link, id, pl->automated[id].load());
  if (pl->gui)
    namb_plugin_gui_refresh(pl->gui);
}

// ---------------------------------------------------------------------------
// One MIDI input, for the mappings (MIDI Learn in the editor).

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
// Audio ports: stereo in (the guitar on the first channel), stereo out.

uint32_t ports_count(const clap_plugin_t*, bool) { return 1; }

bool ports_get(const clap_plugin_t*, uint32_t index, bool is_input, clap_audio_port_info_t* info)
{
  if (index != 0)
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

uint32_t params_count(const clap_plugin_t*) { return kParamCount; }

bool params_info(const clap_plugin_t*, uint32_t index, clap_param_info_t* info)
{
  if (index >= kParamCount)
    return false;
  const ParamInfo& p = kParams[index];
  std::memset(info, 0, sizeof(*info));
  info->id = p.id;
  info->flags = CLAP_PARAM_IS_AUTOMATABLE | (p.stepped ? CLAP_PARAM_IS_STEPPED : 0) |
                (p.id == NAMB_P_BYPASS ? CLAP_PARAM_IS_BYPASS : 0);
  std::snprintf(info->name, sizeof(info->name), "%s", p.name);
  std::snprintf(info->module, sizeof(info->module), "%s", p.module);
  info->min_value = p.min;
  info->max_value = p.max;
  info->default_value = p.def;
  return true;
}

bool params_value(const clap_plugin_t* p, clap_id id, double* value)
{
  if (find_param(id) == nullptr)
    return false;
  *value = namb_instance_get_param(self(p)->engine, int32_t(id));
  return true;
}

bool params_to_text(const clap_plugin_t*, clap_id id, double v, char* out, uint32_t cap)
{
  const ParamInfo* p = find_param(id);
  if (p == nullptr)
    return false;
  if (id == NAMB_P_TONE_ON || id == NAMB_P_BYPASS)
    std::snprintf(out, cap, "%s", v >= 0.5 ? "On" : "Off");
  else if (id == NAMB_P_GATE_DB && v <= -99.5)
    std::snprintf(out, cap, "Off");
  else if (id == NAMB_P_INPUT_DB || id == NAMB_P_OUTPUT_DB || id == NAMB_P_GATE_DB)
    std::snprintf(out, cap, "%+.1f dB", v);
  else
    std::snprintf(out, cap, "%.1f", v);
  return true;
}

bool params_from_text(const clap_plugin_t*, clap_id id, const char* text, double* out)
{
  const ParamInfo* p = find_param(id);
  if (p == nullptr || text == nullptr)
    return false;
  std::string t(text);
  for (auto& c : t)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  if (t == "off")
  {
    *out = id == NAMB_P_GATE_DB ? -100.0 : 0.0;
    return true;
  }
  if (t == "on")
  {
    *out = 1.0;
    return true;
  }
  char* end = nullptr;
  const double v = std::strtod(t.c_str(), &end);
  if (end == t.c_str())
    return false;
  *out = std::clamp(v, p->min, p->max);
  return true;
}

void params_flush(const clap_plugin_t* p, const clap_input_events_t* in, const clap_output_events_t*)
{
  apply_events(self(p), in);
}

const clap_plugin_params_t kParamsExt = {params_count, params_info, params_value, params_to_text, params_from_text, params_flush};

// ---------------------------------------------------------------------------
// State: the rig, as NAM Blood preset JSON.

bool state_save(const clap_plugin_t* p, const clap_ostream_t* stream)
{
  auto* pl = self(p);
  use(pl);
  std::string text(size_t(namb_state(nullptr, 0)), '\0');
  namb_state(reinterpret_cast<uint8_t*>(text.data()), text.size());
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
  use(pl);
  if (namb_state_apply(reinterpret_cast<const uint8_t*>(text.data()), text.size()) != 0)
    return false;
  namb_history_reset();
  keep_live_input(pl);
  namb_link_push_state(pl->link);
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
// GUI: a small Cocoa view that opens the editor (plugin_gui_mac.mm).

bool gui_supported(const clap_plugin_t*, const char* api, bool floating)
{
  return !floating && std::strcmp(api, CLAP_WINDOW_API_COCOA) == 0;
}

bool gui_preferred(const clap_plugin_t*, const char** api, bool* floating)
{
  *api = CLAP_WINDOW_API_COCOA;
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
  return pl->gui != nullptr;
}

void gui_destroy(const clap_plugin_t* p)
{
  auto* pl = self(p);
  if (pl->gui)
    namb_plugin_gui_destroy(pl->gui);
  pl->gui = nullptr;
}

bool gui_set_scale(const clap_plugin_t*, double) { return true; }

bool gui_get_size(const clap_plugin_t*, uint32_t* w, uint32_t* h)
{
  *w = NAMB_PLUGIN_GUI_W;
  *h = NAMB_PLUGIN_GUI_H;
  return true;
}

bool gui_can_resize(const clap_plugin_t*) { return false; }
bool gui_hints(const clap_plugin_t*, clap_gui_resize_hints_t*) { return false; }
bool gui_adjust(const clap_plugin_t*, uint32_t* w, uint32_t* h)
{
  *w = NAMB_PLUGIN_GUI_W;
  *h = NAMB_PLUGIN_GUI_H;
  return true;
}
bool gui_set_size(const clap_plugin_t*, uint32_t, uint32_t) { return true; }

bool gui_set_parent(const clap_plugin_t* p, const clap_window_t* window)
{
  auto* pl = self(p);
  return pl->gui && namb_plugin_gui_attach(pl->gui, window->cocoa);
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
  return nullptr;
}

// ---------------------------------------------------------------------------
// Factory and entry

uint32_t f_count(const clap_plugin_factory_t*) { return 1; }

const clap_plugin_descriptor_t* f_descriptor(const clap_plugin_factory_t*, uint32_t index)
{
  return index == 0 ? &kDescriptor : nullptr;
}

const clap_plugin_t* f_create(const clap_plugin_factory_t*, const clap_host_t* host, const char* id)
{
  if (!clap_version_is_compatible(host->clap_version) || std::strcmp(id, kDescriptor.id) != 0)
    return nullptr;
  auto* pl = new Plugin();
  pl->host = host;
  pl->plugin.desc = &kDescriptor;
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

} // namespace

// ---------------------------------------------------------------------------
// For the Cocoa view.

extern "C" int32_t namb_plugin_editor_open(void* plugin) { return namb_link_clients(static_cast<Plugin*>(plugin)->link); }

extern "C" uint64_t namb_plugin_link_path(void* plugin, uint8_t* buf, size_t cap)
{
  return namb_link_path(static_cast<Plugin*>(plugin)->link, buf, cap);
}

extern "C" void namb_plugin_editor_front(void* plugin) { namb_link_front(static_cast<Plugin*>(plugin)->link); }

extern "C" uint64_t namb_plugin_rig_name(void* plugin, uint8_t* buf, size_t cap)
{
  auto* pl = static_cast<Plugin*>(plugin);
  void* was = namb_instance_current();
  use(pl);
  const uint64_t n = namb_preset_name(buf, cap);
  const int32_t blocks = namb_chain_count();
  namb_instance_use(was);
  if (n == 0 && blocks == 0 && buf != nullptr && cap >= 9)
  {
    std::memcpy(buf, "Empty rig", 9);
    return 9;
  }
  return n;
}

extern "C" int32_t namb_plugin_block_count(void* plugin)
{
  auto* pl = static_cast<Plugin*>(plugin);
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
  return std::strcmp(id, CLAP_PLUGIN_FACTORY_ID) == 0 ? &kFactory : nullptr;
}
