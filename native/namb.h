// namb.h: C ABI over the NAM (Neural Amp Modeler) engine used by the Blood UI.
//
// Every function is meant to be called from one thread (the UI thread). The real-time
// audio callback runs on its own thread inside the engine and never calls back out.
// Strings cross the boundary as (pointer, length) byte slices, never NUL-terminated.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Parameter ids for namb_set_param / namb_get_param.
enum {
  NAMB_P_INPUT_DB = 0,     // input gain in dB, -24..+24
  NAMB_P_OUTPUT_DB = 1,    // output gain in dB, -40..+12
  NAMB_P_GATE_DB = 2,      // noise gate threshold in dBFS; <= -100 turns the gate off
  NAMB_P_BASS = 3,         // tone stack, 0..10 (5 is flat)
  NAMB_P_MID = 4,          // 0..10
  NAMB_P_TREBLE = 5,       // 0..10
  NAMB_P_BYPASS = 6,       // 1 bypasses the whole signal chain
  NAMB_P_RESERVED_7 = 7,   // was the single cab IR switch; blocks have their own now
  NAMB_P_RESERVED_8 = 8,   // was the single normalize switch; see NAMB_B_NORMALIZE
  NAMB_P_SOURCE = 9,       // 0 live input, 1 loop the loaded DI file
  NAMB_P_IN_CHANNEL = 10,  // which input channel carries the guitar: 0 or 1
  NAMB_P_TONE_ON = 11,     // 1 runs the tone stack
  NAMB_P_COUNT = 12
};

// Meter ids for namb_meter.
enum {
  NAMB_M_IN_DB = 0,      // input peak, dBFS (after input gain)
  NAMB_M_OUT_DB = 1,     // output peak, dBFS
  NAMB_M_GATE_DB = 2,    // current gate gain reduction, dB (0 = open)
  NAMB_M_CPU = 3,        // DSP time / block time, percent
  NAMB_M_RATE = 4,       // engine sample rate, Hz (0 when stopped)
  NAMB_M_BLOCK = 5,      // device period in frames
  NAMB_M_DI_POS = 6,     // DI loop position, 0..1
  NAMB_M_XRUNS = 7,      // blocks that overran their deadline since start
};

// Lifecycle.
int32_t namb_init(void);
void namb_shutdown(void);

// Errors: copies the last error message into buf, returns its full length.
uint64_t namb_last_error(uint8_t* buf, size_t cap);

// Signal chain: up to NAMB_MAX_BLOCKS blocks run in order between the input stage (input
// gain, gate detector) and the output stage (output gain, limiter). Each block is a NAM
// capture (.nam) or a cab impulse response (.wav). The gate gain and the bass/mid/treble
// EQ sit after the last enabled NAM block, where an amp's effects loop and tone stack would.
#define NAMB_MAX_BLOCKS 6

// Per-block parameter ids for namb_block_set / namb_block_get.
enum {
  NAMB_B_ENABLED = 0,    // 1 runs the block, 0 passes the signal through
  NAMB_B_INPUT_DB = 1,   // gain into the block, dB, -24..+24
  NAMB_B_OUTPUT_DB = 2,  // gain out of the block, dB, -24..+24
  NAMB_B_MIX = 3,        // wet amount, 0..1 (1 = fully processed)
  NAMB_B_NORMALIZE = 4,  // 1 levels a NAM block's output by its loudness metadata
  NAMB_B_COUNT = 5
};

int32_t namb_chain_count(void);
// Loads a file into a new block at `index` (-1 or past the end appends). A .wav becomes an IR
// block, anything else a NAM block. Returns the new block's index, or -1 on error.
int32_t namb_chain_insert(int32_t index, const uint8_t* path, size_t len);
// Loads a file into an existing block, keeping its settings. Returns 0 or -1.
int32_t namb_chain_replace(int32_t index, const uint8_t* path, size_t len);
void namb_chain_remove(int32_t index);
// Moves the block at `from` so it ends up at `to`. Returns 0 or -1.
int32_t namb_chain_move(int32_t from, int32_t to);
void namb_chain_clear(void);
void namb_block_set(int32_t index, int32_t param, double value);
double namb_block_get(int32_t index, int32_t param);
// A label for the block (such as a TONE3000 tone title) and its gear type (amp, pedal, ...).
void namb_block_label(int32_t index, const uint8_t* title, size_t title_len, const uint8_t* gear, size_t gear_len);
// The block as "key=value\n" lines: kind (nam|ir), name, title, gear, file, architecture,
// gear_make, gear_model, gear_type, modeled_by, tone_type, loudness_db, sample_rate.
uint64_t namb_block_info(int32_t index, uint8_t* buf, size_t cap);

// Presets. A NAM Blood preset (.nbpreset) is JSON listing the global settings and each block's
// file and settings. Loading also takes a TONE3000 plugin preset (.t3kpreset), whose models
// travel inside the file: they are unpacked to `~/Music/NAM Blood/Imported/<preset>/`.
// Both return 0 or -1; a failed load leaves the current chain alone.
int32_t namb_preset_save(const uint8_t* path, size_t len, const uint8_t* name, size_t name_len);
int32_t namb_preset_load(const uint8_t* path, size_t len);
// The loaded or saved preset's name.
uint64_t namb_preset_name(uint8_t* buf, size_t cap);
// TONE3000 plugin presets on this Mac (factory and user), one "name\tpath" line each.
uint64_t namb_t3k_presets(uint8_t* buf, size_t cap);

// DI (dry guitar) file to loop through the rig instead of live input.
int32_t namb_load_di(const uint8_t* path, size_t len);
int32_t namb_has_di(void);

// Devices. capture = 1 for inputs, 0 for outputs.
int32_t namb_device_count(int32_t capture);
uint64_t namb_device_name(int32_t capture, int32_t index, uint8_t* buf, size_t cap);
// Rescans the device list. Returns 0 or -1.
int32_t namb_refresh_devices(void);

// Audio. Device index -1 picks the system default. Returns 0 or -1.
int32_t namb_audio_start(int32_t in_index, int32_t out_index);
void namb_audio_stop(void);
int32_t namb_audio_running(void);
// 1 when the running device has no input (playback only).
int32_t namb_audio_output_only(void);

// Parameters and meters.
void namb_set_param(int32_t id, double value);
double namb_get_param(int32_t id);
double namb_meter(int32_t id);

// Offline: run a WAV file through the current rig (same chain and settings as live)
// and write a 48 kHz float WAV. Returns 0 or -1.
int32_t namb_render_file(const uint8_t* in_path, size_t in_len, const uint8_t* out_path, size_t out_len);

#ifdef __cplusplus
}
#endif
