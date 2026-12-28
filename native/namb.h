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
  NAMB_P_BYPASS = 6,       // 1 bypasses the amp model
  NAMB_P_IR_ON = 7,        // 1 runs the cab IR
  NAMB_P_NORMALIZE = 8,    // 1 levels the model output by its loudness metadata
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

// Amp model (.nam). Returns 0 on success, -1 on error (see namb_last_error).
int32_t namb_load_model(const uint8_t* path, size_t len);
void namb_clear_model(void);
int32_t namb_has_model(void);
// Model description as "key=value\n" lines (name, architecture, gear, modeled_by, ...).
uint64_t namb_model_info(uint8_t* buf, size_t cap);

// Cab impulse response (.wav).
int32_t namb_load_ir(const uint8_t* path, size_t len);
void namb_clear_ir(void);
int32_t namb_has_ir(void);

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
