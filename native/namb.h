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
  // The drum machine (not part of tone presets).
  NAMB_P_DRUM_PLAY = 12,       // 1 plays (in a DAW: plays while the DAW plays)
  NAMB_P_DRUM_TEMPO = 13,      // beats per minute, 40..240 (a DAW's own tempo wins)
  NAMB_P_DRUM_LEVEL = 14,      // dB, -40..+6
  NAMB_P_DRUM_SWING = 15,      // percent, 50 (straight) .. 75; sixteenth-note grooves only
  NAMB_P_DRUM_FILL_EVERY = 16, // play the fill every N bars: 0 (only on request), 4, 8 or 16
  // The tuner (not saved in presets).
  NAMB_P_TUNER = 17,           // 1 listens to the input for its pitch (NAMB_M_TUNER_HZ)
  NAMB_P_TUNER_MUTE = 18,      // 1 mutes the guitar while the tuner is on (the drums keep playing)
  NAMB_P_TUNER_REF = 19,       // the A above middle C, Hz (430..450, normally 440)
  NAMB_P_METRO = 20,           // 1 plays the metronome (at NAMB_P_DRUM_TEMPO, or a DAW's tempo)
  NAMB_P_METRO_DB = 21,        // the metronome's level, dB (-40..+6)
  // The output EQ's two modes (NAMB_P_TONE_ON switches whichever is in use).
  NAMB_P_EQ_MODE = 22,         // 0 bass, middle and treble; 1 the parametric EQ
  NAMB_P_EQ_BAND = 23,         // the parametric bands: NAMB_EQ_PARAM(band, field)
  // The looping synth (not part of tone presets): three parts, each with a sound and a loop:
  // NAMB_P_SYNTH + part * NAMB_SY_STRIDE + NAMB_SY_*.
  NAMB_P_SYNTH = 23 + 20 * 5,
  NAMB_P_COUNT = NAMB_P_SYNTH + 3 * 100
};
#define NAMB_SY_PARTS 3
#define NAMB_SY_STRIDE 100

/* The synth's settings. Shared by the parts (the first part's are the ones that count): play, level,
   route, key, scale, keys and record. The loop's: bars, the arpeggio, swing and feel. The part's:
   volume, pan and on. The rest are the sound's. */
enum {
  NAMB_SY_PLAY = 0,     // 1 plays (in a DAW: plays while the DAW plays)
  NAMB_SY_LEVEL = 1,    // dB, -40..+6
  NAMB_SY_ROUTE = 2,    // 0 through a chain of its own, as the drums; 1 through the guitar's rig
  NAMB_SY_KEY = 3,      // 0 (C) .. 11 (B)
  NAMB_SY_SCALE = 4,    // namb_synth_scales; the notes move along when it changes
  NAMB_SY_BARS = 5,     // 1, 2, 4 or 8
  NAMB_SY_ARP = 6,      // 0 off, 1 up, 2 down, 3 up and down, 4 random, 5 the whole chord
  NAMB_SY_ARP_RATE = 7, // 0 a beat, 1 an eighth, 2 an eighth triplet, 3 a sixteenth
  NAMB_SY_OCTAVE = 8,   // -2..2
  NAMB_SY_SHAPE = 9,    // the first oscillator: 0 sine, 1 triangle, 2 saw, 3 square, or between
  NAMB_SY_SHAPE2 = 10,  // the second's
  NAMB_SY_MIX2 = 11,    // how much of the second, 0..1
  NAMB_SY_TUNE2 = 12,   // its tuning, semitones, -24..24
  NAMB_SY_SPREAD = 13,  // the first doubled out of tune and out to the sides, 0..1
  NAMB_SY_SUB = 14,     // a sine an octave below, 0..1
  NAMB_SY_NOISE = 15,   // 0..1
  NAMB_SY_FILTER = 16,  // 0 low-pass, 1 band-pass, 2 high-pass, 3 gentle low-pass, 4 notch
  NAMB_SY_CUTOFF = 17,  // Hz, 40..18000
  NAMB_SY_RESO = 18,    // 0..1
  NAMB_SY_SWEEP = 19,   // how far each note opens (or closes) the filter, -1..1 (five octaves)
  NAMB_SY_SWEEP_TIME = 20, // and how long that takes to settle, seconds, 0.02..4
  NAMB_SY_DRIVE = 21,   // 0..1
  NAMB_SY_ATTACK = 22,  // seconds, 0.001..3
  NAMB_SY_DECAY = 23,   // seconds, 0.02..4
  NAMB_SY_SUSTAIN = 24, // 0..1
  NAMB_SY_RELEASE = 25, // seconds, 0.01..5
  NAMB_SY_MONO = 26,    // 1 plays one note at a time
  NAMB_SY_GLIDE = 27,   // seconds from one note to the next, 0..0.5
  NAMB_SY_MOVE_RATE = 28, // the slow wave's length: 0 four bars, 2 bars, 1 bar, 1/2, 1/4, 1/8, 1/8 triplet, 7 1/16
  NAMB_SY_MOVE_FILTER = 29, // how much it moves the filter, 0..1
  NAMB_SY_MOVE_PITCH = 30,  // the pitch
  NAMB_SY_MOVE_VOLUME = 31, // the volume
  NAMB_SY_CHORUS = 32,  // 0..1
  NAMB_SY_DELAY = 33,   // 0..1
  NAMB_SY_DELAY_TIME = 34, // 0 1/16, 1/8, 1/8 dotted, 1/4, 4 1/2
  NAMB_SY_REVERB = 35,  // 0..1
  NAMB_SY_TRIM = 36,    // dB, evens out how loud the sounds are, -24..24
  NAMB_SY_FINE2 = 37,   // the second oscillator's fine tuning, cents, -50..50
  NAMB_SY_WIDTH = 38,   // the square's width, 0.05..0.95 (0.5 is a true square)
  NAMB_SY_FM = 39,      // the second bends the first's phase, 0..1
  NAMB_SY_RING = 40,    // the first times the second, 0..1
  NAMB_SY_VOICES = 41,  // how many copies NAMB_SY_SPREAD makes: 3, 5 or 7
  NAMB_SY_SUB_OCT = 42, // how many octaves below the sub is: 1 or 2
  NAMB_SY_TRACK = 43,   // how much the filter follows the pitch, 0..1
  NAMB_SY_VEL_FILTER = 44, // how much a harder note opens the filter, 0..1
  NAMB_SY_SWEEP_ATTACK = 45, // the filter envelope's rise, seconds, 0.001..3
  NAMB_SY_SWEEP_SUSTAIN = 46, // and where it settles, 0..1
  NAMB_SY_MOVE_SHAPE = 47, // the slow wave: 0 sine, 1 triangle, 2 saw, 3 square, 4 random steps
  NAMB_SY_MOVE_FADE = 48, // it fades in over each note, seconds, 0..4
  NAMB_SY_MOVE_PAN = 49, // from side to side, 0..1
  NAMB_SY_MOVE_WIDTH = 50, // the square's width, 0..1
  NAMB_SY_MOVE2_RATE = 51, // a second slow wave: as NAMB_SY_MOVE_RATE
  NAMB_SY_MOVE2_SHAPE = 52,
  NAMB_SY_MOVE2_TO = 53, // 0 filter, 1 pitch, 2 volume, 3 pan, 4 width, 5 second oscillator, 6 FM
  NAMB_SY_MOVE2_AMOUNT = 54, // -1..1
  NAMB_SY_VEL_VOLUME = 55, // how much louder a harder note is, 0..1
  NAMB_SY_DRIVE_TYPE = 56, // 0 warm, 1 hard, 2 fold, 3 crush
  NAMB_SY_CHORUS_RATE = 57, // Hz, 0.05..5
  NAMB_SY_CHORUS_DEPTH = 58, // 0..1
  NAMB_SY_FEEDBACK = 59, // the echo's, 0..0.95
  NAMB_SY_DELAY_TONE = 60, // 0 dark .. 1 bright
  NAMB_SY_DELAY_WIDTH = 61, // 0 in the middle .. 1 from side to side
  NAMB_SY_REVERB_SIZE = 62, // 0..1
  NAMB_SY_REVERB_TONE = 63, // 0 dark .. 1 bright
  NAMB_SY_LOW_CUT = 64, // Hz, 20 (off)..1000
  NAMB_SY_BASS = 65,    // dB, -12..12
  NAMB_SY_TREBLE = 66,  // dB, -12..12
  NAMB_SY_STEREO = 67,  // 0 mono, 1 as it is, 2 twice as wide
  NAMB_SY_PHASER = 68,  // 0..1
  NAMB_SY_PHASER_RATE = 69, // Hz, 0.05..5
  NAMB_SY_SWING = 70,   // percent, 50..75; 49 is as the drums'
  NAMB_SY_GATE = 71,    // how long the arpeggio's notes are, of the time between them, 0.1..1
  NAMB_SY_ARP_OCT = 72, // how many octaves it climbs, 1..4
  NAMB_SY_HUMAN = 73,   // how loosely it plays, 0..1
  NAMB_SY_VOLUME = 74,  // the part's, dB, -40..+6
  NAMB_SY_PAN = 75,     // -1..1
  NAMB_SY_ON = 76,      // 1 the part plays
  NAMB_SY_KEYS = 77,    // the part a MIDI keyboard plays, 1..3; 0 none
  NAMB_SY_RECORD = 78,  // 1 what is played by hand goes into that part's loop
  NAMB_SY_FIELDS = 79
};

/* The parametric EQ: up to NAMB_EQ_BANDS bands, each with five parameters: on (0/1), frequency
   (Hz, 20..20000), gain (dB, -18..18; cuts and notches ignore it), Q (0.1..18) and its type
   (NAMB_EQ_T_*; NONE is an unused slot). The first ten start as a low cut, a low shelf, six bells,
   a high shelf and a high cut; the rest start unused. */
#define NAMB_EQ_BANDS 20
#define NAMB_EQ_FIELDS 5
#define NAMB_EQ_ON 0
#define NAMB_EQ_HZ 1
#define NAMB_EQ_DB 2
#define NAMB_EQ_Q 3
#define NAMB_EQ_TYPE 4
#define NAMB_EQ_PARAM(band, field) (NAMB_P_EQ_BAND + (band) * NAMB_EQ_FIELDS + (field))
enum { NAMB_EQ_T_NONE = 0, NAMB_EQ_T_LOW_CUT = 1, NAMB_EQ_T_LOW_SHELF = 2, NAMB_EQ_T_BELL = 3,
       NAMB_EQ_T_HIGH_SHELF = 4, NAMB_EQ_T_HIGH_CUT = 5, NAMB_EQ_T_NOTCH = 6 };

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
  NAMB_M_DRUM_POS = 8,   // drum step playing (0..15), +32 in the fill, +64 when a fill waits, +128 in bar 2; -1 stopped
  NAMB_M_DRUM_TEMPO = 9, // the tempo the drums play at (a DAW's tempo when they follow one)
  NAMB_M_DRUM_KIT = 10,  // 0 not loaded, 1 loading, 2 ready, -1 missing
  NAMB_M_DRUM_HOST = 11, // 1 when the drums follow a DAW's transport
  NAMB_M_TUNER_HZ = 12,  // the input's pitch while the tuner is on, Hz; 0 when there is none
  NAMB_M_TUNER_DB = 13,  // the input level the tuner hears, dBFS
  NAMB_M_METRO_BEAT = 14, // the beat of the bar (0..3) the metronome last clicked; -1 when off
  NAMB_M_MIDI_VERSION = 15, // bumped each time the MIDI mappings change (a plugin's editor reloads them)
  // The synth's parts, four each: NAMB_M_SYNTH_POS + part * 4.
  NAMB_M_SYNTH_POS = 16,   // where its loop is, in sixteenths; -1 stopped
  NAMB_M_SYNTH_LEVEL = 17, // how loud it is, 0..1
  NAMB_M_SYNTH_CUTOFF = 18, // the newest note's filter, Hz; 0 with none
  NAMB_M_SYNTH_ENV = 19,   // and its volume envelope, 0..1
  NAMB_M_COUNT = 28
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
//
// Below the grid, row NAMB_DRUM_ROW is the drums' own chain: the drum machine plays through
// its blocks in stereo, without the guitar's gate, EQ or volume. Presets leave it alone (a
// preset is a guitar rig), but the plugin's state and undo keep it. Row NAMB_SYNTH_ROW is the same
// for the looping synth.
#define NAMB_ROWS 4
#define NAMB_COLS 8
#define NAMB_DRUM_ROW 4
#define NAMB_SYNTH_ROW 5
#define NAMB_MAX_BLOCKS ((NAMB_ROWS + 2) * NAMB_COLS)

// Routing ids for namb_route_set / namb_route_get.
enum {
  NAMB_R_LEVEL_DB = 0,  // + row (0..3): the row's level, dB, -60..+12
  NAMB_R_PAN = 4,       // + row (0..3): the row's pan, -1 (left) .. +1 (right)
  NAMB_R_SPLIT_A = 8,   // column (0..7) before which row 2 takes row 1's signal
  NAMB_R_MERGE_A = 9,   // column (split+1..8) before which row 2 joins row 1; 8 = at the end
  NAMB_R_SPLIT_B = 10,  // the same for rows 3 and 4
  NAMB_R_MERGE_B = 11,
  NAMB_R_PARALLEL = 12, // 1: path B runs from the input, beside path A; 0: after path A
  // + pair (0: rows 1-2, 1: rows 3-4). Live: changing them does not rebuild the plan.
  NAMB_R_SPLIT_TYPE = 13, // 0 balance, 1 crossover
  NAMB_R_BALANCE = 15,    // balance split: -1 all on the main row .. 0 both full .. +1 all on the branch
  NAMB_R_XOVER_HZ = 17,   // crossover split: 40..8000 Hz
  NAMB_R_XOVER_SWAP = 19, // crossover split: 0 lows stay on the main row, highs go to the branch; 1 the reverse
  NAMB_R_PHASE = 21,      // 1: the branch is inverted where it joins
  NAMB_R_COUNT = 23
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
  // The knobs and switches on the face of a designed pedal, 0..10 (a switch: 0 up, 10 down).
  NAMB_B_KNOB = 13,         // + the knob's place, 0..23
  NAMB_B_COUNT = 37
};
#define NAMB_PEDAL_KNOBS 24

int32_t namb_chain_count(void);
// Loads a file into a new block in the slot of block `index` (moving that block and the ones
// after it right), or after row 1's last block (-1 or past the end). A .wav becomes an IR
// block, a .nbpedal a designed pedal, anything else a NAM block. Returns the new block's index, or -1 on error.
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
// The block as "key=value\n" lines: kind (nam|ir|pedal), name, title, gear, file, uid, row, col,
// live (1 when the signal reaches its slot), image, long, architecture,
// gear_make, gear_model, gear_type, modeled_by, tone_type, loudness_db, sample_rate. A designed
// pedal has color, and knob0 .. knob23 for the places in use: "k" (knob) or "s" (switch), then its name.
// The TONE3000 photo shown for a block (an https URL; anything else clears it).
void namb_block_image(int32_t index, const uint8_t* url, size_t url_len);
// The TONE3000 tone a block came from and its uploader's username (0 and "" when unknown);
// shown by namb_block_info as tone_id and creator, and kept in presets.
void namb_block_source(int32_t index, int64_t tone_id, const uint8_t* creator, size_t creator_len);
uint64_t namb_block_info(int32_t index, uint8_t* buf, size_t cap);

// Pedals the player wires up from parts. A pedal is text (namb_circuit.h's `write`), lives in a
// block like a capture does, and travels inside presets. Files are ~/Music/NAM Blood/Pedals/*.nbpedal.
uint64_t namb_pedal_starters(uint8_t* buf, size_t cap);              // "name\tabout\ttype" lines
uint64_t namb_pedal_starter(int32_t index, uint8_t* buf, size_t cap); // its text
int32_t namb_pedal_insert(int32_t row, int32_t col, const uint8_t* text, size_t len); // as namb_slot_insert
uint64_t namb_pedal_text(int32_t index, uint8_t* buf, size_t cap);   // block `index`'s, knobs as they are now
int32_t namb_pedal_set(int32_t index, const uint8_t* text, size_t len); // rewires it as it plays; 0 or -1
// Listens in on block `index` as it plays (-1: on none), and what there is to see of it now, as
// tab-separated lines: level VOLTS_IN VOLTS_OUT, both 0 in silence and then nothing else; in and
// out, two periods of the note, 120 points in volts; spec, the output's 60 bands in dB (over 1 V)
// from 30 Hz to 15 kHz. In silence too: sway PART AT, where each of its oscillators is, -1..1.
void namb_pedal_watch(int32_t index);
uint64_t namb_pedal_live(uint8_t* buf, size_t cap);
// Tries a pedal out, offline. Tab-separated lines: playable 0|1; load PERCENT; error|note PART TEXT
// (PART 0 when it is about no single part); curve, 60 levels in dB from 30 Hz to 15 kHz; in and
// out, two periods of a 220 Hz note in volts; echo PART MS, how late a delay chip is; tail PART
// SECONDS, how long a reverb unit rings on; sway PART HZ, how fast an oscillator goes; volt PART PIN VOLTS, at rest.
uint64_t namb_pedal_examine(const uint8_t* text, size_t len, uint8_t* buf, size_t cap);
// The same on a thread of its own, since it can take half a second. Only the latest one asked for
// is tried next; with `fresh` 1 the one under way counts no more either. `looked` hands the lines
// over once, and is 0 until they are there.
void namb_pedal_look(const uint8_t* text, size_t len, int32_t fresh);
uint64_t namb_pedal_looked(uint8_t* buf, size_t cap);
uint64_t namb_pedal_files(uint8_t* buf, size_t cap);                      // the saved ones, "name\tpath" lines
uint64_t namb_pedal_read(const uint8_t* path, size_t len, uint8_t* buf, size_t cap); // 0 on error
int32_t namb_pedal_save(const uint8_t* text, size_t len);            // under its own name; 0 or -1
// Puts a pedal in a file of the player's choosing, to pass on. 0 or -1.
int32_t namb_pedal_export(const uint8_t* text, size_t len, const uint8_t* path, size_t path_len);
// Puts a copy of someone's pedal among the saved ones and tells its path; 0 on error. It never takes
// another's place: when its name is in use it gets a number, unless that one is the very same pedal.
uint64_t namb_pedal_import(const uint8_t* path, size_t len, uint8_t* buf, size_t cap);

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

// The pedal designer's riffs (assets/riffs): short loops of dry guitar, bass and piano that play in
// place of the input, whatever the source is set to. Not part of the rig: never saved, never
// rendered. 0 to NAMB_RIFFS - 1 starts one from its beginning, -1 goes back to the input.
// Picking, strumming, rock, lead (guitar), groove, driving (bass), ballad, boogie (an upright
// piano), electric, electric lead (an electric one).
enum { NAMB_RIFFS = 10 };
int32_t namb_riff(int32_t index); // 0, or -1 when it cannot be played
int32_t namb_riff_playing(void);  // which one, -1 for none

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

// Undo history: whole-rig snapshots. Call namb_history_commit after each change (it records one
// step only when something changed). namb_dirty: changed since the preset was loaded or saved.
void namb_history_commit(void);
int32_t namb_undo(void);  // 0 done, 1 nothing to undo, -1 error (namb_last_error)
int32_t namb_redo(void);
int32_t namb_can_undo(void);
int32_t namb_can_redo(void);
int32_t namb_dirty(void);

// ---------------------------------------------------------------------------
// Drum machine. A groove is a one-bar main pattern and a one-bar fill, each NAMB_DRUM_LANES
// lanes of up to 16 steps holding a velocity: 0 off, 1 ghost, 2 normal, 3 accent. Grooves
// are built in, or saved by the user to ~/Music/NAM Blood/Grooves. Playing, tempo, level,
// swing and fills are NAMB_P_DRUM_* parameters.
#define NAMB_DRUM_LANES 13 // kick, snare, rimshot, cross-stick, hi-hat, hi-hat pedal, open hi-hat,
                           // high tom, mid tom, floor tom, ride, ride bell, crash
int32_t namb_drum_groove_count(void);
uint64_t namb_drum_groove_info(int32_t index, uint8_t* buf, size_t cap); // "style\tname\tuser(0|1)"
int32_t namb_drum_groove_load(int32_t index);   // its pattern, tempo and swing; 0 or -1
int32_t namb_drum_groove_current(void);         // the groove the pattern came from, or -1
uint64_t namb_drum_name(uint8_t* buf, size_t cap); // "style\tname" of the pattern
int32_t namb_drum_edited(void);                 // 1 when changed since loaded or saved
int32_t namb_drum_steps(void);                  // 16 or 12 (triplets)
void namb_drum_set_steps(int32_t steps);
// part 0 bar 1, 1 the fill, 2 bar 2 (bar 1's steps while bar 2 repeats it); velocity 0 (off) .. 127
int32_t namb_drum_cell(int32_t part, int32_t lane, int32_t step);
void namb_drum_set_cell(int32_t part, int32_t lane, int32_t step, int32_t vel); // bar 2 becomes its own
void namb_drum_clear(int32_t part);
int32_t namb_drum_bar2_own(void);          // 1: bar 2 has its own steps; 0: it repeats bar 1
void namb_drum_set_bar2_own(int32_t own);  // 1 copies bar 1 to start from; 0 repeats bar 1 again
int32_t namb_drum_save(const uint8_t* name, size_t len); // a user groove; returns its index or -1
int32_t namb_drum_delete(int32_t index);                 // user grooves only; 0 or -1
void namb_drum_fill(void);                       // play the fill in the next bar
void namb_drum_tap(void);                        // tap tempo: sets NAMB_P_DRUM_TEMPO
void namb_drum_hit(int32_t lane, int32_t vel);   // play one hit now (audition), velocity 1..127

// The player's own drum sounds, kept in sounds.json and shared by the app and the plugin. A piece
// without its own files plays the built-in kit's.
int32_t namb_drum_sound_set(int32_t lane, const uint8_t* paths, size_t len); // newline-separated files; 0 ok
void namb_drum_sound_clear(int32_t lane);       // -1 clears every piece
int32_t namb_drum_sound_folder(const uint8_t* dir, size_t len); // matches files to pieces by name; how many pieces
uint64_t namb_drum_sounds(uint8_t* buf, size_t cap); // one line per piece: its files, tab-separated ("" built-in)
void namb_drum_sounds_reload(void);
uint64_t namb_drum_state(uint8_t* buf, size_t cap); // the pattern and drum settings, JSON
int32_t namb_drum_state_apply(const uint8_t* text, size_t len);
// Plugin: the host's transport for the block about to render. state -1 none, 0 stopped, 1 playing.
void namb_host_transport(void* inst, int32_t state, double beats, double bpm);

// ---------------------------------------------------------------------------
// The looping synth: three parts that play together, each with a sound and a loop. Its settings are
// NAMB_P_SYNTH + part * NAMB_SY_STRIDE + NAMB_SY_*. The calls below act on the part picked with
// namb_synth_part. Notes travel as text, "start,length,pitch,velocity,chance;..." (sixteenths;
// semitones over the key, 0..24; tenths). Sounds, loops and whole sets (all three parts) are picked,
// saved and deleted apart (`which`: 0 a sound, 1 a loop, 2 a set); the player's own go to
// ~/Music/NAM Blood/Synth sounds, Synth loops and Synth sets.
int32_t namb_synth_part(int32_t part);         // 0..2, or -1 to ask; the part picked now
uint64_t namb_synth_notes(uint8_t* buf, size_t cap);
void namb_synth_set_notes(const uint8_t* text, size_t len);
uint64_t namb_synth_scales(uint8_t* buf, size_t cap); // a line each: "name\t0,2,4,5,7,9,11"
uint64_t namb_synth_list(int32_t which, uint8_t* buf, size_t cap); // a line each: "group\tname\tuser(0|1)"
int32_t namb_synth_current(int32_t which);     // the one playing, or -1
uint64_t namb_synth_name(int32_t which, uint8_t* buf, size_t cap);
int32_t namb_synth_edited(int32_t which);      // 1 when changed since picked or saved
int32_t namb_synth_pick(int32_t which, int32_t index); // 0 or -1
int32_t namb_synth_save(int32_t which, const uint8_t* name, size_t len); // its index, or -1
int32_t namb_synth_delete(int32_t which, int32_t index); // the player's own only; 0 or -1
void namb_synth_surprise(int32_t which);       // a new sound, or new notes in this scale
void namb_synth_play_note(int32_t pitch);      // plays one short note now, 0..24
void namb_synth_key(int32_t note, int32_t vel); // a key of the part's, as a MIDI note: down, or up at vel 0
// Main thread, often: puts what was recorded into the loop. 1 when notes were added.
int32_t namb_synth_take(void);
// The loops as a file: 0 MIDI, 1 WAV (one time round, as it sounds). 0, or -1 with namb_last_error.
int32_t namb_synth_export(int32_t kind, const uint8_t* path, size_t len);
uint64_t namb_synth_state(uint8_t* buf, size_t cap); // all of it but whether it plays, JSON
int32_t namb_synth_state_apply(const uint8_t* text, size_t len);

// Fixes the window's size (no resize, no zoom). Main thread. Returns the windows locked.
// ---------------------------------------------------------------------------
// Plugin hosting. Each plugin instance owns an engine; namb_instance_use picks the engine the
// other calls act on (main thread). The host's audio thread calls namb_host_process.
void* namb_instance_new(void);           // creates an engine and makes it current
void namb_instance_use(void* inst);
void* namb_instance_current(void);
void namb_instance_free(void* inst);
int32_t namb_host_start(void* inst, double rate, int32_t max_frames); // main thread
void namb_host_stop(void* inst);
void namb_host_reset(void* inst);            // audio thread
int32_t namb_host_latency(void* inst);   // frames at the host rate
void namb_host_process(void* inst, const float* in, float* out_l, float* out_r, int32_t frames);
double namb_instance_meter(void* inst, int32_t id); // any thread
uint64_t namb_instance_pedal_live(void* inst, uint8_t* buf, size_t cap); // namb_pedal_live, 0 when nobody watches
void namb_instance_set_param(void* inst, int32_t id, double value); // any thread
double namb_instance_get_param(void* inst, int32_t id);
uint64_t namb_state(uint8_t* buf, size_t cap);      // the current rig, as preset JSON
int32_t namb_state_apply(const uint8_t* text, size_t len);
void namb_history_reset(void);

// ---------------------------------------------------------------------------
// Link between a plugin instance and its editor (the NAM Blood app), over a local socket.
// Editor side: after namb_link_connect, every setter and finished change goes to the plugin,
// and meters come from it.
enum { NAMB_LINK_PARAM = 1, NAMB_LINK_BLOCK = 2, NAMB_LINK_ROUTE = 3, NAMB_LINK_STATE = 4,
       NAMB_LINK_DRUMS = 5, NAMB_LINK_DRUM_FILL = 6, NAMB_LINK_DRUM_HIT = 7, NAMB_LINK_MIDI = 8,
       NAMB_LINK_MIDI_LEARN = 9, NAMB_LINK_SOUNDS = 10, NAMB_LINK_RIFF = 11, NAMB_LINK_PEDAL = 12,
       NAMB_LINK_WATCH = 13, NAMB_LINK_SYNTH = 14, NAMB_LINK_SYNTH_NOTE = 15,
       NAMB_LINK_SYNTH_KEY = 16 };
int32_t namb_link_connect(const uint8_t* path, size_t len); // 0 linked
int32_t namb_linked(void);
uint64_t namb_link_arg(uint8_t* buf, size_t cap); // the --link path the app was opened with
void namb_window_front(void);                      // activate the app and raise its window
// Main thread, often: applies what the plugin sent. Bits: 1 the rig changed, 2 the link closed,
// 4 bring the window to the front, 8 the synth's notes or settings changed there.
int32_t namb_link_poll(void);
// Sends the plugin the whole rig now, for a change that is no step in the history yet (a pedal on
// the board). Models it has loaded are kept.
void namb_link_sync(void);
void namb_link_note(int32_t kind, int32_t a, int32_t b, double value); // engine hook
int32_t namb_link_remote_meter(int32_t id, double* out);
int64_t namb_link_remote_live(uint8_t* buf, size_t cap); // -1 when there is no plugin
int32_t namb_link_wants_synth(void);               // 1 when the plugin is the synth instrument: open on it
uint64_t namb_link_host(uint8_t* buf, size_t cap); // the DAW's name, as the plugin reports it

// Plugin side: one server per instance. `wake` is called (from the link thread) when messages
// wait for namb_link_pump on the main thread.
void* namb_link_serve(void* inst, void (*wake)(void*), void* ctx, const char* host_name);
void namb_link_close(void* srv);
uint64_t namb_link_path(void* srv, uint8_t* buf, size_t cap);
int32_t namb_link_clients(void* srv);
// Main thread: applies queued editor messages to the server's engine. Bits: 1 a master
// parameter changed, 2 the rig changed.
int32_t namb_link_pump(void* srv);
void namb_link_push_state(void* srv);                 // main thread: the whole rig to the editor
void namb_link_push_synth(void* srv);                 // main thread: the synth alone, after its notes were recorded
void namb_link_set_synth(void* srv);                  // this plugin is the synth's: its editor opens on it
void namb_link_push_param(void* srv, int32_t id, double value);
void namb_link_push_preset(void* srv, int32_t preset); // a preset MIDI asked for, for the editor to load
void namb_link_front(void* srv);                      // ask the editor to come forward

// Keeps the window resizable (and its zoom button on), no smaller than min_w x min_h points of
// content. Main thread. Returns how many windows it set, 0 before the window exists.
int32_t namb_window_min_size(double min_w, double min_h);
// The app's top bar stands in for the title bar: 0 starts moving the window with the mouse, 1
// follows it, 2 ends. Two clicks on it zoom the window. Main thread.
int32_t namb_window_drag(int32_t phase);
// Resizes the window's content to w x h points (within its screen) and centers it. Main thread.
int32_t namb_window_size(double w, double h);

// A file picker where the UI toolkit has none (Linux: zenity or kdialog). Mode is one of
// NAMB_DIALOG_*; exts are extensions without dots, one per line. Writes the chosen paths, one
// per line, and returns their length (more than cap: call again with room), 0 when cancelled,
// or -1 when no picker is available.
enum { NAMB_DIALOG_OPEN = 0, NAMB_DIALOG_OPEN_MANY = 1, NAMB_DIALOG_FOLDER = 2, NAMB_DIALOG_SAVE = 3 };
int64_t namb_file_dialog(int32_t mode, const uint8_t* title, size_t title_len, const uint8_t* exts, size_t exts_len,
                         const uint8_t* dir, size_t dir_len, const uint8_t* name, size_t name_len, uint8_t* buf, size_t cap);

/* Updates (namb_update.cpp). namb_update_check starts a check against GitHub's latest release:
   force 0 checks only when automatic checks are on and the last one was 20 hours ago or more
   (returns 1 when it isn't due), force 1 checks now. The state is one of NAMB_UPDATE_*.
   namb_update_info writes "version\tpage\tcan_install\tbytes"; namb_update_install downloads and
   verifies the update (state AVAILABLE to DOWNLOADING to READY or FAILED); namb_update_apply then
   starts the helper that puts it in place after this process exits, and the app quits. */
enum { NAMB_UPDATE_IDLE = 0, NAMB_UPDATE_CHECKING = 1, NAMB_UPDATE_CURRENT = 2, NAMB_UPDATE_AVAILABLE = 3,
       NAMB_UPDATE_DOWNLOADING = 4, NAMB_UPDATE_READY = 5, NAMB_UPDATE_FAILED = 6 };
int32_t namb_update_auto(void);
void namb_update_set_auto(int32_t on);
// Remembers where this copy of the app is, for the plugin to open as its editor.
void namb_note_app(void);
int32_t namb_update_check(const uint8_t* version, size_t len, int32_t force);
int32_t namb_update_state(void);
uint64_t namb_update_info(uint8_t* buf, size_t cap);
uint64_t namb_update_error(uint8_t* buf, size_t cap);
int32_t namb_update_install(void);
int32_t namb_update_apply(void);
/* The rig across an update's restart: namb_resume_save keeps the current state (rig, drums, and
   whether it was edited) in resume.json; namb_resume_load restores it once at the next launch and
   returns 1 when it did. */
int32_t namb_resume_save(void);
int32_t namb_resume_load(void);

/* The Lumary Labs wordmark for About: its size, and its pixels (premultiplied RGBA, white) copied
   into buf. Returns the bytes written, or 0 when buf is too small. */
int32_t namb_logo_w(void);
int32_t namb_logo_h(void);
uint64_t namb_logo(uint8_t* buf, size_t cap);
// The interface zoom, in percent (50..200), kept across launches.
/* Audio settings: the rate to set the interface to (0 leaves it), and the buffer size in frames.
   Saved in audio.json; they apply the next time audio starts. */
int32_t namb_audio_pref_rate(void);
int32_t namb_audio_pref_frames(void);
void namb_set_audio_prefs(int32_t rate, int32_t frames);
// Your own parametric EQ presets, kept in ~/Library/Application Support/NAM Blood/eq-presets.json.
// The list is one line a preset: its name, a tab, then its NAMB_EQ_BANDS * 4 values, comma-separated.
uint64_t namb_eq_presets(uint8_t* buf, size_t cap);
// Saves (or replaces, by name) a preset; `values` is the comma-separated list. 0 when saved.
int32_t namb_eq_preset_save(const uint8_t* name, size_t name_len, const uint8_t* values, size_t values_len);
int32_t namb_eq_preset_delete(const uint8_t* name, size_t name_len);
/* One per line: the rates both chosen devices offer, and the buffer sizes the output allows
   (-1 is the system default device). */
uint64_t namb_audio_rates(int32_t in_index, int32_t out_index, uint8_t* buf, size_t cap);
uint64_t namb_audio_buffer_sizes(int32_t out_index, uint8_t* buf, size_t cap);
/* The output's rate right now. */
int32_t namb_audio_device_rate(int32_t out_index);
int32_t namb_ui_zoom(void);
void namb_set_ui_zoom(int32_t pct);
/* The synth window's keyboard, kept across launches: how many octaves (0), its lowest key's MIDI
   number (1) and its height in points (2; 0 for as the window has room). */
int32_t namb_synth_board(int32_t which);
void namb_set_synth_board(int32_t octaves, int32_t low, int32_t height);

// ---------------------------------------------------------------------------
// MIDI control. A mapping ties a controller (a CC or a note, on one channel or any) to a target:
//   NAMB_P_* ids    the parameter: values sweep its range; switches (bypass, EQ, drums, metronome,
//                   tuner) turn on and off
//   NAMB_MIDI_BLOCK + i   block i (in chain order) on or off
//   NAMB_MIDI_TAP, _FILL, _PRESET_NEXT, _PRESET_PREV   fire on a press (a value of 64 or more)
// Program change asks for preset N (namb_midi_take_preset). The mappings live in
// ~/Library/Application Support/NAM Blood/midi.json, shared by the app and the plugin.
#define NAMB_MIDI_BLOCK 256
#define NAMB_MIDI_TAP 512
#define NAMB_MIDI_FILL 513
#define NAMB_MIDI_PRESET_NEXT 514
#define NAMB_MIDI_PRESET_PREV 515
#define NAMB_MIDI_SYNTH 1000 // + part * NAMB_SY_STRIDE + NAMB_SY_*, for the synth's second and third parts

int32_t namb_midi_open(void);              // the app: listens to every MIDI source (CoreMIDI); 0 or -1
uint64_t namb_midi_sources(uint8_t* buf, size_t cap); // the sources heard, one name a line
void namb_midi_event(int32_t status, int32_t d1, int32_t d2); // one message, acted on now
void namb_instance_midi(void* inst, int32_t status, int32_t d1, int32_t d2); // from the audio thread
int32_t namb_midi_pump(void);              // acts on what the audio thread got; how many
int32_t namb_midi_count(void);
uint64_t namb_midi_info(int32_t index, uint8_t* buf, size_t cap); // "target\tkind\tch\tnum\tmode"
void namb_midi_remove(int32_t index);
void namb_midi_set_mode(int32_t index, int32_t mode);
void namb_midi_learn(int32_t target);      // the next controller moved maps to it; -1 cancels
int32_t namb_midi_learning(void);          // the target being learned, or -1
uint32_t namb_midi_version(void);          // bumped when the mappings change
uint32_t namb_midi_changes(void);          // bumped when MIDI changed a setting
uint64_t namb_midi_last(uint8_t* buf, size_t cap); // what came in last
int32_t namb_midi_take_preset(void);       // -1, a program number, 1000 next or 999 previous
int32_t namb_midi_programs(void);          // 1 when program change loads presets
void namb_midi_set_programs(int32_t on);
void namb_midi_reload(void);               // reads midi.json again (a plugin's editor changed it)
void namb_midi_queue_preset(int32_t preset); // as if MIDI asked for it (from a plugin, for its editor)

#ifdef __cplusplus
}
#endif
