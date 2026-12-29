// MIDI control: a table that maps a controller (a CC, or a note) to something to change: a
// parameter, a block on or off, tap tempo, the drum fill, the next or previous preset. Learned by
// moving the controller; kept in ~/Library/Application Support/NAM Blood/midi.json, shared by the
// app and the plugin.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "namb.h"

namespace namb_midi {

struct Map
{
  int target = 0;
  int kind = 0;  // 0 a CC, 1 a note
  int ch = -1;   // 0..15, or -1 for any channel
  int num = 0;   // the CC or note number
  int mode = 0;  // switches: 0 each press flips it, 1 on while the value is 64 or more
};

// Raw messages from the audio thread, for the main thread to act on.
struct Ring
{
  std::atomic<uint32_t> w{0}, r{0};
  uint32_t data[512] = {};
  void push(uint8_t status, uint8_t d1, uint8_t d2)
  {
    const uint32_t at = w.load(std::memory_order_relaxed);
    if (at - r.load(std::memory_order_acquire) >= 512)
      return; // full: drop it
    data[at % 512] = uint32_t(status) << 16 | uint32_t(d1) << 8 | d2;
    w.store(at + 1, std::memory_order_release);
  }
  bool pop(uint32_t& out)
  {
    const uint32_t at = r.load(std::memory_order_relaxed);
    if (at == w.load(std::memory_order_acquire))
      return false;
    out = data[at % 512];
    r.store(at + 1, std::memory_order_release);
    return true;
  }
};

struct Table
{
  std::mutex mu;
  std::vector<Map> maps;
  std::atomic<int> learn{-1};      // the target waiting for a controller, or -1
  std::atomic<uint32_t> version{0}; // bumped when the table changes
  std::atomic<uint32_t> changes{0}; // bumped when MIDI changed something the screen shows
  std::atomic<int> preset{-1};     // a preset to load: 0..127 by program, 1000 next, 999 previous
  bool programs = true;            // program change loads the preset with that number
  std::string last;                // what came in last, for people ("CC 20 · 127 · ch 1")
  uint8_t held[2][16][128] = {};   // the last value of each controller, to see a press
  Ring ring;
};

// Whether a target is a switch (on or off) rather than a value with a range.
inline bool is_switch(int target)
{
  if (target >= NAMB_MIDI_BLOCK && target < NAMB_MIDI_BLOCK + 256)
    return true;
  if (target >= NAMB_MIDI_TAP)
    return false;
  return target == NAMB_P_BYPASS || target == NAMB_P_TONE_ON || target == NAMB_P_DRUM_PLAY ||
         target == NAMB_P_METRO || target == NAMB_P_TUNER;
}

// Whether a target is an action that fires on a press.
inline bool is_action(int target) { return target >= NAMB_MIDI_TAP && target <= NAMB_MIDI_PRESET_PREV; }

// A value target's range: the parameter's.
inline bool range_of(int target, double& lo, double& hi)
{
  switch (target)
  {
    case NAMB_P_INPUT_DB: lo = -24; hi = 24; return true;
    case NAMB_P_OUTPUT_DB: lo = -40; hi = 12; return true;
    case NAMB_P_GATE_DB: lo = -100; hi = -20; return true;
    case NAMB_P_BASS:
    case NAMB_P_MID:
    case NAMB_P_TREBLE: lo = 0; hi = 10; return true;
    case NAMB_P_DRUM_TEMPO: lo = 40; hi = 240; return true;
    case NAMB_P_DRUM_LEVEL:
    case NAMB_P_METRO_DB: lo = -40; hi = 6; return true;
    default: return false;
  }
}

} // namespace namb_midi
