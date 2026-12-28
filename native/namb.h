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

// Signal grid: NAMB_ROWS rows of NAMB_COLS slots, as on a Quad Cortex. Each block is a NAM
// capture (.nam) or an impulse response (.wav) in one slot, and blocks are indexed in row,
// then column order. Rows 1 and 2 are path A: row 2 takes row 1's signal before its split
// column and joins it before its merge column, where each row's level and pan apply (so the
// path turns stereo). Rows 3 and 4 are path B, fed by path A's output (series) or by the input
// (parallel, mixed with path A at the output). A row without a branch gets its level and pan
// at its end. The noise gate's gain goes after the last NAM block on each signal path; the
// global EQ and output stage follow the grid.
#define NAMB_ROWS 4
#define NAMB_COLS 8
#define NAMB_MAX_BLOCKS (NAMB_ROWS * NAMB_COLS)

// Routing ids for namb_route_set / namb_route_get.
enum {
  NAMB_R_LEVEL_DB = 0,  // + row (0..3): the row's level, dB, -60..+12
  NAMB_R_PAN = 4,       // + row (0..3): the row's pan, -1 (left) .. +1 (right)
  NAMB_R_SPLIT_A = 8,   // column (0..7) before which row 2 takes row 1's signal
  NAMB_R_MERGE_A = 9,   // column (split+1..8) before which row 2 joins row 1; 8 = at the end
  NAMB_R_SPLIT_B = 10,  // the same for rows 3 and 4
  NAMB_R_MERGE_B = 11,
  NAMB_R_PARALLEL = 12, // 1: path B runs from the input, beside path A; 0: after path A
  NAMB_R_COUNT = 13
};
void namb_route_set(int32_t id, double value);
double namb_route_get(int32_t id);

// Per-block parameter ids for namb_block_set / namb_block_get.
enum {
  NAMB_B_ENABLED = 0,    // 1 runs the block, 0 passes the signal through
  NAMB_B_INPUT_DB = 1,   // gain into the block, dB, -24..+24
  NAMB_B_OUTPUT_DB = 2,  // gain out of the block, dB, -24..+24
  NAMB_B_MIX = 3,        // wet amount, 0..1 (1 = fully processed)
  NAMB_B_NORMALIZE = 4,  // 1 levels a NAM block's output by its loudness metadata
  // Voicing on the block's processed (wet) signal. The UI shows the ones that suit the block:
  // an amp gets the EQ and presence, a pedal the tone knob, a cab the cuts, a reverb the
  // pre-delay and cuts. Each is flat at its default.
  NAMB_B_BASS = 5,          // 0..10, 5 flat: +-12 dB shelf at 120 Hz
  NAMB_B_MID = 6,           // 0..10, 5 flat: +-10 dB peak at 650 Hz
  NAMB_B_TREBLE = 7,        // 0..10, 5 flat: +-10 dB shelf at 2.5 kHz
  NAMB_B_PRESENCE = 8,      // 0..10, 5 flat: +-10 dB shelf at 5 kHz
  NAMB_B_TONE = 9,          // 0..10, 5 flat: a tilt, darker below 5 and brighter above
  NAMB_B_LOW_CUT_HZ = 10,   // high-pass, 20 (off) .. 1000 Hz
  NAMB_B_HIGH_CUT_HZ = 11,  // low-pass, 1000 .. 20000 (off) Hz
  NAMB_B_PREDELAY_MS = 12,  // delay before the processed signal, 0..250 ms
  NAMB_B_COUNT = 13
};

int32_t namb_chain_count(void);
// Loads a file into a new block in the slot of block `index` (moving that block and the ones
// after it right), or after row 1's last block (-1 or past the end). A .wav becomes an IR
// block, anything else a NAM block. Returns the new block's index, or -1 on error.
int32_t namb_chain_insert(int32_t index, const uint8_t* path, size_t len);
// Loads a file into an existing block, keeping its settings. Returns 0 or -1.
int32_t namb_chain_replace(int32_t index, const uint8_t* path, size_t len);
void namb_chain_remove(int32_t index);
// Loads a file into a new block at (row, col), moving blocks right within the row to make room.
// Returns the new block's index, or -1 (bad file, or the row is full).
int32_t namb_slot_insert(int32_t row, int32_t col, const uint8_t* path, size_t len);
// Moves block `index` to (row, col), swapping with a block already there. Returns its new index.
int32_t namb_block_place(int32_t index, int32_t row, int32_t col);
// Moves the block at `from` into the slot of the block at `to` (they swap). Returns 0 or -1.
int32_t namb_chain_move(int32_t from, int32_t to);
void namb_chain_clear(void);
void namb_block_set(int32_t index, int32_t param, double value);
double namb_block_get(int32_t index, int32_t param);
// A label for the block (such as a TONE3000 tone title) and its gear type (amp, pedal, ...).
void namb_block_label(int32_t index, const uint8_t* title, size_t title_len, const uint8_t* gear, size_t gear_len);
// The block as "key=value\n" lines: kind (nam|ir), name, title, gear, file, uid, row, col,
// live (1 when the signal reaches its slot), image, long, architecture,
// gear_make, gear_model, gear_type, modeled_by, tone_type, loudness_db, sample_rate.
// The TONE3000 photo shown for a block (an https URL; anything else clears it).
void namb_block_image(int32_t index, const uint8_t* url, size_t url_len);
uint64_t namb_block_info(int32_t index, uint8_t* buf, size_t cap);

// Presets. A NAM Blood preset (.nbpreset) is JSON listing the global settings and each block's
// file and settings. Loading also takes a TONE3000 plugin preset (.t3kpreset), whose models
// travel inside the file: they are unpacked to `~/Music/NAM Blood/Imported/<preset>/`.
// Both return 0 or -1; a failed load leaves the current chain alone.
int32_t namb_preset_save(const uint8_t* path, size_t len, const uint8_t* name, size_t name_len);
int32_t namb_preset_load(const uint8_t* path, size_t len);
// The loaded or saved preset's name.
uint64_t namb_preset_name(uint8_t* buf, size_t cap);
// NAM Blood's presets folder (~/Music/NAM Blood/Presets), created if missing.
uint64_t namb_presets_dir(uint8_t* buf, size_t cap);
// The .nbpreset files in that folder (and its subfolders), one "name\tpath" line each.
uint64_t namb_presets(uint8_t* buf, size_t cap);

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
