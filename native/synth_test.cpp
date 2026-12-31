// Tests of the looping synth (namb_synth.h) on its own.
//   synth_test              every check
//   synth_test wav DIR      each built-in sound and loop as a WAV file, to listen to and measure
#include <chrono>
#include <cstdio>
#include <fstream>

#include "namb_synth.h"

using namespace namb_synth;

namespace {

int failures = 0;
#define CHECK(ok, ...)                                      \
  do                                                        \
  {                                                         \
    std::printf("%s ", (ok) ? "ok  " : "FAIL");             \
    std::printf(__VA_ARGS__);                               \
    std::printf("\n");                                      \
    failures += (ok) ? 0 : 1;                               \
  } while (0)

constexpr double kFs = 48000;

struct Rig
{
  Machine* m = new Machine();
  double s[kFields];
  double beat = 0;
  double bpm = 120, swing = 50;
  bool run = true, locked = false;
  std::vector<double> l, r;
  Rig()
  {
    for (int f = 0; f < kFields; ++f)
      s[f] = kDefs[f].def;
    s[Level] = 0;
  }
  ~Rig() { delete m; }
  void use(const Sound& x)
  {
    for (int f = 0; f < kFields; ++f)
      if (is_sound(f))
        s[f] = x.v[f];
  }
  void use(const Loop& x)
  {
    s[Scale] = x.scale;
    for (int f = 0; f < kFields; ++f)
      if (is_loop(f))
        s[f] = x.v[f];
    m->set_notes(x.notes);
  }
  void play(double secs, int block = 128)
  {
    std::vector<double> a(static_cast<size_t>(block)), b(static_cast<size_t>(block));
    for (int n = int(secs * kFs / block); n > 0; --n)
    {
      m->process(a.data(), b.data(), block, kFs, s, run, bpm, swing, locked, beat);
      beat += block * bpm / (60 * kFs);
      l.insert(l.end(), a.begin(), a.end());
      r.insert(r.end(), b.begin(), b.end());
    }
  }
  double rms(double from, double to) const
  {
    double e = 0;
    size_t n = 0;
    for (size_t i = size_t(from * kFs); i < std::min(l.size(), size_t(to * kFs)); ++i, ++n)
      e += l[i] * l[i] + r[i] * r[i];
    return n ? std::sqrt(e / double(2 * n)) : 0;
  }
  // The frames where a note begins: loud after quiet.
  std::vector<double> starts(double floor) const
  {
    std::vector<double> out;
    int silent = 100000;
    for (size_t i = 0; i < l.size(); ++i)
      if (std::fabs(l[i]) > floor)
      {
        if (silent > 1200)
          out.push_back(double(i) / kFs);
        silent = 0;
      }
      else
        ++silent;
    return out;
  }
};

// A plain sound with nothing on it: a short, dry sine.
void plain_sound(Rig& t)
{
  t.s[Shape1] = 0;
  t.s[Cutoff] = 18000;
  t.s[Reso] = 0;
  t.s[Attack] = 0.001;
  t.s[Decay] = 4;
  t.s[Sustain] = 1;
  t.s[Release] = 0.01;
  t.s[FAttack] = 0.001;
}

void write_wav(const std::string& path, const Rig& t)
{
  std::ofstream f(path, std::ios::binary);
  const uint32_t n = uint32_t(t.l.size()), bytes = n * 8, rate = 48000;
  const auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
  const auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
  f << "RIFF";
  u32(36 + bytes);
  f << "WAVEfmt ";
  u32(16), u16(3), u16(2), u32(rate), u32(rate * 8), u16(8), u16(32);
  f << "data";
  u32(bytes);
  for (uint32_t i = 0; i < n; ++i)
    for (const double v : {t.l[i], t.r[i]})
    {
      const float x = float(v);
      f.write(reinterpret_cast<const char*>(&x), 4);
    }
}

Loop loop_named(const char* name)
{
  for (const auto& d : kLoops)
    if (std::string(d.name) == name)
      return loop_from(d);
  std::printf("no loop %s\n", name);
  std::exit(1);
}

Loop loop_for(const Sound& x) { return loop_named(x.group == "Bass" || x.name == "Wobble" ? "Root eighths" : x.group == "Leads" || x.group == "Plucks" ? "Night drive" : "Four chords"); }

double pitch_of(const std::vector<double>& x, size_t from, size_t n)
{
  // Zero crossings of a sine, counted between the first and the last.
  double first = -1, last = -1;
  int k = 0;
  for (size_t i = from + 1; i < from + n; ++i)
    if (x[i - 1] < 0 && x[i] >= 0)
    {
      const double t = double(i - 1) + -x[i - 1] / (x[i] - x[i - 1]);
      if (first < 0)
        first = t;
      last = t;
      ++k;
    }
  return k > 1 ? (k - 1) * kFs / (last - first) : 0;
}

} // namespace

int main(int argc, char** argv)
{
  if (argc > 2 && std::string(argv[1]) == "wav")
  {
    int i = 0;
    for (const auto& d : kSounds)
    {
      Rig t;
      t.bpm = 110;
      const Sound x = sound_from(d);
      t.use(x);
      t.use(loop_for(x));
      t.play(10);
      write_wav(std::string(argv[2]) + "/sound" + std::to_string(10 + i++) + " " + d.name + ".wav", t);
    }
    i = 0;
    for (const auto& d : kLoops)
    {
      Rig t;
      t.bpm = 110;
      const Loop x = loop_from(d);
      for (const auto& q : kSounds)
        if (std::string(q.name) == (x.group == "Bass" ? "Round bass" : x.group == "Riffs" ? "Pluck" : "Soft keys"))
          t.use(sound_from(q));
      t.use(x);
      t.play(10);
      write_wav(std::string(argv[2]) + "/loop" + std::to_string(10 + i++) + " " + d.name + ".wav", t);
    }
    return 0;
  }

  // Notes and lists.
  {
    const auto v = tidy_notes({{0, 8, 5, 100}, {4, 4, 5, 90}, {15, 9, 3, 200}, {20, 1, 1, 50}, {2, 2, 30, 80}}, 16);
    CHECK(v.size() == 4 && v[0].len == 4, "a note is cut short by the next at the same pitch, and what is past the end is gone");
    CHECK(v.back().start == 15 && v.back().len == 1 && v.back().vel == 127, "a note never runs past the loop's end");
    CHECK(notes_from_text(notes_text(v)) == v, "notes survive being written down and read back");
    bool ok = true, inside = true;
    for (const auto& d : kLoops)
    {
      const Loop x = loop_from(d);
      ok = ok && !x.notes.empty() && x.notes == tidy_notes(x.notes, x.bars() * 16);
      const ScaleDef& sc = kScales[x.scale];
      for (const auto& n : x.notes)
        if (std::find(sc.t, sc.t + sc.n, n.pitch % 12) == sc.t + sc.n)
          inside = false, std::printf("     %s has %d, outside its scale\n", d.name, n.pitch);
      Loop back;
      ok = ok && loop_from_json(loop_json(x), back) && back.notes == x.notes && back.scale == x.scale && std::equal(x.v, x.v + kFields, back.v);
    }
    CHECK(ok, "every built-in loop has notes, and reads back as it was written");
    CHECK(inside, "and stays in its scale");
    bool known = true;
    for (const auto& d : kSounds)
    {
      const Sound x = sound_from(d);
      Sound back;
      known = known && sound_from_json(sound_json(x), back) && std::equal(x.v, x.v + kFields, back.v);
      // Every word in it is a setting's name and a number.
      std::string t = d.text, w;
      size_t at = 0;
      for (int k = 0; at < t.size(); ++k)
      {
        const size_t e = std::min(t.find(' ', at), t.size());
        w = t.substr(at, e - at);
        at = e + 1;
        bool found = k % 2 == 1;
        for (int f = 0; f < kFields; ++f)
          found = found || (is_sound(f) && w == kDefs[f].key);
        if (!found)
          known = false, std::printf("     %s: what is \"%s\"?\n", d.name, w.c_str());
      }
    }
    CHECK(known, "every built-in sound names only settings there are, and reads back as it was written");
    bool scales = true;
    for (int a = 0; a < kScaleCount; ++a)
      for (int b = 0; b < kScaleCount; ++b)
        for (int p = 0; p <= kTopNote; ++p)
        {
          const int q = rescale(p, a, b);
          scales = scales && q >= 0 && q <= kTopNote && std::find(kScales[b].t, kScales[b].t + kScales[b].n, q % 12) != kScales[b].t + kScales[b].n;
        }
    CHECK(scales && rescale(4, 0, 1) == 3 && rescale(16, 0, 1) == 15, "notes move into a new scale: a major third becomes a minor one");
  }

  // Pitch and time.
  {
    Rig t;
    plain_sound(t);
    t.s[Bars] = 1;
    t.m->set_notes({{0, 16, 0, 100}});
    t.play(1.5);
    const double hz = pitch_of(t.l, 24000, 24000);
    CHECK(std::fabs(1200 * std::log2(hz / 220.0)) < 1, "A plays A: %.3f Hz", hz);
    t.s[Octave] = -1;
    t.play(0.4);
    const double low = pitch_of(t.l, t.l.size() - 14400, 14400);
    CHECK(std::fabs(1200 * std::log2(low / 110.0)) < 1, "an octave down follows at once, under a held note: %.3f Hz", low);
  }
  for (const double swing : {50.0, 66.0})
  {
    Rig t;
    plain_sound(t);
    t.swing = swing;
    t.s[Bars] = 1;
    t.m->set_notes({{0, 1, 12, 127}, {3, 1, 12, 127}, {8, 1, 12, 127}, {14, 1, 12, 127}});
    t.play(4.2, swing > 60 ? 97 : 256);
    const auto at = t.starts(0.01);
    double worst = 0;
    const int steps[] = {0, 3, 8, 14};
    for (size_t i = 0; i < std::min(at.size(), size_t(8)); ++i)
      worst = std::max(worst, std::fabs(at[i] - (double(i / 4) * 2 + steps[i % 4] * 0.125 + (steps[i % 4] % 2 ? (swing / 50 - 1) * 0.125 : 0))));
    CHECK(at.size() == 9 && worst < 0.002, "notes land on their steps, round and round, swing %.0f%%: %zu starts, %.2f ms off at most", swing, at.size(), worst * 1000);
  }
  {
    // The drums come in: the loop goes over to their time, and back to its own when they stop.
    Rig t;
    plain_sound(t);
    t.s[Bars] = 1;
    t.m->set_notes({{0, 2, 12, 127}});
    t.play(1.3);
    t.beat = 0;
    t.locked = true;
    t.l.clear(), t.r.clear();
    t.play(2.5);
    const auto at = t.starts(0.01);
    CHECK(at.size() == 2 && at[0] < 0.002 && std::fabs(at[1] - 2) < 0.002, "it starts over with the drums and stays with them");
    t.locked = false;
    t.l.clear(), t.r.clear();
    t.play(2);
    const auto on = t.starts(0.01);
    CHECK(on.size() == 1 && std::fabs(on[0] - 1.5) < 0.01, "and keeps the beat when they stop: %.3f s", on.empty() ? -1.0 : on[0]);
  }
  {
    // Joining a long note in the middle, as when a DAW starts in the middle of a bar.
    Rig t;
    plain_sound(t);
    t.s[Bars] = 4;
    t.m->set_notes({{0, 64, 12, 127}});
    t.beat = 6.3;
    t.locked = true;
    t.play(0.3);
    CHECK(t.rms(0.1, 0.3) > 0.05, "a long note under way sounds when the song starts in the middle of it");
    t.m->set_notes({});
    t.play(0.3);
    CHECK(t.rms(0.45, 0.6) < 1e-4, "and stops when it is taken out of the loop");
  }
  {
    Rig t;
    plain_sound(t);
    t.s[Bars] = 1;
    t.s[Arp] = 1;
    t.s[ArpRate] = 1;
    t.m->set_notes({{0, 16, 0, 100}, {0, 16, 4, 100}, {0, 16, 7, 100}});
    t.play(1.5);
    const double want[] = {220, 277.183, 329.628, 440, 554.365, 659.255};
    double worst = 0;
    for (int i = 0; i < 6; ++i)
      worst = std::max(worst, std::fabs(1200 * std::log2(pitch_of(t.l, size_t((i * 0.25 + 0.05) * kFs), 6000) / want[i])));
    CHECK(worst < 8, "an arpeggio climbs the chord and on into the next octave: %.1f cents off at most", worst);
  }
  {
    Rig t;
    plain_sound(t);
    t.s[Bars] = 1;
    t.s[Mono] = 1;
    t.s[Glide] = 0.1;
    t.m->set_notes({{0, 6, 0, 100}, {4, 4, 12, 100}});
    t.play(0.95);
    const double mid = pitch_of(t.l, size_t(0.515 * kFs), 700), end = pitch_of(t.l, size_t(0.8 * kFs), 4000);
    CHECK(mid > 230 && mid < 435 && std::fabs(end - 440) < 2, "one note at a time slides into the next: %.0f Hz on the way to %.0f", mid, end);
    double jump = 0;
    for (size_t i = size_t(0.4 * kFs); i < size_t(0.7 * kFs); ++i)
      jump = std::max(jump, std::fabs(t.l[i] - t.l[i - 1]));
    CHECK(jump < 0.04, "without a click: %.4f", jump);
  }

  // Sets: three parts that name sounds and loops there are, all in one scale.
  {
    bool ok = true;
    for (const auto& d : kSets)
    {
      const Set x = set_from(d);
      for (const auto& p : x.part)
      {
        if (p.sound.name.empty() || p.loop.notes.empty() || p.loop.scale != x.part[0].loop.scale)
          ok = false, std::printf("     %s: \"%s\" with \"%s\"\n", d.name, p.sound.name.c_str(), p.loop.name.c_str());
      }
      Set back;
      ok = ok && set_from_json(set_json(x), back) && back.name == x.name;
      for (int k = 0; k < kParts; ++k)
        ok = ok && back.part[k].loop.notes == x.part[k].loop.notes && std::equal(x.part[k].mix, x.part[k].mix + kFields, back.part[k].mix) &&
             std::equal(x.part[k].sound.v, x.part[k].sound.v + kFields, back.part[k].sound.v);
    }
    CHECK(ok, "every built-in set has its three sounds and loops, and reads back as it was written");
    Sound old;
    const bool read = sound_from_json(nlohmann::json::parse(R"({"settings":{"attack":0.7,"delay":0.5}})"), old);
    CHECK(read && old.v[FAttack] == 0.7 && std::fabs(old.v[Feedback] - 0.485) < 1e-9, "a sound from before a setting was there keeps the way it sounded");
  }

  // How a loop is played: its own swing, notes left out, loosely, eight bars, and a part that is off.
  {
    Rig t;
    plain_sound(t);
    t.s[Bars] = 1;
    t.s[Swing] = 66;
    t.m->set_notes({{0, 1, 12, 127}, {3, 1, 12, 127}});
    t.play(1);
    const auto at = t.starts(0.01);
    CHECK(at.size() == 2 && std::fabs(at[1] - (0.375 + 0.04)) < 0.002, "a loop has a swing of its own: %.3f s", at.size() > 1 ? at[1] : -1.0);
  }
  {
    Rig a, b;
    for (Rig* t : {&a, &b})
    {
      plain_sound(*t);
      t->s[Bars] = 1;
      std::vector<Note> v;
      for (int i = 0; i < 8; ++i)
        v.push_back({i * 2, 1, 12, 127, 5});
      t->m->set_notes(v);
      t->play(20, t == &a ? 128 : 353);
    }
    const auto x = a.starts(0.01), y = b.starts(0.01);
    bool same = x.size() == y.size();
    for (size_t i = 0; same && i < x.size(); ++i)
      same = std::fabs(x[i] - y[i]) < 0.001;
    CHECK(x.size() > 25 && x.size() < 55 && same, "a note with a chance of 5 in 10 plays about half the time (%zu of 80), the same ones each time", x.size());
  }
  {
    Rig t;
    plain_sound(t);
    t.s[Bars] = 8;
    t.s[Human] = 1;
    t.m->set_notes({{0, 1, 12, 127}, {60, 1, 12, 127}, {124, 1, 12, 127}});
    t.play(17);
    const auto at = t.starts(0.005);
    const double want[] = {0, 7.5, 15.5, 16};
    bool ok = at.size() == 4;
    for (size_t i = 0; ok && i < 4; ++i)
      ok = at[i] >= want[i] - 0.001 && at[i] < want[i] + 0.052;
    CHECK(ok, "eight bars go round, and played loosely each note is a little late at most");
  }
  {
    Rig t;
    plain_sound(t);
    t.s[Bars] = 1;
    t.m->set_notes({{0, 16, 12, 127}});
    t.play(0.6);
    t.s[On] = 0;
    t.play(6);
    const bool gone = t.rms(1, 6.5) < 1e-5;
    t.s[On] = 1;
    t.play(0.7);
    CHECK(gone && t.rms(6.7, 7.2) > 0.05, "a part that is off is silent, and comes back in the middle of its note");
  }

  // Played by hand.
  const auto key = [](Rig& t, int note, double vel) { t.m->midi_hands.push({Hand::KeyDown, uint8_t(note), float(vel)}); };
  {
    Rig t;
    plain_sound(t);
    t.run = false;
    key(t, 69, 1);
    t.play(0.5);
    const double hz = pitch_of(t.l, 6000, 12000);
    const double loud = t.rms(0.2, 0.5);
    key(t, 69, 0);
    t.play(0.3);
    const bool off = t.rms(0.7, 0.8) < 1e-4;
    key(t, 69, 0.3);
    t.play(0.4);
    CHECK(std::fabs(hz - 440) < 0.5 && off && t.rms(1, 1.2) < loud * 0.4, "a key plays its note while it is down (%.1f Hz), softer when it is hit softly", hz);
    t.m->midi_hands.push({Hand::Pedal, 0, 1});
    key(t, 69, 0);
    t.play(0.4);
    const bool holds = t.rms(1.4, 1.6) > 0.01;
    t.m->midi_hands.push({Hand::Pedal, 0, 0});
    t.play(0.4);
    CHECK(holds && t.rms(1.9, 2.0) < 1e-4, "the pedal holds it");
    key(t, 69, 1);
    t.m->midi_hands.push({Hand::Bend, 0, 1});
    t.play(0.5);
    const double up = pitch_of(t.l, t.l.size() - 12000, 12000);
    CHECK(std::fabs(up - 493.88) < 0.6, "the bend wheel goes up two semitones: %.1f Hz", up);
    t.m->midi_hands.push({Hand::AllOff});
    t.play(0.3);
    CHECK(t.rms(2.7, 2.8) < 1e-4, "and everything stops when told to");
  }
  {
    Rig t;
    plain_sound(t);
    t.s[Mono] = 1;
    t.run = false;
    key(t, 57, 1), t.play(0.3), key(t, 64, 1), t.play(0.3);
    const double hi = pitch_of(t.l, t.l.size() - 9600, 9600);
    key(t, 64, 0), t.play(0.3);
    const double lo = pitch_of(t.l, t.l.size() - 9600, 9600);
    CHECK(std::fabs(hi - 329.63) < 1 && std::fabs(lo - 220) < 1, "one note at a time goes back to the key that is still down");
  }
  {
    Rig t;
    plain_sound(t);
    t.s[Arp] = 1;
    t.s[ArpRate] = 1;
    t.s[ArpOct] = 1;
    t.s[Gate] = 0.5;
    t.run = false;
    key(t, 57, 1), key(t, 64, 1);
    t.play(1);
    const double a = pitch_of(t.l, size_t(0.02 * kFs), 4000), b = pitch_of(t.l, size_t(0.27 * kFs), 4000), c = pitch_of(t.l, size_t(0.52 * kFs), 4000);
    CHECK(t.starts(0.01).size() == 4 && std::fabs(a - 220) < 3 && std::fabs(b - 329.6) < 3 && std::fabs(c - 220) < 3, "held keys are played by the arpeggio, also with the loop stopped");
    key(t, 57, 0), key(t, 64, 0);
    t.play(0.6);
    CHECK(t.rms(1.3, 1.6) < 1e-4, "until they are let go");
  }
  {
    // Recording: what is played over the loop, on the nearest sixteenth.
    Rig t;
    plain_sound(t);
    t.s[Bars] = 2;
    t.s[Record] = 1;
    t.play(4.0 + 1.01); // the second time round, a bit after beat 2
    key(t, 60, 0.8);
    t.play(0.49);
    key(t, 60, 0);
    t.play(0.1);
    Take k;
    const bool got = t.m->takes.pop(k);
    const Note n = note_from(k, 9, 32);
    CHECK(got && n.start == 8 && n.len == 4 && n.pitch == 3 && n.vel == 102, "what is played while recording lands on the nearest sixteenth: %d+%d:%d at %d", n.start, n.len, n.pitch, n.vel);
  }

  // Each setting of the sound is heard, and nothing it does clicks or runs away.
  {
    const auto run_with = [&](int f, double v) {
      Rig t;
      t.use(sound_from({"", "", "shape 2.6 shape2 1 mix2 .4 spread .4 sub .2 cutoff 1500 reso .3 sweep .4 decay .3 sustain .6 release .1 move_filter .3 move_pitch .1 move2_amount .4 chorus .3 drive .4 delay .4 reverb .3 phaser .3"}));
      t.s[f] = tidy(f, v);
      t.s[Bars] = 1;
      t.m->set_notes({{0, 6, 0, 60}, {4, 4, 7, 120}, {10, 5, 12, 90}});
      t.play(2.2);
      return t.l;
    };
    const auto plain_run = run_with(Octave, 0);
    std::string dead;
    for (int f = 0; f < kFields; ++f)
    {
      if (!is_sound(f) || f == Mono)
        continue;
      const double v = kDefs[f].def < kDefs[f].hi ? kDefs[f].hi : kDefs[f].lo;
      auto x = run_with(f, f == Width ? 0.15 : v);
      double d = 0;
      for (size_t i = 0; i < x.size(); ++i)
        d += std::fabs(x[i] - plain_run[i]);
      if (d / double(x.size()) < 1e-4)
        dead += std::string(dead.empty() ? "" : ", ") + kDefs[f].key;
    }
    CHECK(dead.empty(), "every setting of a sound is heard%s%s", dead.empty() ? "" : "; not: ", dead.c_str());
    // A square slow wave on the volume, on a low sine: any step would stand out.
    Rig t;
    plain_sound(t);
    t.s[LShape] = 3;
    t.s[LVolume] = 1;
    t.s[LRate] = 5;
    t.s[Bars] = 1;
    t.m->set_notes({{0, 16, 0, 127}});
    t.play(1.9);
    double jump = 0;
    for (size_t i = 4800; i < t.l.size(); ++i)
      jump = std::max(jump, std::fabs(t.l[i] - t.l[i - 1]));
    CHECK(jump < 0.03, "a square slow wave on the volume doesn't click: %.4f", jump);
  }

  // It stops, rings out, and costs nothing when silent. A key can be played by hand meanwhile.
  {
    Rig t;
    t.use(sound_from(kSounds[2]));
    t.use(loop_from(kLoops[0]));
    t.play(3);
    t.run = false;
    t.play(20);
    CHECK(t.rms(3, 3.5) > 1e-3 && t.rms(22, 23) == 0, "it rings out when stopped, then is silent");
    t.m->audition.store(12);
    t.play(1);
    CHECK(t.rms(23, 23.4) > 1e-3, "a key played by hand sounds while it is stopped");
  }

  // Every sound: finite, neither faint nor too loud, no standing offset, no clicks when the loop
  // stops, and quick.
  bool finite = true, offset = true;
  double slowest = 0;
  std::string slow_name;
  for (const auto& d : kSounds)
  {
    Rig t;
    t.use(sound_from(d));
    t.use(loop_from(kLoops[0]));
    const auto t0 = std::chrono::steady_clock::now();
    t.play(8);
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() / 8 * 100;
    if (took > slowest)
      slowest = took, slow_name = d.name;
    double mean = 0, top = 0;
    for (size_t i = 0; i < t.l.size(); ++i)
    {
      finite = finite && std::isfinite(t.l[i]) && std::isfinite(t.r[i]);
      mean += t.l[i] / double(t.l.size());
      top = std::max({top, std::fabs(t.l[i]), std::fabs(t.r[i])});
    }
    offset = offset && std::fabs(mean) < 0.003;
    if (top > 1.6 || t.rms(1, 8) < 0.01)
      CHECK(false, "%s: peak %.2f, rms %.3f", d.name, top, t.rms(1, 8));
  }
  CHECK(finite && offset, "every sound stays finite and centered");
  CHECK(slowest < 12, "the slowest, %s, takes %.1f%% of a core", slow_name.c_str(), slowest);

  // Anything the knobs and the dice can do.
  {
    Dice d{12345};
    double top = 0;
    bool ok = true;
    for (int i = 0; i < 300; ++i)
    {
      Rig t;
      for (int f = 0; f < kFields; ++f)
        t.s[f] = tidy(f, kDefs[f].lo + d.real() * (kDefs[f].hi - kDefs[f].lo));
      t.s[Trim] = 0;
      t.s[Level] = 0;
      if (i % 2)
        t.use(random_sound(uint32_t(i) * 7919));
      const auto notes = random_notes(uint32_t(i) * 104729, int(t.s[Scale]), int(t.s[Bars]));
      ok = ok && !notes.empty() && notes == tidy_notes(notes, int(t.s[Bars]) * 16);
      for (const auto& n : notes)
        ok = ok && std::find(kScales[int(t.s[Scale])].t, kScales[int(t.s[Scale])].t + kScales[int(t.s[Scale])].n, n.pitch % 12) != kScales[int(t.s[Scale])].t + kScales[int(t.s[Scale])].n;
      t.m->set_notes(notes);
      t.bpm = 60 + 140 * d.real();
      t.play(1);
      // Every knob turned at once, as when another sound is picked.
      t.use(random_sound(uint32_t(i) * 31));
      t.s[Trim] = 0;
      t.play(0.7);
      for (size_t k = 0; k < t.l.size(); ++k)
      {
        ok = ok && std::isfinite(t.l[k]) && std::isfinite(t.r[k]);
        top = std::max({top, std::fabs(t.l[k]), std::fabs(t.r[k])});
      }
    }
    CHECK(ok && top < 6, "300 sounds and loops at random: all finite, in their scale, peak %.2f", top);
  }

  std::printf(failures ? "%d failed\n" : "all checks passed\n", failures);
  return failures ? 1 : 0;
}
