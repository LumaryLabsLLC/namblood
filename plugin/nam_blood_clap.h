// NAM Blood plugin: the CLAP entry functions, and the Cocoa view the plugin shows in the DAW.
#pragma once

#include <cstddef>
#include <cstdint>

#define NAMB_PLUGIN_GUI_W 440
#define NAMB_PLUGIN_GUI_H 168

bool namb_clap_init(const char* plugin_path);
void namb_clap_deinit(void);
const void* namb_clap_get_factory(const char* factory_id);

// plugin_gui_mac.mm: a view that opens the NAM Blood editor for `plugin`.
void* namb_plugin_gui_create(void* plugin);
bool namb_plugin_gui_attach(void* gui, void* parent_nsview);
void namb_plugin_gui_refresh(void* gui);
void namb_plugin_gui_destroy(void* gui);

// nam_blood_clap.cpp, for the view.
extern "C" int32_t namb_plugin_editor_open(void* plugin);
extern "C" uint64_t namb_plugin_link_path(void* plugin, uint8_t* buf, size_t cap);
extern "C" void namb_plugin_editor_front(void* plugin);
extern "C" uint64_t namb_plugin_rig_name(void* plugin, uint8_t* buf, size_t cap);
extern "C" int32_t namb_plugin_block_count(void* plugin);
