// NAM Blood plugin: the CLAP entry functions, and the window the plugin shows in the DAW.
#pragma once

#include <cstddef>
#include <cstdint>

// At a scale of 1.
#define NAMB_PLUGIN_GUI_W 440
#define NAMB_PLUGIN_GUI_H 168

bool namb_clap_init(const char* plugin_path);
void namb_clap_deinit(void);
const void* namb_clap_get_factory(const char* factory_id);

// The window: plugin_gui_mac.mm, or plugin_gui.cpp with plugin_gui_win.cpp or plugin_gui_x11.cpp.
// It opens the NAM Blood editor for `plugin`.
void* namb_plugin_gui_create(void* plugin);
bool namb_plugin_gui_attach(void* gui, void* parent); // an NSView, an HWND or an X11 window id
void namb_plugin_gui_refresh(void* gui);
void namb_plugin_gui_destroy(void* gui);
#ifndef __APPLE__
bool namb_plugin_gui_scale(void* gui, double scale);
void namb_plugin_gui_size(void* gui, uint32_t* w, uint32_t* h); // in pixels
#endif
#ifdef __linux__
int namb_plugin_gui_fd(void* gui);    // readable when there are events
void namb_plugin_gui_tick(void* gui); // handles them, and what goes on by itself
#endif

// nam_blood_clap.cpp, for the window.
extern "C" int32_t namb_plugin_editor_open(void* plugin);
extern "C" uint64_t namb_plugin_link_path(void* plugin, uint8_t* buf, size_t cap);
extern "C" void namb_plugin_editor_front(void* plugin);
extern "C" uint64_t namb_plugin_rig_name(void* plugin, uint8_t* buf, size_t cap);
extern "C" int32_t namb_plugin_block_count(void* plugin);
extern "C" int32_t namb_plugin_is_synth(void* plugin);
extern "C" void namb_plugin_work(void* plugin);

// native/namb_link.cpp, the plugin's side.
extern "C" void namb_link_push_synth(void* srv);
extern "C" void namb_link_set_synth(void* srv);
