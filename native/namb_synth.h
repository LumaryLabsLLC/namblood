// The looping synth. It has up to three parts that play together, each a loop of up to eight bars
// of notes and the sound that plays it (a Machine). Two oscillators, a sub and noise go through a
// filter, two envelopes, two slow waves that move things in time, and effects. It keeps time with
// the drums while they play, with a DAW's transport in a plugin, and with a clock of its own
// otherwise. It can also be played by hand, from a MIDI keyboard or the window's keys.
#pragma once

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "json.hpp"

namespace namb_synth {

constexpr int kParts = 3;

// The settings, in the order of NAMB_SY_* (namb.h).
enum Field
{
  Play, Level, Route, Key, Scale, Bars, Arp, ArpRate,
  Octave, Shape1, Shape2, Mix2, Tune2, Spread, Sub, Noise, FType, Cutoff, Reso, FEnv, FDecay, Drive,
  Attack, Decay, Sustain, Release, Mono, Glide, LRate, LFilter, LPitch, LVolume, Chorus, Delay, DTime, Reverb, Trim,
  Fine2, Width, Fm, Ring, Copies, SubOct, Track, VelFilter, FAttack, FSustain, LShape, LFade, LPan, LWidth,
  M2Rate, M2Shape, M2To, M2Amount, VelVolume, DriveType, ChRate, ChDepth, Feedback, DTone, DWidth, RSize, RTone,
  LowCut, Bass, Treble, Stereo, Phaser, PhRate,
  Swing, Gate, ArpOct, Human,
  Volume, Pan, On,
  Keys, Record,
  kFields
};

struct FieldDef
{
  const char* key;
  double lo, hi, def;
  bool whole; // only whole numbers
};

inline constexpr FieldDef kDefs[kFields] = {
    {"play", 0, 1, 0, true},          {"level", -40, 6, -6, false},     {"route", 0, 1, 0, true},
    {"key", 0, 11, 9, true},          {"scale", 0, 8, 1, true},         {"bars", 1, 8, 4, true},
    {"arp", 0, 5, 0, true},           {"arp_rate", 0, 3, 3, true},
    {"octave", -2, 2, 0, true},       {"shape", 0, 3, 2, false},        {"shape2", 0, 3, 2, false},
    {"mix2", 0, 1, 0, false},         {"tune2", -24, 24, 0, true},      {"spread", 0, 1, 0, false},
    {"sub", 0, 1, 0, false},          {"noise", 0, 1, 0, false},        {"filter", 0, 4, 0, true},
    {"cutoff", 40, 18000, 4000, false}, {"reso", 0, 1, 0.1, false},     {"sweep", -1, 1, 0, false},
    {"sweep_time", 0.02, 4, 0.4, false}, {"drive", 0, 1, 0, false},
    {"attack", 0.001, 3, 0.005, false}, {"decay", 0.02, 4, 0.4, false}, {"sustain", 0, 1, 0.7, false},
    {"release", 0.01, 5, 0.2, false}, {"mono", 0, 1, 0, true},          {"glide", 0, 0.5, 0, false},
    {"move_rate", 0, 7, 2, true},     {"move_filter", 0, 1, 0, false},  {"move_pitch", 0, 1, 0, false},
    {"move_volume", 0, 1, 0, false},  {"chorus", 0, 1, 0, false},       {"delay", 0, 1, 0, false},
    {"delay_time", 0, 4, 2, true},    {"reverb", 0, 1, 0, false},       {"trim", -24, 24, 0, false},
    {"fine2", -50, 50, 0, false},     {"width", 0.05, 0.95, 0.5, false}, {"fm", 0, 1, 0, false},
    {"ring", 0, 1, 0, false},         {"copies", 3, 7, 3, true},        {"sub_oct", 1, 2, 1, true},
    {"track", 0, 1, 0.4, false},      {"vel_filter", 0, 1, 0, false},   {"sweep_attack", 0.001, 3, 0.005, false},
    {"sweep_sustain", 0, 1, 0, false}, {"move_shape", 0, 4, 0, true},   {"move_fade", 0, 4, 0, false},
    {"move_pan", 0, 1, 0, false},     {"move_width", 0, 1, 0, false},
    {"move2_rate", 0, 7, 4, true},    {"move2_shape", 0, 4, 0, true},   {"move2_to", 0, 6, 0, true},
    {"move2_amount", -1, 1, 0, false}, {"vel_volume", 0, 1, 1, false},  {"drive_type", 0, 3, 0, true},
    {"chorus_rate", 0.05, 5, 0.55, false}, {"chorus_depth", 0, 1, 0.5, false},
    {"feedback", 0, 0.95, 0.4, false}, {"delay_tone", 0, 1, 0.5, false}, {"delay_width", 0, 1, 1, false},
    {"reverb_size", 0, 1, 0.5, false}, {"reverb_tone", 0, 1, 0.5, false},
    {"low_cut", 20, 1000, 20, false}, {"bass", -12, 12, 0, false},      {"treble", -12, 12, 0, false},
    {"stereo", 0, 2, 1, false},       {"phaser", 0, 1, 0, false},       {"phaser_rate", 0.05, 5, 0.3, false},
    {"swing", 49, 75, 49, false},     {"gate", 0.1, 1, 0.8, false},     {"arp_octaves", 1, 4, 2, true},
    {"human", 0, 1, 0, false},
    {"volume", -40, 6, 0, false},     {"pan", -1, 1, 0, false},         {"on", 0, 1, 1, true},
    {"keys", 0, 3, 1, true},          {"record", 0, 1, 0, true}};

// One for all the parts: the first part's are the ones that count.
constexpr bool is_shared(int f) { return f <= Scale || f == Keys || f == Record; }
// Kept with a loop (which keeps its key and scale too).
constexpr bool is_loop(int f) { return (f >= Bars && f <= ArpRate) || (f >= Swing && f <= Human); }
// Where the part stands beside the others.
constexpr bool is_mix(int f) { return f >= Volume && f <= On; }
constexpr bool is_sound(int f) { return f >= Octave && f < kFields && !is_shared(f) && !is_loop(f) && !is_mix(f); }

inline double tidy(int f, double v)
{
  const FieldDef& d = kDefs[f];
  if (!std::isfinite(v))
    return d.def;
  v = std::clamp(v, d.lo, d.hi);
  if (f == Bars)
    return v < 1.5 ? 1 : v < 3 ? 2 : v < 6 ? 4 : 8;
  if (f == Copies)
    return v < 4 ? 3 : v < 6 ? 5 : 7;
  return d.whole ? std::round(v) : v;
}

// Sounds from before a setting was there: the filter's envelope rose with the volume's, and the
// echo came back more the louder it was.
inline void fill_in(double* v, const bool* has)
{
  if (!has[FAttack])
    v[FAttack] = v[Attack];
  if (!has[Feedback])
    v[Feedback] = 0.32 + 0.33 * v[Delay];
}

// ---------------------------------------------------------------------------
// Notes: where it starts and how long it is, in sixteenths; its pitch in semitones over the key
// (0..24, two octaves); how hard it is played (1..127); and how often, in tenths of the times round.

constexpr int kMaxNotes = 256;
constexpr int kMaxSteps = 128;
constexpr int kTopNote = 24;

struct Note
{
  int start = 0, len = 1, pitch = 0, vel = 100, chance = 10;
  bool operator==(const Note&) const = default;
};

inline uint32_t pack(const Note& n)
{
  return uint32_t(n.start) | uint32_t(n.len) << 7 | uint32_t(n.pitch) << 15 | uint32_t(n.vel) << 20 | uint32_t(n.chance) << 27;
}

inline Note unpack(uint32_t u)
{
  return {int(u & 127), int(u >> 7 & 255), int(u >> 15 & 31), int(u >> 20 & 127), int(u >> 27 & 15)};
}

// Keeps what fits a loop of `steps`: notes inside it, none running past its end, and never two of
// the same pitch at once (the later one cuts the earlier short).
inline std::vector<Note> tidy_notes(std::vector<Note> v, int steps)
{
  std::vector<Note> out;
  for (auto& n : v)
  {
    n.pitch = std::clamp(n.pitch, 0, kTopNote);
    n.vel = std::clamp(n.vel, 1, 127);
    n.chance = std::clamp(n.chance, 1, 10);
    if (n.start < 0 || n.start >= steps || n.len < 1)
      continue;
    n.len = std::min(n.len, steps - n.start);
    out.push_back(n);
  }
  std::stable_sort(out.begin(), out.end(), [](const Note& a, const Note& b) { return a.pitch != b.pitch ? a.pitch < b.pitch : a.start < b.start; });
  std::vector<Note> kept;
  for (const auto& n : out)
  {
    if (!kept.empty() && kept.back().pitch == n.pitch)
    {
      if (kept.back().start == n.start)
      {
        kept.back() = n;
        continue;
      }
      kept.back().len = std::min(kept.back().len, n.start - kept.back().start);
    }
    kept.push_back(n);
  }
  std::stable_sort(kept.begin(), kept.end(), [](const Note& a, const Note& b) { return a.start != b.start ? a.start < b.start : a.pitch < b.pitch; });
  if (kept.size() > size_t(kMaxNotes))
    kept.resize(size_t(kMaxNotes));
  return kept;
}

// "0,16,0,100;16,16,8,100,5": the last is the chance, left out when it always plays
inline std::string notes_text(const std::vector<Note>& v)
{
  std::string s;
  for (const auto& n : v)
    s += (s.empty() ? "" : ";") + std::to_string(n.start) + "," + std::to_string(n.len) + "," + std::to_string(n.pitch) + "," + std::to_string(n.vel) + (n.chance < 10 ? "," + std::to_string(n.chance) : "");
  return s;
}

inline std::vector<Note> notes_from_text(const std::string& s)
{
  std::vector<Note> out;
  const char* p = s.c_str();
  while (*p && out.size() < 1024)
  {
    int f[5] = {0, 1, 0, 100, 10};
    for (int k = 0; k < 5 && *p && *p != ';'; ++k)
    {
      char* e = nullptr;
      const long v = std::strtol(p, &e, 10);
      if (e == p)
        break;
      f[k] = int(std::clamp(v, -1000L, 1000L));
      p = *e == ',' ? e + 1 : e;
    }
    while (*p && *p != ';')
      ++p;
    if (*p == ';')
      ++p;
    out.push_back({f[0], f[1], f[2], f[3], f[4]});
  }
  return out;
}

// ---------------------------------------------------------------------------
// Scales, as the semitones they use

struct ScaleDef
{
  const char* name;
  int n;
  int t[12];
};

inline constexpr ScaleDef kScales[] = {
    {"Major", 7, {0, 2, 4, 5, 7, 9, 11}},          {"Minor", 7, {0, 2, 3, 5, 7, 8, 10}},
    {"Minor pentatonic", 5, {0, 3, 5, 7, 10}},     {"Major pentatonic", 5, {0, 2, 4, 7, 9}},
    {"Blues", 6, {0, 3, 5, 6, 7, 10}},             {"Dorian", 7, {0, 2, 3, 5, 7, 9, 10}},
    {"Mixolydian", 7, {0, 2, 4, 5, 7, 9, 10}},     {"Harmonic minor", 7, {0, 2, 3, 5, 7, 8, 11}},
    {"All notes", 12, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}}};
constexpr int kScaleCount = int(sizeof(kScales) / sizeof(kScales[0]));

// A note moved from one scale to another: the same step of the scale when both have as many, else
// the nearest note the new one has.
inline int rescale(int pitch, int from, int to)
{
  const ScaleDef& a = kScales[std::clamp(from, 0, kScaleCount - 1)];
  const ScaleDef& b = kScales[std::clamp(to, 0, kScaleCount - 1)];
  const int oct = pitch / 12, pc = pitch % 12;
  if (a.n == b.n)
    for (int i = 0; i < a.n; ++i)
      if (a.t[i] == pc)
        return std::min(oct * 12 + b.t[i], kTopNote);
  int best = pitch, gap = 99;
  for (int o = 0; o <= 2; ++o)
    for (int i = 0; i < b.n; ++i)
    {
      const int c = o * 12 + b.t[i];
      if (c <= kTopNote && std::abs(c - pitch) < gap)
      {
        gap = std::abs(c - pitch);
        best = c;
      }
    }
  return best;
}

// ---------------------------------------------------------------------------
// The built-in sounds and loops

struct Sound
{
  std::string group, name;
  double v[kFields] = {}; // where is_sound
  bool user = false;
  std::string file;
};

struct Loop
{
  std::string group, name;
  int key = -1; // the player's own loops keep their key; the built-in ones play in the one set
  int scale = 1;
  double v[kFields] = {}; // where is_loop
  std::vector<Note> notes;
  int bars() const { return int(v[Bars]); }
  bool user = false;
  std::string file;
};

struct SoundDef
{
  const char *group, *name, *text;
};
struct LoopDef
{
  const char *group, *name;
  int scale, bars, arp, arp_rate;
  const char* notes;
  const char* more = ""; // other settings of the loop's, as in SoundDef
};

// Only what differs from kDefs. `trim` evens out how loud they are (synth_test prints it).
inline constexpr SoundDef kSounds[] = {
    {"Pads", "Warm pad", "shape 2 shape2 2 mix2 .8 spread .55 sub .25 cutoff 1100 reso .12 sweep .15 sweep_time 2.5 attack .5 decay 2 sustain .85 release 1.4 move_rate 1 move_filter .18 chorus .5 reverb .4 trim -5.6"},
    {"Pads", "String machine", "shape 2 shape2 2 mix2 .7 tune2 12 spread .45 cutoff 5200 reso .05 attack .28 decay 1.5 sustain .9 release .9 chorus .9 reverb .3 trim -7.3"},
    {"Pads", "Glass", "octave 1 shape 0 shape2 1 mix2 .5 tune2 12 spread .25 cutoff 7000 reso .1 attack .35 decay 3 sustain .6 release 2.2 move_rate 2 move_volume .15 chorus .4 delay .35 delay_time 2 reverb .6 trim -10.3"},
    {"Pads", "Dark drone", "octave -1 shape 2.4 shape2 2 mix2 .8 tune2 -12 spread .6 sub .4 noise .06 cutoff 420 reso .3 attack 1.2 decay 3 sustain 1 release 2.5 move_rate 0 move_filter .45 drive .25 reverb .55 trim -8.3"},
    {"Pads", "Moving strings", "shape 3 shape2 2 mix2 .6 fine2 7 width .4 spread .6 copies 5 cutoff 3400 reso .05 attack .45 decay 2 sustain .9 release 1.3 move_rate 1 move_width .7 chorus .6 reverb .4 reverb_size .65 treble 2 trim -8.5"},
    {"Pads", "Tape choir", "shape 2 shape2 1 mix2 .7 tune2 12 fine2 -9 spread .5 filter 1 cutoff 900 reso .28 track .2 noise .05 attack .6 decay 2 sustain .9 release 1.8 move_rate 1 move_pitch .1 move_filter .12 chorus .7 chorus_rate .35 chorus_depth .8 reverb .55 reverb_size .7 reverb_tone .35 trim -9.7"},
    {"Pads", "Opening sky", "shape 2 shape2 2 mix2 .8 tune2 7 spread .7 copies 7 cutoff 380 reso .22 sweep .6 sweep_attack 1.8 sweep_time 3 sweep_sustain .55 attack .7 decay 2.5 sustain .9 release 2.4 phaser .5 phaser_rate .12 delay .25 delay_time 3 feedback .5 reverb .6 reverb_size .8 low_cut 90 trim -7.6"},
    {"Keys", "Soft keys", "shape .25 shape2 0 mix2 .3 tune2 12 cutoff 2600 reso .05 sweep .25 sweep_time .5 attack .004 decay 1.1 sustain .25 release .35 move_rate 4 move_volume .18 drive .12 chorus .3 reverb .22 trim -4.7"},
    {"Keys", "Organ", "shape 0 shape2 0 mix2 .8 tune2 12 sub .7 cutoff 9000 attack .006 decay .1 sustain 1 release .08 move_rate 5 move_pitch .22 move_volume .15 drive .3 chorus .55 reverb .2 trim -14.8"},
    {"Keys", "Bells", "octave 1 shape 0 shape2 0 mix2 .55 tune2 19 cutoff 12000 attack .001 decay 1.4 sustain 0 release 1.4 chorus .2 delay .3 delay_time 2 reverb .5 trim -4.8"},
    {"Keys", "Electric piano", "shape 0 shape2 0 mix2 0 tune2 12 fm .34 cutoff 7000 reso .02 track .5 vel_filter .4 attack .002 decay 1.8 sustain .08 release .4 move_rate 4 move_pan .4 drive .1 chorus .35 reverb .2 bass 2 trim -4.6"},
    {"Keys", "Clav", "shape 3 width .22 filter 1 cutoff 1500 reso .3 sweep .35 sweep_time .15 vel_filter .5 attack .001 decay .55 sustain .15 release .05 drive .25 phaser .35 phaser_rate .4 trim -1.5"},
    {"Keys", "Glass bells", "octave 1 shape 0 shape2 0 tune2 19 fine2 4 fm .42 cutoff 14000 attack .001 decay 2.4 sustain 0 release 2 vel_filter .3 delay .25 delay_time 2 feedback .45 reverb .5 reverb_size .7 trim -8.6"},
    {"Bass", "Round bass", "octave -1 shape 1.4 shape2 2 mix2 .25 sub .6 cutoff 480 reso .15 sweep .35 sweep_time .25 attack .003 decay .5 sustain .65 release .09 drive .2 mono 1 trim -4.2"},
    {"Bass", "Acid", "octave -1 shape 2 cutoff 260 reso .82 sweep .62 sweep_time .22 attack .002 decay .4 sustain .6 release .05 drive .5 mono 1 glide .06 delay .18 delay_time 2 trim -10.0"},
    {"Bass", "Growl", "octave -1 shape 2.6 shape2 2 mix2 .9 spread .35 sub .5 cutoff 520 reso .45 sweep .3 sweep_time .3 attack .003 decay .5 sustain .8 release .08 move_rate 5 move_filter .35 drive .7 mono 1 trim -12.3"},
    {"Bass", "Pluck bass", "octave -1 shape 3 shape2 2 mix2 .4 sub .4 cutoff 300 reso .3 sweep .6 sweep_time .12 attack .001 decay .22 sustain .1 release .08 drive .3 trim -0.1"},
    {"Bass", "Reese", "octave -1 shape 2 shape2 2 mix2 1 fine2 18 spread .55 copies 5 sub .4 cutoff 620 reso .2 track .2 attack .006 decay .5 sustain 1 release .12 move_rate 2 move_filter .25 drive .45 mono 1 glide .05 stereo .7 trim -9.4"},
    {"Bass", "Deep sub", "octave -1 shape 0 shape2 1 mix2 .25 sub .5 cutoff 900 reso 0 attack .004 decay .6 sustain .85 release .1 drive .35 mono 1 glide .03 stereo 0 bass 2 trim -12.8"},
    {"Bass", "Rubber", "octave -1 shape 3 width .3 shape2 0 mix2 .5 tune2 -12 cutoff 420 reso .4 sweep .45 sweep_time .18 vel_filter .4 attack .002 decay .35 sustain .3 release .08 drive .3 mono 1 glide .04 trim -5.1"},
    {"Bass", "FM bass", "octave -1 shape 0 shape2 0 tune2 0 fm .55 sub .3 cutoff 3200 reso .05 sweep .3 sweep_time .2 attack .001 decay .4 sustain .4 release .08 drive .3 drive_type 1 mono 1 trim -8.6"},
    {"Leads", "Fat saws", "shape 2 shape2 2 mix2 .9 tune2 -12 spread .7 cutoff 6500 reso .1 sweep .2 sweep_time .6 attack .008 decay .6 sustain .8 release .25 chorus .25 delay .28 delay_time 3 reverb .25 trim -1.8"},
    {"Leads", "Square lead", "octave 1 shape 3 shape2 3 mix2 .4 spread .1 cutoff 3400 reso .2 sweep .25 sweep_time .3 attack .004 decay .4 sustain .7 release .15 mono 1 glide .07 move_rate 5 move_pitch .25 delay .32 delay_time 2 reverb .2 trim -3.8"},
    {"Leads", "Whistle", "octave 1 shape 0 shape2 1 mix2 .2 noise .05 cutoff 4500 attack .05 decay .5 sustain .85 release .2 mono 1 glide .11 move_rate 5 move_pitch .3 delay .3 delay_time 3 reverb .45 trim -6.8"},
    {"Leads", "Supersaw", "shape 2 shape2 2 mix2 .6 tune2 12 spread .8 copies 7 cutoff 9500 reso .05 sweep .15 sweep_time .5 attack .006 decay .6 sustain .85 release .35 chorus .2 delay .25 delay_time 2 reverb .35 low_cut 140 treble 2 trim -3.0"},
    {"Leads", "Soft brass", "shape 2 shape2 2 mix2 .7 fine2 8 spread .2 cutoff 700 reso .08 sweep .5 sweep_attack .09 sweep_time .5 sweep_sustain .45 vel_filter .3 attack .05 decay .5 sustain .85 release .2 move_rate 5 move_pitch .12 move_fade .7 chorus .25 reverb .3 trim -0.5"},
    {"Leads", "Folded", "octave 1 shape 1 shape2 0 mix2 .3 tune2 7 cutoff 5200 reso .15 attack .004 decay .5 sustain .75 release .15 mono 1 glide .08 drive .6 drive_type 2 move_rate 5 move_pitch .2 move_fade .5 delay .3 delay_time 2 feedback .5 delay_tone .7 reverb .25 trim -15.1"},
    {"Leads", "8-bit", "octave 1 shape 3 width .25 cutoff 16000 attack .001 decay .3 sustain .6 release .04 mono 1 drive .45 drive_type 3 move_rate 6 move_pitch .15 move_fade .3 delay .15 delay_time 1 stereo .5 trim -2.5"},
    {"Plucks", "Pluck", "shape 2 shape2 3 mix2 .5 tune2 12 spread .2 cutoff 700 reso .25 sweep .7 sweep_time .16 attack .001 decay .3 sustain .05 release .25 delay .4 delay_time 2 reverb .3 trim 4.5"},
    {"Plucks", "Music box", "octave 2 shape 0 shape2 1 mix2 .3 tune2 12 cutoff 9000 attack .001 decay .5 sustain 0 release .5 delay .25 delay_time 3 reverb .5 trim -3.6"},
    {"Plucks", "Arcade", "octave 1 shape 3 cutoff 14000 attack .001 decay .12 sustain .35 release .03 delay .2 delay_time 1 trim 0.4"},
    {"Plucks", "Kalimba", "octave 1 shape 0 shape2 0 tune2 24 fm .18 mix2 .12 cutoff 5200 track .6 vel_filter .4 attack .001 decay .45 sustain 0 release .4 delay .2 delay_time 2 reverb .3 bass 3 trim -2.1"},
    {"Plucks", "Metal", "octave 1 shape 0 shape2 0 tune2 7 fine2 -23 ring .9 cutoff 9000 attack .001 decay .7 sustain 0 release .6 delay .35 delay_time 2 feedback .55 reverb .45 trim -4.4"},
    {"Plucks", "Bouncing", "shape 2.5 shape2 3 mix2 .4 spread .25 cutoff 480 reso .35 sweep .65 sweep_time .12 vel_filter .4 attack .001 decay .22 sustain 0 release .2 delay .55 delay_time 2 feedback .68 delay_tone .6 reverb .3 low_cut 110 trim 11.3"},
    {"Moving", "Wobble", "octave -1 shape 2 shape2 3 mix2 .7 spread .3 sub .5 cutoff 650 reso .55 attack .004 decay .5 sustain 1 release .1 move_rate 5 move_filter .8 drive .55 mono 1 trim -11.7"},
    {"Moving", "Pulsing", "shape 2 shape2 2 mix2 .8 tune2 12 spread .5 cutoff 2600 reso .2 attack .01 decay .5 sustain 1 release .3 move_rate 5 move_volume .95 chorus .3 delay .35 delay_time 2 reverb .35 trim -4.1"},
    {"Moving", "Slow sweep", "shape 2 shape2 2 mix2 .9 spread .6 cutoff 1400 reso .6 attack .1 decay 1 sustain 1 release .8 move_rate 0 move_filter .75 chorus .5 delay .25 delay_time 2 reverb .4 trim -7.9"},
    {"Moving", "Random steps", "shape 2 shape2 3 mix2 .5 tune2 12 spread .3 cutoff 900 reso .6 attack .004 decay .4 sustain .9 release .2 move_rate 7 move_shape 4 move_filter .7 move2_rate 5 move2_shape 4 move2_to 3 move2_amount .6 delay .35 delay_time 2 reverb .3 trim -5.7"},
    {"Moving", "Gate machine", "shape 2 shape2 2 mix2 .8 tune2 7 spread .6 copies 5 cutoff 3800 reso .12 attack .02 decay .5 sustain 1 release .3 move_rate 5 move_shape 3 move_volume 1 move2_rate 1 move2_to 0 move2_amount .5 delay .3 delay_time 2 reverb .4 trim -5.0"},
    {"Moving", "Talking", "octave -1 shape 2 shape2 3 mix2 .5 filter 1 cutoff 700 reso .72 track .1 attack .01 decay .5 sustain 1 release .15 move_rate 4 move_shape 1 move_filter .55 move2_rate 2 move2_to 4 move2_amount .7 width .35 drive .5 mono 1 glide .06 trim -12.1"},
};

// Notes: "step+length:pitches", with ' after the length for a hard one, ~ for one that is left out
// some of the times round, and , between pitches.
inline constexpr LoopDef kLoops[] = {
    {"Chords", "Four chords", 1, 4, 0, 3, "0+16:0,7,12,15 16+16:8,12,15,20 32+16:3,10,15,19 48+16:10,14,17,22"},
    {"Chords", "Pop song", 0, 4, 0, 3, "0+16:0,7,12,16 16+16:7,11,14,19 32+16:9,12,16,21 48+16:5,9,12,17"},
    {"Chords", "Two chords", 1, 2, 0, 3, "0+16:0,7,12,15 16+16:5,8,12,17"},
    {"Chords", "Offbeats", 1, 2, 0, 3, "2+2:7,12,15 6+2:7,12,15 10+2:7,12,15 14+2:7,12,15 18+2:8,12,17 22+2:8,12,17 26+2:7,10,14 30+2:7,10,14"},
    {"Chords", "House stabs", 1, 2, 0, 3, "0+2':0,7,10,15 3+1:0,7,10,15 6+2':0,7,10,15 11+2:0,7,10,15 16+2':5,8,12,15 19+1:5,8,12,15 22+2':3,7,10,14 27+3:3,7,10,14"},
    {"Chords", "Long road", 1, 8, 0, 3, "0+32:0,7,12,15 32+32:8,12,15,19 64+32:3,10,14,19 96+16:5,8,12,17 112+16:7,10,14,17"},
    {"Chords", "Late night", 5, 4, 0, 3, "0+14:0,10,14,15,19 16+14:5,9,15,19 32+14:0,10,14,15,19 46+2:5,9,15 48+14:5,9,15,21", "human .3"},
    {"Chords", "Rock steady", 6, 2, 0, 3, "0+3':0,7,16 4+2:0,7,16 8+4:5,12,17 14+2':10,14,17 16+3':0,7,16 20+2:0,7,16 24+4:5,12,17 28+4:7,14,19", "human .15"},
    {"Bass", "Root eighths", 1, 4, 0, 3, "0+2':0 2+2:0 4+2:0 6+2:0 8+2':0 10+2:0 12+2:0 14+2:0 16+2':8 18+2:8 20+2:8 22+2:8 24+2':8 26+2:8 28+2:8 30+2:8 32+2':3 34+2:3 36+2:3 38+2:3 40+2':3 42+2:3 44+2:3 46+2:3 48+2':10 50+2:10 52+2:10 54+2:10 56+2':10 58+2:10 60+2:10 62+2:10"},
    {"Bass", "Octaves", 1, 2, 0, 3, "0+2':0 2+2:12 4+2:0 6+2:12 8+2:0 10+2:12 12+2:0 14+2:12 16+2':5 18+2:17 20+2:5 22+2:17 24+2:7 26+2:19 28+2:10 30+2:22"},
    {"Bass", "Acid line", 1, 1, 0, 3, "0+1':0 2+1:0 3+2:12 5+1:0 6+2':3 8+1:0 10+2:10 11+2:12 13+1:7 14+2':0"},
    {"Bass", "Funky", 2, 2, 0, 3, "0+3':0 3+1:0 6+1:10 7+2':12 10+1:0 12+2:3 14+2:5 16+3':0 19+1:0 22+1:10 23+2':12 26+1:7 27+1:5 28+2:3 30+2:0"},
    {"Bass", "Pop bass", 0, 4, 0, 3, "0+6':0 6+2:0 8+4:0 12+4:7 16+6':7 22+2:7 24+4:7 28+4:5 32+6':9 38+2:9 40+4:9 44+4:7 48+6':5 54+2:5 56+4:5 60+2:7 62+2:11"},
    {"Bass", "Dub bass", 1, 2, 0, 3, "0+3':0 4+2:0 7+1:3 10+4':0 16+3':5 20+2:5 23+1:8 26+3':7 29+3:10", "human .2"},
    {"Bass", "Half time", 1, 8, 0, 3, "0+12':0 14+2:0 16+12:0 28+4:7 32+12':8 46+2:8 48+12:8 60+4:3 64+12':3 78+2:3 80+12:3 92+4:10 96+14':5 112+14':7"},
    {"Riffs", "Climb", 1, 1, 0, 3, "0+1':0 1+1:3 2+1:7 3+1:12 4+1':3 5+1:7 6+1:12 7+1:15 8+1':7 9+1:12 10+1:15 11+1:19 12+1':12 13+1:15 14+1:12 15+1:7"},
    {"Riffs", "Night drive", 1, 4, 0, 3, "0+2':0 2+2:12 4+2:7 6+2:12 8+2:15 10+2:12 12+2:7 14+2:12 16+2':8 18+2:12 20+2:8 22+2:12 24+2:15 26+2:12 28+2:8 30+2:12 32+2':3 34+2:15 36+2:10 38+2:15 40+2:19 42+2:15 44+2:10 46+2:15 48+2':10 50+2:14 52+2:10 54+2:14 56+2:17 58+2:14 60+2:10 62+2:14"},
    {"Riffs", "Hook", 2, 2, 0, 3, "0+3':12 3+3:15 6+2:12 8+4:10 12+4:7 16+3':12 19+3:15 22+2:17 24+6:15 30+2:10"},
    {"Riffs", "Bright arpeggio", 1, 4, 1, 3, "0+16:0,3,7 16+16:8,12,15 32+16:3,7,10 48+16:10,14,17"},
    {"Riffs", "Up and down", 0, 4, 3, 1, "0+16:0,4,7 16+16:9,12,16 32+16:5,9,12 48+16:7,11,14"},
    {"Riffs", "Pop bells", 0, 4, 0, 3, "0+2':12 6+2:16 12+2:19 16+2':14 22+2:19 28+2:23 32+2':12 38+2:16 44+2:21 48+2':12 54+2:17 60+2:21"},
    {"Riffs", "Falling stars", 1, 8, 0, 3, "0+4:24 10+4~:19 20+4:22 26+4~:15 32+4:24 42+4~:20 52+4:19 58+4~:12 64+4:22 74+4~:19 84+4:15 90+4~:14 96+4:20 106+4:17 112+4:22 122+4:19", "human .35"},
    {"Riffs", "Two bar hook", 1, 2, 0, 3, "0+2':12 3+2:15 6+2:19 10+4:17 16+2':12 19+2:15 22+2:20 26+3:19 29+3:15"},
    {"Riffs", "Wide climb", 1, 4, 1, 3, "0+16:0,3,7 16+16:8,12,15 32+16:3,7,10 48+16:10,14,17", "arp_octaves 3 gate .5"},
    {"Riffs", "Chord pulse", 1, 4, 5, 1, "0+16:7,12,15 16+16:8,12,15 32+16:7,10,15 48+16:10,14,17", "gate .45"},
    {"Beds", "One note", 1, 1, 0, 3, "0+16:0,12"},
    {"Beds", "Open fifth", 1, 4, 0, 3, "0+64:0,7,12"},
    {"Beds", "Heartbeat", 1, 1, 0, 3, "0+2':0 3+2:0 8+2':0 11+2:0"},
    {"Beds", "Slow swell", 1, 8, 0, 3, "0+64:0,7,15 64+64:3,8,15"},
};


// Whole ideas, a part each: a sound and a loop by name, the part's volume and its place.
struct SetDef
{
  const char *group, *name;
  struct
  {
    const char *sound, *loop;
    double volume, pan;
  } part[kParts];
};

inline constexpr SetDef kSets[] = {
    {"Synthwave", "Night drive", {{"Warm pad", "Four chords", -3, 0}, {"Round bass", "Root eighths", 0, 0}, {"Pluck", "Night drive", -3, 0}}},
    {"Synthwave", "Neon", {{"Moving strings", "Four chords", -5, 0}, {"Reese", "Root eighths", -2, 0}, {"Arcade", "Bright arpeggio", -7, 0.2}}},
    {"Pop", "Sunday", {{"Electric piano", "Pop song", 0, 0}, {"Deep sub", "Pop bass", 0, 0}, {"Kalimba", "Pop bells", -4, 0.15}}},
    {"Pop", "Stadium", {{"Supersaw", "Pop song", -3, 0}, {"Rubber", "Pop bass", 0, 0}, {"Glass bells", "Pop bells", -7, 0}}},
    {"Club", "House party", {{"Clav", "House stabs", -2, 0}, {"Pluck bass", "Octaves", 0, 0}, {"Soft brass", "Two bar hook", -6, 0}}},
    {"Club", "Acid room", {{"Acid", "Acid line", 0, 0}, {"Tape choir", "One note", -9, 0}, {"Metal", "Climb", -13, -0.2}}},
    {"Mellow", "Dub", {{"Organ", "Offbeats", -3, 0}, {"Deep sub", "Dub bass", 0, 0}, {"Bouncing", "Two bar hook", -10, 0.2}}},
    {"Film", "Long road", {{"Opening sky", "Long road", -2, 0}, {"Deep sub", "Half time", -2, 0}, {"Glass bells", "Falling stars", -8, 0.15}}},
    {"Film", "Machines", {{"Gate machine", "Four chords", -5, 0}, {"Growl", "Heartbeat", -2, 0}, {"Random steps", "Wide climb", -11, 0}}},
};

// "key value key value": the settings `want` names, put into `v`.
template <class Want>
inline void read_settings(const std::string& t, double* v, bool* has, Want want)
{
  size_t at = 0;
  while (at < t.size())
  {
    const size_t a = t.find(' ', at);
    if (a == std::string::npos)
      break;
    const size_t b = std::min(t.find(' ', a + 1), t.size());
    for (int f = 0; f < kFields; ++f)
      if (want(f) && t.compare(at, a - at, kDefs[f].key) == 0)
      {
        v[f] = tidy(f, std::atof(t.substr(a + 1, b - a - 1).c_str()));
        has[f] = true;
      }
    at = b + 1;
  }
}

inline Sound sound_from(const SoundDef& d)
{
  Sound s;
  s.group = d.group;
  s.name = d.name;
  bool has[kFields] = {};
  for (int f = 0; f < kFields; ++f)
    s.v[f] = kDefs[f].def;
  read_settings(d.text, s.v, has, is_sound);
  fill_in(s.v, has);
  return s;
}

inline Loop loop_from(const LoopDef& d)
{
  Loop l;
  l.group = d.group;
  l.name = d.name;
  l.scale = d.scale;
  bool has[kFields] = {};
  for (int f = 0; f < kFields; ++f)
    l.v[f] = kDefs[f].def;
  l.v[Bars] = d.bars;
  l.v[Arp] = d.arp;
  l.v[ArpRate] = d.arp_rate;
  read_settings(d.more, l.v, has, is_loop);
  const char* p = d.notes;
  while (*p)
  {
    char* e = nullptr;
    const int start = int(std::strtol(p, &e, 10));
    const int len = int(std::strtol(e + 1, &e, 10));
    int vel = 96, chance = 10;
    // ' plays it harder, ~ only some of the times round.
    for (; *e == '\'' || *e == '~'; ++e)
      if (*e == '~')
        chance = 6;
      else
        vel = 120;
    do
      l.notes.push_back({start, len, int(std::strtol(e + 1, &e, 10)), vel, chance});
    while (*e == ',');
    p = e;
    while (*p == ' ')
      ++p;
  }
  l.notes = tidy_notes(l.notes, l.bars() * 16);
  return l;
}

inline nlohmann::json sound_json(const Sound& s)
{
  nlohmann::json j;
  j["format"] = "namblood-synth-sound";
  j["name"] = s.name;
  for (int f = 0; f < kFields; ++f)
    if (is_sound(f))
      j["settings"][kDefs[f].key] = s.v[f];
  return j;
}

inline bool sound_from_json(const nlohmann::json& j, Sound& s)
{
  if (!j.is_object() || !j.contains("settings") || !j["settings"].is_object())
    return false;
  s.name = j.contains("name") && j["name"].is_string() ? j["name"].get<std::string>() : "Sound";
  bool has[kFields] = {};
  for (int f = 0; f < kFields; ++f)
  {
    s.v[f] = kDefs[f].def;
    if (!is_sound(f))
      continue;
    if (const auto it = j["settings"].find(kDefs[f].key); it != j["settings"].end() && it->is_number())
    {
      s.v[f] = tidy(f, it->get<double>());
      has[f] = true;
    }
  }
  fill_in(s.v, has);
  return true;
}

inline nlohmann::json loop_json(const Loop& l)
{
  nlohmann::json j;
  j["format"] = "namblood-synth-loop";
  j["name"] = l.name;
  if (l.key >= 0)
    j["key"] = l.key;
  j["scale"] = kScales[std::clamp(l.scale, 0, kScaleCount - 1)].name;
  for (int f = 0; f < kFields; ++f)
    if (is_loop(f))
      j[kDefs[f].key] = l.v[f];
  j["notes"] = notes_text(l.notes);
  return j;
}

inline int scale_from_json(const nlohmann::json& j)
{
  if (j.contains("scale") && j["scale"].is_string())
    for (int i = 0; i < kScaleCount; ++i)
      if (j["scale"].get<std::string>() == kScales[i].name)
        return i;
  return 1;
}

inline bool loop_from_json(const nlohmann::json& j, Loop& l)
{
  if (!j.is_object() || !j.contains("notes") || !j["notes"].is_string())
    return false;
  l.name = j.contains("name") && j["name"].is_string() ? j["name"].get<std::string>() : "Loop";
  l.key = j.contains("key") && j["key"].is_number() ? int(tidy(Key, j["key"].get<double>())) : -1;
  l.scale = scale_from_json(j);
  for (int f = 0; f < kFields; ++f)
  {
    l.v[f] = kDefs[f].def;
    if (is_loop(f) && j.contains(kDefs[f].key) && j[kDefs[f].key].is_number())
      l.v[f] = tidy(f, j[kDefs[f].key].get<double>());
  }
  l.notes = tidy_notes(notes_from_text(j["notes"].get<std::string>()), l.bars() * 16);
  return true;
}

// All the parts at once.
struct Set
{
  std::string group, name;
  int key = -1;
  struct
  {
    Sound sound;
    Loop loop;
    double mix[kFields] = {}; // where is_mix
  } part[kParts];
  bool user = false;
  std::string file;
};

inline Set set_from(const SetDef& d)
{
  Set s;
  s.group = d.group;
  s.name = d.name;
  for (int k = 0; k < kParts; ++k)
  {
    for (const auto& x : kSounds)
      if (std::strcmp(x.name, d.part[k].sound) == 0)
        s.part[k].sound = sound_from(x);
    for (const auto& x : kLoops)
      if (std::strcmp(x.name, d.part[k].loop) == 0)
        s.part[k].loop = loop_from(x);
    for (int f = 0; f < kFields; ++f)
      s.part[k].mix[f] = kDefs[f].def;
    s.part[k].mix[Volume] = d.part[k].volume;
    s.part[k].mix[Pan] = d.part[k].pan;
    s.part[k].mix[On] = 1;
  }
  return s;
}

inline nlohmann::json set_json(const Set& s)
{
  nlohmann::json j;
  j["format"] = "namblood-synth-set";
  j["name"] = s.name;
  if (s.key >= 0)
    j["key"] = s.key;
  j["parts"] = nlohmann::json::array();
  for (const auto& p : s.part)
  {
    nlohmann::json q = {{"sound", sound_json(p.sound)}, {"loop", loop_json(p.loop)}};
    for (int f = 0; f < kFields; ++f)
      if (is_mix(f))
        q[kDefs[f].key] = p.mix[f];
    j["parts"].push_back(q);
  }
  return j;
}

inline bool set_from_json(const nlohmann::json& j, Set& s)
{
  if (!j.is_object() || !j.contains("parts") || !j["parts"].is_array() || j["parts"].empty())
    return false;
  s.name = j.contains("name") && j["name"].is_string() ? j["name"].get<std::string>() : "Set";
  s.key = j.contains("key") && j["key"].is_number() ? int(tidy(Key, j["key"].get<double>())) : -1;
  for (int k = 0; k < kParts; ++k)
  {
    auto& p = s.part[k];
    for (int f = 0; f < kFields; ++f)
      p.mix[f] = kDefs[f].def;
    p.mix[On] = k == 0;
    p.sound = sound_from(kSounds[0]);
    p.loop = Loop{};
    for (int f = 0; f < kFields; ++f)
      p.loop.v[f] = kDefs[f].def;
    if (size_t(k) >= j["parts"].size())
      continue;
    const auto& q = j["parts"][size_t(k)];
    if (!q.is_object() || !q.contains("sound") || !q.contains("loop") || !sound_from_json(q["sound"], p.sound) || !loop_from_json(q["loop"], p.loop))
      return false;
    for (int f = 0; f < kFields; ++f)
      if (is_mix(f) && q.contains(kDefs[f].key) && q[kDefs[f].key].is_number())
        p.mix[f] = tidy(f, q[kDefs[f].key].get<double>());
  }
  return true;
}

// ---------------------------------------------------------------------------
// Surprise me: a new sound, or new notes in the same scale

struct Dice
{
  uint32_t s;
  double real()
  {
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return double(s & 0xffffff) / double(0x1000000);
  }
  int below(int n) { return std::min(int(real() * n), n - 1); }
};

// One of the built-in sounds, with some of another's settings and a few turned at random: it stays
// something that was made to be listened to.
inline Sound random_sound(uint32_t seed)
{
  Dice d{seed | 1u};
  const int n = int(sizeof(kSounds) / sizeof(kSounds[0]));
  Sound a = sound_from(kSounds[d.below(n)]);
  const Sound b = sound_from(kSounds[d.below(n)]), c = sound_from(kSounds[d.below(n)]);
  for (int f : {Shape1, Shape2, Mix2, Tune2, Spread, Fine2, Width, Fm, Ring, Copies})
    a.v[f] = b.v[f];
  for (int f : {LRate, LFilter, LPitch, LVolume, LShape, LFade, LPan, LWidth, M2Rate, M2Shape, M2To, M2Amount, Chorus, ChRate, ChDepth,
                Delay, DTime, Feedback, DTone, DWidth, Reverb, RSize, RTone, Phaser, PhRate})
    a.v[f] = c.v[f];
  a.v[LPitch] = std::min(a.v[LPitch], 0.3);
  a.v[Cutoff] = std::clamp(a.v[Cutoff] * std::pow(2.0, d.real() * 2 - 1), 200.0, 14000.0);
  a.v[Reso] = std::clamp(a.v[Reso] + 0.4 * d.real() - 0.15, 0.0, 0.85);
  a.v[FEnv] = std::clamp(a.v[FEnv] + 0.5 * d.real() - 0.2, -0.3, 0.8);
  a.v[Shape1] = std::clamp(a.v[Shape1] + 1.2 * d.real() - 0.6, 0.0, 3.0);
  // About as loud as the two it is made from.
  a.v[Trim] = 0.5 * (a.v[Trim] + b.v[Trim]);
  static const char* first[] = {"Red", "Night", "Glass", "Dust", "Neon", "Velvet", "Iron", "Salt", "Ember", "Tide", "Static", "Moss"};
  static const char* last[] = {"engine", "choir", "wire", "garden", "signal", "motor", "lantern", "river", "ghost", "machine", "bloom", "harbor"};
  a.group = "";
  a.name = std::string(first[d.below(12)]) + " " + last[d.below(12)];
  return a;
}

// Chords, a bass line or a riff on the steps of `scale`.
inline std::vector<Note> random_notes(uint32_t seed, int scale, int bars)
{
  Dice d{seed | 1u};
  const ScaleDef& sc = kScales[std::clamp(scale, 0, kScaleCount - 1)];
  const auto pitch = [&](int step) { return sc.t[((step % sc.n) + sc.n) % sc.n] + 12 * (step / sc.n); };
  const auto fit = [&](int p) {
    while (p > kTopNote)
      p -= 12;
    return p;
  };
  std::vector<Note> v;
  const int kind = d.below(3);
  int roots[4] = {0, d.below(sc.n), d.below(sc.n), d.below(sc.n)};
  // A rhythm of its own for one bar, kept through the loop so it sounds like one idea.
  std::vector<std::pair<int, int>> beat;
  for (int s = 0; s < 16;)
  {
    static const int lens[] = {1, 2, 2, 3, 4};
    const int len = std::min(lens[d.below(5)], 16 - s);
    if (s == 0 || d.real() < 0.78)
      beat.push_back({s, len});
    s += len;
  }
  std::vector<int> tune;
  int at = sc.n;
  for (size_t i = 0; i < beat.size(); ++i)
  {
    tune.push_back(at);
    at = std::clamp(at + d.below(5) - 2, 0, 2 * sc.n);
  }
  for (int b = 0; b < bars; ++b)
  {
    const int root = roots[b % 4];
    if (kind == 0)
    {
      const int hits = 1 + d.below(2);
      for (int h = 0; h < hits; ++h)
        for (int k : {0, 2, 4, 7})
          v.push_back({b * 16 + h * 8, 16 / hits, fit(pitch(root + (sc.n == 5 && k == 4 ? 3 : k))), 96});
    }
    else
      for (size_t i = 0; i < beat.size(); ++i)
      {
        // The last bar ends differently.
        int step = kind == 1 ? root + (d.real() < 0.25 ? sc.n : d.real() < 0.3 ? 4 : 0) : tune[i];
        if (kind == 2 && b == bars - 1 && b > 0 && i + 2 >= beat.size())
          step = std::clamp(step + d.below(5) - 2, 0, 2 * sc.n);
        v.push_back({b * 16 + beat[i].first, beat[i].second, fit(pitch(step)), beat[i].first % 4 == 0 ? 116 : 92});
      }
  }
  return tidy_notes(v, bars * 16);
}


// ---------------------------------------------------------------------------
// The sound

constexpr int kVoices = 12;
constexpr int kCopies = 7;
constexpr int kChunk = 16; // frames between looks at the notes and the knobs

// Beats for each choice of a slow wave's rate, the echo's time and the arpeggio's.
inline constexpr double kMoveBeats[8] = {16, 8, 4, 2, 1, 0.5, 1.0 / 3.0, 0.25};
inline constexpr double kEchoBeats[5] = {0.25, 0.5, 0.75, 1, 2};
inline constexpr double kArpBeats[4] = {1, 0.5, 1.0 / 3.0, 0.25};
constexpr double kTau = 6.283185307179586;

// Rounds off the corner of a wave that jumps, so it doesn't ring with false notes.
inline double blep(double t, double dt)
{
  if (t < dt)
  {
    t /= dt;
    return t + t - t * t - 1.0;
  }
  if (t > 1.0 - dt)
  {
    t = (t - 1.0) / dt;
    return t * t + t + t + 1.0;
  }
  return 0.0;
}

// One of the four plain waves: sine, triangle, saw, square (up for `width` of the time), about as
// loud as each other.
inline double plain(int w, double p, double dt, double width)
{
  switch (w)
  {
    case 0: return std::sin(kTau * p);
    case 1: return p < 0.25 ? 4 * p : p < 0.75 ? 2 - 4 * p : 4 * p - 4;
    case 2: return 0.62 * (2 * p - 1 - blep(p, dt));
    default:
    {
      double q = p + 1.0 - width;
      q -= q >= 1.0;
      return 0.5 * ((p < width ? 1.0 : -1.0) + blep(p, dt) - blep(q, dt) - (2 * width - 1));
    }
  }
}

// `shape` 0..3 goes from one to the next, and anywhere between.
inline double wave(double shape, double p, double dt, double width)
{
  const int a = std::min(int(shape), 3);
  const double f = shape - a;
  const double x = plain(a, p, dt, width);
  return f < 0.001 || a == 3 ? x : x + f * (plain(a + 1, p, dt, width) - x);
}

// A number from 0 to 1 that is always the same for the same place in the song, so a loop played
// again, or written to a file, comes out alike.
inline double chance_at(long long a, int b)
{
  uint64_t h = uint64_t(a) * 0x9E3779B97F4A7C15ull ^ (uint64_t(uint32_t(b)) + 0x632BE59BD9B4E019ull) * 0xD6E8FEB86659FD93ull;
  h ^= h >> 32;
  h *= 0xD6E8FEB86659FD93ull;
  h ^= h >> 32;
  return double(h & 0xffffff) / double(0x1000000);
}

// A slow wave, -1..1, `beat` into the song: sine, triangle, saw, square, or a new level at random
// each time round.
inline double slow_wave(int shape, double beat, double length, int which)
{
  const double x = beat / length;
  const double p = x - std::floor(x);
  switch (shape)
  {
    case 0: return std::sin(kTau * x);
    case 1: return plain(1, p, 0.001, 0.5);
    case 2: return 1 - 2 * p;
    case 3: return p < 0.5 ? 1 : -1;
    default: return 2 * chance_at((long long)std::floor(x), which) - 1;
  }
}

struct Svf
{
  double s1 = 0, s2 = 0;
  // Low, band and high at once.
  inline void tick(double x, double g, double k, double& lo, double& band, double& hi)
  {
    const double a1 = 1.0 / (1.0 + g * (g + k));
    hi = (x - (g + k) * s1 - s2) * a1;
    band = g * hi + s1;
    s1 = g * hi + band;
    lo = g * band + s2;
    s2 = g * band + lo;
  }
};

// A low cut or a shelf (Audio EQ Cookbook).
struct Biquad
{
  double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, x1 = 0, x2 = 0, y1 = 0, y2 = 0;
  // kind 0 low cut, 1 low shelf, 2 high shelf
  void set(int kind, double hz, double db, double fs)
  {
    const double w = kTau * std::min(hz / fs, 0.45), c = std::cos(w), al = std::sin(w) / 1.4142, A = std::pow(10.0, db / 40.0);
    double a0;
    if (kind == 0)
    {
      b0 = (1 + c) / 2, b1 = -(1 + c), b2 = b0, a0 = 1 + al, a1 = -2 * c, a2 = 1 - al;
    }
    else
    {
      const double q = kind == 1 ? c : -c, r = 2 * std::sqrt(A) * al, sg = kind == 1 ? 1 : -1;
      b0 = A * ((A + 1) - (A - 1) * q + r);
      b1 = sg * 2 * A * ((A - 1) - (A + 1) * q);
      b2 = A * ((A + 1) - (A - 1) * q - r);
      a0 = (A + 1) + (A - 1) * q + r;
      a1 = sg * -2 * ((A - 1) + (A + 1) * q);
      a2 = (A + 1) + (A - 1) * q - r;
    }
    b0 /= a0, b1 /= a0, b2 /= a0, a1 /= a0, a2 /= a0;
  }
  inline double tick(double x)
  {
    const double y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
    x2 = x1, x1 = x, y2 = y1, y1 = y;
    return y;
  }
};

// Few-to-one hand-over without locks: one thread puts in, one takes out.
template <class T, uint32_t N>
struct Ring_
{
  std::atomic<uint32_t> w{0}, r{0};
  T data[N] = {};
  bool push(const T& x)
  {
    const uint32_t at = w.load(std::memory_order_relaxed);
    if (at - r.load(std::memory_order_acquire) >= N)
      return false;
    data[at % N] = x;
    w.store(at + 1, std::memory_order_release);
    return true;
  }
  bool pop(T& x)
  {
    const uint32_t at = r.load(std::memory_order_relaxed);
    if (at == w.load(std::memory_order_acquire))
      return false;
    x = data[at % N];
    r.store(at + 1, std::memory_order_release);
    return true;
  }
};

// Something done by hand: a key down (or up, at velocity 0), the pedal, the bend or the wheel.
struct Hand
{
  enum Kind : uint8_t { KeyDown, Pedal, Bend, Wheel, AllOff };
  Kind kind = KeyDown;
  uint8_t note = 0;
  float v = 0; // 0..1; the bend -1..1
};

// A note played by hand while recording: from where to where in the song, in beats.
struct Take
{
  double from = 0, to = 0;
  int note = 0, vel = 100;
};

struct Voice
{
  bool on = false, held = false;
  double off_beat = 0; // when the note ends; one played by hand (a click on a key) counts frames
  int off_frames = -1;
  int rel = 0;             // its pitch over the key
  int from = -1;           // the loop's note it plays (its start and pitch), -1 for none
  int key = -1;            // the key held down for it, a MIDI note, -1 for none
  bool pedal = false;      // that key is up, and the pedal holds the note
  long long bar0 = 0;      // the step that note began on, counted from the song's start
  double at = 60;          // where its pitch is now (it may still be gliding)
  double vel = 1, hard = 0.75; // how loud its velocity makes it, and the velocity itself
  double phase[kCopies] = {}, phase2 = 0;
  double sub = 0;
  double env = 0, fenv = 0;
  bool rising = false, frising = false;
  double g = 0, gl = 0, gr = 0;
  double age_s = 0;
  bool fresh = false;
  Svf f1[2], f2[2];
  long long age = 0;
};

struct Arpeggio
{
  int step = 0;
  uint64_t held = 0;
};

struct Machine
{
  // The loop, as the audio thread reads it: each note is one word, so none is ever half written.
  std::atomic<uint32_t> notes[kMaxNotes];
  std::atomic<int> count{0};
  std::atomic<int> edits{0}; // bumped when the notes change
  std::atomic<int> audition{-1}; // a pitch to play once
  std::atomic<bool> restart_req{false};
  // Played by hand: from MIDI (one thread) and from the window (the UI's).
  Ring_<Hand, 256> midi_hands, ui_hands;
  Ring_<Take, 256> takes; // to the UI thread, for the loop

  // UI thread.
  std::string sound_name = "Warm pad", loop_name = "Four chords";
  bool sound_edited = false, loop_edited = false;

  // For the window: the loop's place in sixteenths (-1 stopped), how loud it is (0..1), and the
  // newest note's filter (Hz) and volume envelope.
  std::atomic<double> pos_meter{-1}, level_meter{0}, cut_meter{0}, env_meter{0};

  // This block, for the metronome: whether the loop kept time, and the beat it started on.
  bool block_run = false;
  double block_b0 = 0;

  // Audio thread.
  double fs = 48000;
  double beat = 0, prev_end = 0;
  double win_end = 0;  // up to where notes have been started
  double idle_beat = 0; // the arpeggio's clock while nothing plays
  bool was_playing = false, was_on = false, synced = false;
  int seen_edits = 0;
  Arpeggio arp, hand_arp;
  double move_beat = 0, sm_move = 0, sm_move2 = 0;
  Voice voices[kVoices];
  long long clock = 0;
  double last_note = 60;
  uint32_t rng = 0x1234567u;
  // The keys that are down, oldest first.
  struct Down
  {
    int note, vel;
    double from; // the beat it went down on, or -1 when it isn't being recorded
  };
  Down down[24];
  int downs = 0;
  bool pedal = false;
  double bend = 0, wheel = 0, sm_bend = 0, sm_wheel = 0, vibrato = 0;
  double sm_cut = 4000, sm_drive = 0, sm_chorus = 0, sm_delay = 0, sm_reverb = 0, sm_phaser = 0, sm_fb = 0.4, sm_wide = 1;
  // Effects.
  std::vector<double> cho, ech_l, ech_r, rev;
  size_t cho_w = 0, ech_w = 0, rev_w = 0;
  double cho_ph = 0, ech_len = 12000, ech_lp_l = 0, ech_lp_r = 0;
  double rev_lp[8] = {};
  double pha_ph = 0, pha_z[2][6] = {}, pha_fb[2] = {};
  double crush_l = 0, crush_r = 0, crush_at = 1;
  Biquad low[2], shelf_lo[2], shelf_hi[2];
  double eq_now[3] = {20, 0, 0};
  double dc_x[2] = {}, dc_y[2] = {};
  long long quiet = LLONG_MAX / 2; // frames since anything was heard
  double gain_l = 0, gain_r = 0;

  static constexpr size_t kCho = 4096, kEch = 1 << 18, kRev = 8 * 8192;

  Machine()
  : cho(kCho, 0.0)
  , ech_l(kEch, 0.0)
  , ech_r(kEch, 0.0)
  , rev(kRev, 0.0)
  {
    for (auto& n : notes)
      n.store(0);
  }

  // UI thread.
  void set_notes(const std::vector<Note>& v)
  {
    const int n = int(std::min(v.size(), size_t(kMaxNotes)));
    for (int i = 0; i < n; ++i)
      notes[i].store(pack(v[size_t(i)]), std::memory_order_relaxed);
    count.store(n, std::memory_order_release);
    edits.fetch_add(1, std::memory_order_release);
  }

  std::vector<Note> get_notes() const
  {
    std::vector<Note> v;
    const int n = count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
      v.push_back(unpack(notes[i].load(std::memory_order_relaxed)));
    return v;
  }

  double rand01()
  {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return double(rng & 0xffffff) / double(0x1000000);
  }

  // The loop's notes stop; the ones held by hand go on.
  void release_loop()
  {
    for (auto& v : voices)
      if (v.key < 0)
        v.held = false;
  }

  Voice& pick(bool mono)
  {
    if (mono)
    {
      for (int i = 1; i < kVoices; ++i)
        voices[i].held = false;
      return voices[0];
    }
    Voice* best = &voices[0];
    double low_score = 1e9;
    for (auto& v : voices)
    {
      if (!v.on)
        return v;
      // The quietest one that has been let go, else the oldest.
      const double score = v.held ? 10.0 + double(v.age - clock + 1000000) * 1e-6 : v.env;
      if (score < low_score)
      {
        low_score = score;
        best = &v;
      }
    }
    return *best;
  }

  // The key's lowest note, as a MIDI number.
  static double base(const double* s) { return 48 + s[Key] + 12 * s[Octave]; }

  Voice& start(const double* s, int rel, double vel, double off_beat, int off_frames)
  {
    const double midi = base(s) + rel;
    const bool mono = s[Mono] > 0.5;
    Voice& v = pick(mono);
    // One note at a time: a note that begins before the last has ended slides on without a new
    // attack.
    const bool slide = mono && v.on && v.held;
    if (!v.on)
    {
      v = Voice{};
      if (s[Spread] > 0.001)
      {
        for (int k = 0; k < int(s[Copies]); ++k)
          v.phase[k] = rand01();
        v.phase2 = rand01();
      }
      v.fresh = true;
    }
    if (s[Glide] <= 0.001)
      v.at = midi;
    else if (!v.on || !mono)
      v.at = last_note;
    v.rel = rel;
    v.from = v.key = -1;
    v.pedal = false;
    last_note = midi;
    v.on = v.held = true;
    v.hard = std::clamp(vel / 127.0, 0.0, 1.0);
    v.vel = 1.0 + s[VelVolume] * (std::pow(v.hard, 1.3) - 1.0);
    v.off_beat = off_beat;
    v.off_frames = off_frames;
    v.age = ++clock;
    if (!slide)
    {
      v.rising = v.frising = true;
      v.age_s = 0;
    }
    return v;
  }

  static long long floor_div(long long a, long long b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
  static int place(const Note& x) { return x.pitch * kMaxSteps + x.start; }

  // A note of the loop, begun on step `g` of the song.
  void start_note(const double* s, const Note& x, long long g)
  {
    // Loosely played, no two are quite as hard.
    const double soft = 1.0 - 0.4 * s[Human] * chance_at(g, x.pitch + 1000);
    // It ends a hair before the next step, so the same note can start again there. In "one note"
    // a note that runs under the next slides into it.
    Voice& v = start(s, x.pitch, x.vel * soft, double(g + x.len) * 0.25 - 0.015, -1);
    v.from = place(x);
    v.bar0 = g;
  }

  // The loop was changed while it plays: a sounding note that is gone stops, and one made longer or
  // shorter ends where it does now.
  void follow_edits(int n)
  {
    for (auto& v : voices)
    {
      if (!v.held || v.from < 0)
        continue;
      bool there = false;
      for (int i = 0; i < n && !there; ++i)
      {
        const Note x = unpack(notes[i].load(std::memory_order_relaxed));
        if (place(x) == v.from)
        {
          v.off_beat = double(v.bar0 + x.len) * 0.25 - 0.015;
          there = true;
        }
      }
      v.held = there;
    }
  }

  // An arpeggio's notes between beats b0 and b1. `chord(g, pitches, vel, id)` tells what is held on
  // step `g`: how many, their pitches over the key, how hard, and a number that changes when they do.
  template <class Chord>
  void arpeggiate(Arpeggio& a, const double* s, double b0, double b1, double swing_off, Chord chord)
  {
    const int rate = std::clamp(int(s[ArpRate]), 0, 3);
    const double each = kArpBeats[rate];
    for (long long k = (long long)std::floor(b0 / each) - 1; double(k) * each < b1; ++k)
    {
      const double t = double(k) * each + (rate == 3 && (k & 1) ? swing_off : 0.0);
      if (t < b0 || t >= b1)
        continue;
      int c[kMaxNotes], vel = 0;
      uint64_t id = 0;
      const int m = chord((long long)std::floor(double(k) * each * 4 + 1e-6), c, vel, id);
      if (m == 0)
      {
        a.held = 0;
        continue;
      }
      std::sort(c, c + m);
      if (id != a.held)
      {
        a.held = id;
        a.step = 0;
      }
      const double accent = std::fabs(double(k) * each - std::round(double(k) * each)) < 1e-6 ? 1.0 : 0.82;
      const double soft = 1.0 - 0.4 * s[Human] * chance_at(k, 77);
      const double off = t + each * s[Gate] - (s[Gate] > 0.98 ? 0.004 : 0.0);
      if (int(s[Arp]) == 5)
      {
        for (int i = 0; i < m; ++i)
          start(s, c[i], vel * accent * soft, off, -1);
        continue;
      }
      // Up the chord and up again an octave higher.
      const int span = int(s[ArpOct]) * m;
      int at = 0;
      switch (int(s[Arp]))
      {
        case 1: at = a.step % span; break;
        case 2: at = span - 1 - a.step % span; break;
        case 3:
        {
          const int round = std::max(1, 2 * span - 2);
          const int q = a.step % round;
          at = q < span ? q : round - q;
          break;
        }
        default: at = int(chance_at(k, 78) * span) % span; break;
      }
      ++a.step;
      start(s, c[at % m] + 12 * (at / m), vel * accent * soft, off, -1);
    }
  }

  static double swing_of(const double* s, double drums) { return (std::clamp(s[Swing] < 50 ? drums : s[Swing], 50.0, 75.0) / 50.0 - 1.0) * 0.25; }

  // The loop's notes that begin before beat b1.
  void sequence(const double* s, double b0, double b1, double swing)
  {
    const int steps = int(s[Bars]) * 16;
    const int n = count.load(std::memory_order_acquire);
    if (const int e = edits.load(std::memory_order_acquire); e != seen_edits)
    {
      seen_edits = e;
      follow_edits(n);
    }
    if (!synced)
    {
      arp.held = 0;
      release_loop();
      synced = true;
      win_end = b0;
      // Joining in the middle: the long notes that are already under way sound from here.
      const long long g = (long long)std::floor(b0 * 4 + 1e-6);
      const int step = int(g - floor_div(g, steps) * steps);
      if (s[Arp] < 0.5)
        for (int i = 0; i < n; ++i)
          if (const Note x = unpack(notes[i].load(std::memory_order_relaxed)); x.start < step && x.start + x.len > step + 1)
            start_note(s, x, g - step + x.start);
    }
    // Where the last look ended, so no note is missed or played twice.
    const double from = win_end, off = swing_of(s, swing);
    if (b1 <= from)
      return;
    win_end = b1;
    if (s[Arp] > 0.5)
    {
      arpeggiate(arp, s, from, b1, off, [&](long long g, int* c, int& vel, uint64_t& id) {
        const int step = int(g - floor_div(g, steps) * steps);
        int m = 0;
        id = 1469598103934665603ull;
        for (int i = 0; i < n; ++i)
        {
          const Note x = unpack(notes[i].load(std::memory_order_relaxed));
          if (step < x.start || step >= x.start + x.len)
            continue;
          c[m++] = x.pitch;
          vel = std::max(vel, x.vel);
          id = (id ^ pack(x)) * 1099511628211ull;
        }
        return m;
      });
      return;
    }
    // Loosely played notes come up to a tenth of a beat late, each by its own amount.
    const double late = 0.1 * s[Human];
    for (long long g = (long long)std::floor(from * 4) - 2; g <= (long long)std::floor(b1 * 4); ++g)
    {
      const double t = double(g) * 0.25 + ((g & 1) ? off : 0.0);
      if (t >= b1 || t + late < from)
        continue;
      const long long round = floor_div(g, steps);
      const int step = int(g - round * steps);
      for (int i = 0; i < n; ++i)
      {
        const Note x = unpack(notes[i].load(std::memory_order_relaxed));
        if (x.start != step)
          continue;
        const double at = late > 0 ? t + late * chance_at(g, x.pitch) : t;
        if (at < from || at >= b1)
          continue;
        if (x.chance < 10 && chance_at(round * 4096 + x.start, x.pitch + 500) * 10 >= x.chance)
          continue;
        start_note(s, x, g);
      }
    }
  }

  // ---- played by hand

  int find_down(int note) const
  {
    for (int i = 0; i < downs; ++i)
      if (down[i].note == note)
        return i;
    return -1;
  }

  void take(const Down& d)
  {
    if (d.from >= 0)
      takes.push({d.from, beat, d.note, d.vel});
  }

  void sound_key(const double* s, int note, int vel)
  {
    Voice& v = start(s, note - 48 - int(s[Key]), vel, 0, -1);
    v.key = note;
  }

  void key_down(const double* s, int note, int vel, bool recording)
  {
    if (const int i = find_down(note); i >= 0)
      key_up(s, note);
    // More than ten fingers: the oldest gives way.
    if (downs == int(sizeof(down) / sizeof(down[0])))
      key_up(s, down[0].note);
    down[downs++] = {note, vel, recording ? beat : -1};
    if (s[Arp] > 0.5)
    {
      if (downs == 1 && !was_playing)
        idle_beat = 0; // the arpeggio begins with the first key
      return;
    }
    sound_key(s, note, vel);
  }

  void key_up(const double* s, int note)
  {
    const int i = find_down(note);
    if (i >= 0)
    {
      take(down[i]);
      for (int k = i; k + 1 < downs; ++k)
        down[k] = down[k + 1];
      --downs;
    }
    for (auto& v : voices)
      if (v.held && v.key == note)
      {
        // One note at a time: back to the key that is still down.
        if (s[Mono] > 0.5 && downs > 0 && s[Arp] < 0.5)
          sound_key(s, down[downs - 1].note, down[downs - 1].vel);
        else if (pedal)
          v.pedal = true;
        else
          v.held = false;
        break;
      }
  }

  void hands_off()
  {
    for (int i = 0; i < downs; ++i)
      take(down[i]);
    downs = 0;
    pedal = false;
    for (auto& v : voices)
      if (v.key >= 0)
        v.held = false;
  }

  void by_hand(const double* s, const Hand& h, bool recording)
  {
    switch (h.kind)
    {
      case Hand::KeyDown:
        if (h.v > 0)
          key_down(s, h.note, std::clamp(int(std::lround(h.v * 127)), 1, 127), recording);
        else
          key_up(s, h.note);
        break;
      case Hand::Pedal:
        pedal = h.v >= 0.5f;
        if (!pedal)
          for (auto& v : voices)
            if (v.pedal)
              v.held = v.pedal = false;
        break;
      case Hand::Bend: bend = h.v; break;
      case Hand::Wheel: wheel = h.v; break;
      case Hand::AllOff: hands_off(); break;
    }
  }

  // One chunk of the voices, added to L and R.
  void render(const double* s, double* L, double* R, int n, double b0, bool playing)
  {
    const double nyq = fs * 0.45;
    // The slow waves. The ones that jump are rounded a little, so nothing clicks.
    const auto slow = [&](int rate, int shape, double& sm, int which) {
      const double x = slow_wave(int(s[shape]), move_beat, kMoveBeats[std::clamp(int(s[rate]), 0, 7)], which);
      sm = int(s[shape]) < 2 ? x : sm + (1.0 - std::exp(-n / (0.0025 * fs))) * (x - sm);
      return sm;
    };
    const double move = slow(LRate, LShape, sm_move, 1);
    const double move2 = s[M2Amount] * slow(M2Rate, M2Shape, sm_move2, 2);
    const auto to2 = [&](int where) { return int(s[M2To]) == where ? move2 : 0.0; };
    // The hands: the bend wheel two semitones each way, the other one a vibrato.
    const double c_hand = 1.0 - std::exp(-n / (0.008 * fs));
    sm_bend += c_hand * (bend - sm_bend);
    sm_wheel += c_hand * (wheel - sm_wheel);
    vibrato += 5.6 * n / fs;
    vibrato -= std::floor(vibrato);
    const double hand_bend = 2.0 * sm_bend + 0.45 * sm_wheel * std::sin(kTau * vibrato);

    const double spread = s[Spread];
    const int copies = spread > 0.001 ? int(s[Copies]) : 1;
    double tune[kCopies] = {1}, pan_l[kCopies] = {1}, pan_r[kCopies] = {1};
    const double side = 0.75 * std::min(1.0, spread * 3.0) / std::sqrt(std::max(1, (copies - 1) / 2));
    for (int k = 1; k < copies; ++k)
    {
      // In pairs, one up and one down, the widest first; every other pair the other way round.
      const int pair = (k - 1) / 2, pairs = (copies - 1) / 2;
      const double cents = spread * 22.0 * double(pairs - pair) / pairs;
      const bool up = (k & 1) == 1, left = up == ((pair & 1) == 0);
      tune[k] = std::pow(2.0, (up ? cents : -cents) / 1200.0);
      pan_l[k] = side * (left ? 1.3 : 0.4);
      pan_r[k] = side * (left ? 0.4 : 1.3);
    }
    const double tune2 = std::pow(2.0, (s[Tune2] + 0.01 * s[Fine2] + 0.05 + 0.05 * spread) / 12.0);
    const double mix2 = std::clamp(s[Mix2] + to2(5), 0.0, 1.0);
    const double fm = std::clamp(s[Fm] + to2(6), 0.0, 1.0), bent = 0.9 * fm * fm + 0.25 * fm;
    const double ring = s[Ring];
    const double width = std::clamp(s[Width] + 0.42 * s[LWidth] * move + 0.42 * to2(4), 0.04, 0.96);
    const bool second = mix2 > 0.001 || bent > 0.0005 || ring > 0.001;
    // Louder parts are turned down together, so adding one changes the color more than the level.
    const double around = 0.75 * std::min(1.0, spread * 3.0);
    const double mixn = 1.0 / std::sqrt(1.0 + (copies > 1 ? 2.0 * around * around * 0.6 : 0.0) + mix2 * mix2 + 0.8 * s[Sub] * s[Sub] + 0.5 * s[Noise] * s[Noise]);
    const auto up_in = [&](double t) { return 1.0 - std::exp(-1.0 / (std::max(0.0008, t) * 0.62 * fs)); };
    const auto down_in = [&](double t) { return 1.0 - std::exp(-3.0 / (t * fs)); };
    const double c_att = up_in(s[Attack]), c_fatt = up_in(s[FAttack]);
    const double c_dec = down_in(s[Decay]), c_rel = down_in(s[Release]), c_fdec = down_in(s[FDecay]);
    const double f_rest = s[FSustain], c_frel = f_rest > 0.001 ? c_rel : c_fdec;
    const double c_glide = s[Glide] > 0.001 ? 1.0 - std::exp(-3.0 * n / (s[Glide] * fs)) : 1.0;
    const double k1 = 2.0 - 1.93 * std::pow(s[Reso], 0.7);
    const double k2 = 1.41;
    const int type = int(s[FType]);
    const double sub_dt = s[SubOct] > 1.5 ? 0.25 : 0.5;
    const double base_now = base(s);
    // The volume dips no lower than silence, with soft corners.
    const auto dips = [](double x) { return 0.5 - 0.5 * std::tanh(2.5 * x) / 0.9866; };
    const double dip2 = int(s[M2To]) == 2 ? std::fabs(s[M2Amount]) * dips(s[M2Amount] < 0 ? -sm_move2 : sm_move2) : 0.0;
    const Voice* newest = nullptr;
    double newest_cut = 0;
    for (auto& v : voices)
    {
      if (!v.on)
        continue;
      if (v.held && v.off_frames >= 0)
      {
        v.off_frames -= n;
        if (v.off_frames < 0)
          v.held = false;
      }
      else if (v.held && v.key < 0 && playing && b0 >= v.off_beat)
        v.held = false;
      // The slow wave comes in over the note.
      const double in = s[LFade] <= 0.001 ? 1.0 : std::min(1.0, v.age_s / s[LFade]);
      const double mv = move * in * in;
      v.age_s += n / fs;
      // Its pitch follows the key and the octave when they are changed under it.
      v.at += c_glide * (base_now + v.rel - v.at);
      const double bend_by = s[LPitch] * s[LPitch] * mv + 12.0 * to2(1) * std::fabs(s[M2Amount]) + hand_bend;
      const double hz = 440.0 * std::pow(2.0, (v.at + bend_by - 69.0) / 12.0);
      const double dt = std::min(hz / fs, 0.45);
      double dts[kCopies];
      for (int k = 0; k < copies; ++k)
        dts[k] = std::min(dt * tune[k], 0.45);
      const double dt2 = std::min(dt * tune2, 0.45);
      const double oct = s[FEnv] * 5.0 * v.fenv + s[LFilter] * 2.5 * mv + 2.5 * to2(0) + s[Track] * (v.at - 60.0) / 12.0 +
                         4.0 * s[VelFilter] * (v.hard - 0.75);
      const double fc = std::clamp(sm_cut * std::pow(2.0, oct), 20.0, std::min(19000.0, nyq));
      const double g1 = std::tan(3.141592653589793 * fc / fs);
      const double dip = (1.0 - s[LVolume] * in * in * dips(move)) * (1.0 - dip2);
      const double pan = std::clamp(s[LPan] * mv + to2(3), -1.0, 1.0);
      const double gl1 = v.vel * dip * std::min(1.0, 1.0 - pan), gr1 = v.vel * dip * std::min(1.0, 1.0 + pan);
      if (v.fresh)
      {
        v.g = g1;
        v.gl = gl1;
        v.gr = gr1;
        v.fresh = false;
      }
      const double dg = (g1 - v.g) / n, dl = (gl1 - v.gl) / n, dr = (gr1 - v.gr) / n;
      if (newest == nullptr || v.age > newest->age)
      {
        newest = &v;
        newest_cut = fc;
      }
      for (int i = 0; i < n; ++i)
      {
        const double o2 = second ? wave(s[Shape2], v.phase2, dt2, width) : 0.0;
        double l = 0, r = 0;
        for (int k = 0; k < copies; ++k)
        {
          double p = v.phase[k];
          if (bent > 0.0005)
          {
            p += bent * o2;
            p -= std::floor(p);
          }
          const double c = wave(s[Shape1], p, dts[k], width);
          l += c * pan_l[k];
          r += c * pan_r[k];
          v.phase[k] += dts[k];
          v.phase[k] -= v.phase[k] >= 1.0;
        }
        if (ring > 0.001)
        {
          const double by = 1.0 - ring + ring * 1.5 * o2;
          l *= by;
          r *= by;
        }
        double m = mix2 * o2;
        v.phase2 += dt2;
        v.phase2 -= v.phase2 >= 1.0;
        if (s[Sub] > 0.001)
          m += s[Sub] * std::sin(kTau * v.sub);
        v.sub += dt * sub_dt;
        v.sub -= v.sub >= 1.0;
        if (s[Noise] > 0.001)
          m += s[Noise] * (rand01() * 2 - 1);
        l = (l + m) * mixn;
        r = (r + m) * mixn;
        // Envelopes.
        if (!v.held)
        {
          v.env -= c_rel * v.env;
          v.rising = false;
        }
        else if (v.rising)
        {
          v.env += c_att * (1.25 - v.env);
          if (v.env >= 1.0)
          {
            v.env = 1.0;
            v.rising = false;
          }
        }
        else
          v.env += c_dec * (s[Sustain] - v.env);
        if (v.frising)
        {
          v.fenv += c_fatt * (1.25 - v.fenv);
          if (v.fenv >= 1.0)
          {
            v.fenv = 1.0;
            v.frising = false;
          }
        }
        else if (v.held)
          v.fenv += c_fdec * (f_rest - v.fenv);
        else
          v.fenv -= c_frel * v.fenv;
        // The filter: two in a row for the low-pass, for a steeper, rounder tone.
        v.g += dg;
        double* ch[2] = {&l, &r};
        const int chans = copies > 1 ? 2 : 1;
        for (int q = 0; q < chans; ++q)
        {
          double lo, band, hi;
          v.f1[q].tick(*ch[q], v.g, k1, lo, band, hi);
          switch (type)
          {
            case 0:
            {
              double lo2, b2, h2;
              v.f2[q].tick(std::tanh(lo * 0.8) * 1.25, v.g, k2, lo2, b2, h2);
              *ch[q] = lo2;
              break;
            }
            case 1: *ch[q] = band * (0.6 + 0.5 * k1) * 1.4; break;
            case 2: *ch[q] = hi; break;
            case 3: *ch[q] = lo; break;
            default: *ch[q] = lo + hi; break;
          }
        }
        if (chans == 1)
          r = l;
        v.gl += dl;
        v.gr += dr;
        L[i] += l * v.env * v.gl;
        R[i] += r * v.env * v.gr;
      }
      if (!v.held && v.env < 1e-4)
        v.on = false;
    }
    cut_meter.store(newest_cut, std::memory_order_relaxed);
    env_meter.store(newest != nullptr ? newest->env : 0.0, std::memory_order_relaxed);
  }

  // Reads `line` (a power of two long) `back` frames ago, between samples.
  static double tap(const std::vector<double>& line, size_t w, double back)
  {
    const size_t mask = line.size() - 1;
    const size_t whole = size_t(back);
    const double f = back - double(whole);
    const double a = line[(w - whole) & mask], b = line[(w - whole - 1) & mask];
    return a + f * (b - a);
  }

  // A knob's place 0..1 to a value: `lo` at 0, `mid` in the middle, `hi` at 1, evenly to the ear.
  static double bow(double x, double lo, double mid, double hi)
  {
    return x < 0.5 ? lo * std::pow(mid / lo, 2 * x) : mid * std::pow(hi / mid, 2 * x - 1);
  }

  void effects(const double* s, double* L, double* R, int n, double bpm)
  {
    const double c = 1.0 - std::exp(-1.0 / (0.02 * fs));
    const double echo_to = std::clamp(kEchoBeats[std::clamp(int(s[DTime]), 0, 4)] * 60.0 / bpm * fs, 200.0, double(kEch) - 8.0);
    static constexpr size_t lens[8] = {1427, 1733, 2053, 2411, 2791, 3203, 3673, 4153};
    const int drive = int(s[DriveType]);
    const double cho_dt = s[ChRate] / fs, cho_by = 0.0064 * s[ChDepth];
    const double echo_lp = bow(s[DTone], 0.07, 0.38, 1.0), echo_mid = 1.0 - s[DWidth];
    const double rev_gain = 1.0 - bow(s[RSize], 0.25, 0.085, 0.02), rev_damp = bow(s[RTone], 0.1, 0.42, 1.0);
    // The phaser's six all-passes, between about 200 Hz and 3 kHz.
    pha_ph += s[PhRate] * n / fs;
    pha_ph -= std::floor(pha_ph);
    double pha_a[2];
    for (int q = 0; q < 2; ++q)
    {
      const double hz = 780.0 * std::pow(3.9, std::sin(kTau * (pha_ph + 0.12 * q)));
      const double t = std::tan(3.141592653589793 * hz / fs);
      pha_a[q] = (t - 1) / (t + 1);
    }
    // The equalizer, worked out again only when it is turned.
    const double eq_to[3] = {s[LowCut], s[Bass], s[Treble]};
    for (int k = 0; k < 3; ++k)
      if (std::fabs(eq_now[k] - eq_to[k]) > (k == 0 ? 0.01 * eq_to[0] : 0.02))
      {
        eq_now[k] = k == 0 ? eq_now[0] * std::pow(eq_to[0] / eq_now[0], 0.08) : eq_now[k] + 0.08 * (eq_to[k] - eq_now[k]);
        for (int q = 0; q < 2; ++q)
          (k == 0 ? low : k == 1 ? shelf_lo : shelf_hi)[q].set(k, k == 0 ? eq_now[0] : k == 1 ? 180.0 : 3600.0, eq_now[k], fs);
      }
    const bool cut_on = eq_now[0] > 21, bass_on = std::fabs(eq_now[1]) > 0.05, treble_on = std::fabs(eq_now[2]) > 0.05;
    for (int i = 0; i < n; ++i)
    {
      sm_drive += c * (s[Drive] - sm_drive);
      sm_chorus += c * (s[Chorus] - sm_chorus);
      sm_delay += c * (s[Delay] - sm_delay);
      sm_reverb += c * (s[Reverb] - sm_reverb);
      sm_phaser += c * (s[Phaser] - sm_phaser);
      sm_fb += c * (s[Feedback] - sm_fb);
      sm_wide += c * (s[Stereo] - sm_wide);
      double l = L[i] * 0.5, r = R[i] * 0.5;
      if (sm_drive > 0.001)
      {
        const double pre = 1.0 + 11.0 * sm_drive * sm_drive;
        const double post = (1.0 + 0.6 * sm_drive) / std::tanh(std::max(0.7, 0.45 * pre)) * std::tanh(0.7);
        const double a = std::min(1.0, sm_drive * 8.0);
        double dl, dr;
        switch (drive)
        {
          case 1: dl = std::clamp(l * pre, -0.8, 0.8), dr = std::clamp(r * pre, -0.8, 0.8); break;
          // Folded back on itself where it would clip.
          case 2: dl = 0.8 * std::sin(1.6 * pre * l), dr = 0.8 * std::sin(1.6 * pre * r); break;
          case 3:
          {
            // Fewer samples and fewer steps.
            crush_at += std::pow(0.045, sm_drive);
            if (crush_at >= 1)
            {
              crush_at -= std::floor(crush_at);
              const double steps = std::pow(2.0, 7.0 - 4.5 * sm_drive);
              crush_l = std::round(l * steps * 2) / (steps * 2);
              crush_r = std::round(r * steps * 2) / (steps * 2);
            }
            dl = crush_l / post, dr = crush_r / post;
            break;
          }
          default: dl = std::tanh(l * pre), dr = std::tanh(r * pre); break;
        }
        l += a * (dl * post - l);
        r += a * (dr * post - r);
      }
      if (sm_phaser > 0.001)
      {
        double* x[2] = {&l, &r};
        for (int q = 0; q < 2; ++q)
        {
          double y = *x[q] + 0.55 * pha_fb[q];
          for (double& z : pha_z[q])
          {
            const double o = pha_a[q] * y + z;
            z = y - pha_a[q] * o;
            y = o;
          }
          pha_fb[q] = y;
          *x[q] += 0.75 * sm_phaser * (y - 0.35 * *x[q]);
        }
      }
      // Chorus: two taps swaying against each other.
      cho[cho_w & (kCho - 1)] = 0.5 * (l + r);
      if (sm_chorus > 0.001)
      {
        cho_ph += cho_dt;
        cho_ph -= cho_ph >= 1.0;
        const double sway = std::sin(kTau * cho_ph);
        const double a = tap(cho, cho_w, (0.0085 + cho_by * sway) * fs), b = tap(cho, cho_w, (0.0085 - cho_by * sway) * fs);
        const double wet = 0.75 * sm_chorus, dry = 1.0 - 0.3 * sm_chorus;
        l = l * dry + wet * a;
        r = r * dry + wet * b;
      }
      ++cho_w;
      // Echo, from side to side. A new time is reached by sliding there, as on tape.
      ech_len += std::clamp(echo_to - ech_len, -0.4, 0.4) + 0.00004 * (echo_to - ech_len);
      const double el = tap(ech_l, ech_w, ech_len), er = tap(ech_r, ech_w, ech_len);
      ech_lp_l += echo_lp * (el - ech_lp_l);
      ech_lp_r += echo_lp * (er - ech_lp_r);
      const double in = sm_delay > 0.001 ? 0.5 * (l + r) : 0.0;
      ech_l[ech_w & (kEch - 1)] = in + sm_fb * ech_lp_r;
      ech_r[ech_w & (kEch - 1)] = sm_fb * ech_lp_l + in * (0.15 + 0.85 * echo_mid);
      ++ech_w;
      const double ew = 0.75 * sm_delay;
      l += ew * ech_lp_l;
      r += ew * ech_lp_r;
      // Reverb: eight echoes that feed each other, each softer in the highs.
      double x[8], sum = 0;
      for (int k = 0; k < 8; ++k)
      {
        const size_t at = (rev_w + 8192 - lens[k]) & 8191;
        rev_lp[k] += rev_damp * (rev[size_t(k) * 8192 + at] - rev_lp[k]);
        x[k] = rev_lp[k];
        sum += x[k];
      }
      const double feed = sm_reverb > 0.001 ? 0.35 : 0.0;
      for (int k = 0; k < 8; ++k)
        rev[size_t(k) * 8192 + (rev_w & 8191)] = rev_gain * (x[k] - 0.25 * sum) + feed * ((k & 1) ? r : l);
      ++rev_w;
      const double rw = 1.15 * sm_reverb;
      l = l * (1.0 - 0.35 * sm_reverb) + rw * (x[0] + x[2] - x[4] + x[6]) * 0.6;
      r = r * (1.0 - 0.35 * sm_reverb) + rw * (x[1] + x[3] - x[5] + x[7]) * 0.6;
      // The equalizer, and how wide it all is.
      if (cut_on)
        l = low[0].tick(l), r = low[1].tick(r);
      if (bass_on)
        l = shelf_lo[0].tick(l), r = shelf_lo[1].tick(r);
      if (treble_on)
        l = shelf_hi[0].tick(l), r = shelf_hi[1].tick(r);
      if (std::fabs(sm_wide - 1.0) > 0.002)
      {
        const double mid = 0.5 * (l + r), sd = 0.5 * sm_wide * (l - r);
        l = mid + sd;
        r = mid - sd;
      }
      // No standing offset leaves it.
      const double yl = l - dc_x[0] + 0.9987 * dc_y[0], yr = r - dc_x[1] + 0.9987 * dc_y[1];
      dc_x[0] = l;
      dc_x[1] = r;
      dc_y[0] = yl;
      dc_y[1] = yr;
      L[i] = yl;
      R[i] = yr;
    }
  }

  // Writes n frames (replacing L and R). `run` whether it plays; `locked` when the drums or a DAW
  // keep the time, which at the block's start is beat `b_in`. `s` has the shared settings filled in.
  void process(double* L, double* R, int n, double rate, const double* s, bool run, double bpm, double swing, bool locked, double b_in)
  {
    fs = rate;
    bpm = std::clamp(bpm, 20.0, 400.0);
    const double per = bpm / (60.0 * rate);
    const bool on = s[On] > 0.5;
    if (run && !was_playing && !locked)
      beat = 0;
    if (restart_req.exchange(false) && !locked)
      beat = 0, synced = false;
    if (run != was_playing || on != was_on)
    {
      synced = false;
      release_loop();
      if (!run)
        for (int i = 0; i < downs; ++i)
          take(down[i]), down[i].from = -1;
    }
    was_playing = run;
    was_on = on;
    if (locked && run)
      beat = b_in;
    if (run && synced && std::fabs(beat - prev_end) > 1e-4 + 2 * per)
      synced = false; // the time jumped
    block_run = run;
    block_b0 = beat;
    const bool recording = run && s[Record] > 0.5;
    for (Hand h; ui_hands.pop(h);)
      by_hand(s, h, recording);
    for (Hand h; midi_hands.pop(h);)
      by_hand(s, h, recording);
    const int aud = audition.exchange(-1);
    if (aud >= 0)
      start(s, aud, 100, 0, int(0.28 * rate));
    bool sounding = downs > 0;
    for (auto& v : voices)
      sounding = sounding || v.on;
    if (sounding)
      quiet = 0;
    const double steps = s[Bars] * 16;
    const auto tell_pos = [&] {
      const double p = beat * 4;
      pos_meter.store(run ? p - std::floor(p / steps) * steps : -1.0, std::memory_order_relaxed);
    };
    // Silent for longer than the echo and the reverb last, and with nothing to play: nothing to
    // work out.
    const double rest = std::max(4.0 * rate, 8.0 * ech_len);
    const bool plays = run && on && count.load(std::memory_order_acquire) > 0;
    if (!plays && !sounding && double(quiet) > rest)
    {
      for (int i = 0; i < n; ++i)
        L[i] = R[i] = 0.0;
      if (run)
        beat += n * per;
      prev_end = win_end = beat;
      tell_pos();
      level_meter.store(0, std::memory_order_relaxed);
      cut_meter.store(0, std::memory_order_relaxed);
      env_meter.store(0, std::memory_order_relaxed);
      sm_cut = s[Cutoff];
      return;
    }
    double peak = 0;
    for (int at = 0; at < n;)
    {
      const int m = std::min(kChunk, n - at);
      const double b0 = beat, b1 = b0 + m * per;
      sm_cut *= std::pow(s[Cutoff] / sm_cut, 1.0 - std::exp(-double(m) / (0.012 * rate)));
      for (int i = 0; i < m; ++i)
        L[at + i] = R[at + i] = 0.0;
      if (run)
      {
        move_beat = b0;
        if (on)
          sequence(s, b0, b1, swing);
      }
      else
        move_beat += m * per;
      // The keys that are held, one after the other.
      const double h0 = run ? b0 : idle_beat, h1 = h0 + m * per;
      if (s[Arp] > 0.5 && downs > 0)
        arpeggiate(hand_arp, s, h0, h1, swing_of(s, swing), [&](long long, int* c, int& vel, uint64_t& id) {
          id = 7;
          for (int i = 0; i < downs; ++i)
          {
            c[i] = down[i].note - 48 - int(s[Key]);
            vel = std::max(vel, down[i].vel);
            id = (id ^ uint64_t(down[i].note + 1)) * 1099511628211ull;
          }
          return downs;
        });
      idle_beat = h1;
      render(s, L + at, R + at, m, h0, run || s[Arp] > 0.5);
      effects(s, L + at, R + at, m, bpm);
      if (run)
        beat = b1;
      at += m;
    }
    prev_end = beat;
    const double to = std::pow(10.0, (s[Level] + s[Volume] + s[Trim]) / 20.0);
    const double to_l = to * std::min(1.0, 1.0 - s[Pan]), to_r = to * std::min(1.0, 1.0 + s[Pan]);
    const double c = 1.0 - std::exp(-1.0 / (0.010 * rate));
    for (int i = 0; i < n; ++i)
    {
      peak = std::max(peak, std::max(std::fabs(L[i]), std::fabs(R[i])));
      gain_l += c * (to_l - gain_l);
      gain_r += c * (to_r - gain_r);
      L[i] *= gain_l;
      R[i] *= gain_r;
    }
    quiet = peak > 3e-5 ? 0 : quiet + n;
    const double was = level_meter.load(std::memory_order_relaxed);
    level_meter.store(std::max(std::min(1.0, peak * std::pow(10.0, s[Trim] / 20.0)), was * std::exp(-n / (0.18 * rate))), std::memory_order_relaxed);
    tell_pos();
  }
};

// What was played, as a note of the loop: on the nearest sixteenth, in the two octaves there are.
inline Note note_from(const Take& t, int key, int steps)
{
  Note n;
  const long long g = std::llround(t.from * 4);
  n.start = int(g - (g >= 0 ? g / steps : -((-g + steps - 1) / steps)) * steps);
  n.len = std::clamp(int(std::llround((t.to - t.from) * 4)), 1, steps - n.start);
  n.pitch = t.note - 48 - key;
  while (n.pitch < 0)
    n.pitch += 12;
  while (n.pitch > kTopNote)
    n.pitch -= 12;
  n.vel = std::clamp(t.vel, 1, 127);
  return n;
}

} // namespace namb_synth
