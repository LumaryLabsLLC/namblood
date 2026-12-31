// namb_circuit.h: pedals the player wires up, played from their schematic.
//
// A design is a list of parts on a grid and the wires between them, kept as text (see `parse`).
// `Circuit` turns it into nets, checks it, and solves it sample by sample at eight times the
// engine's rate:
//
//   - Everything linear is worked out ahead, and again only when a knob turns: how the voltages
//     that matter follow from the capacitors, the supplies and the currents of the diodes and
//     transistors. Each step then only looks for those currents, with Newton's method. This is
//     the nodal DK method (D. T. Yeh, J. S. Abel and J. O. Smith, "Automated physical modeling
//     of nonlinear audio circuits for real-time audio effects", IEEE TASLP, 2010).
//   - An op-amp's output is a voltage that nothing after it can change, so the circuit is cut
//     there into sections that are solved one after another. Small sections are much cheaper
//     than one large one. A section holds every part whose voltages depend on each other.
//
// Building allocates and belongs on the UI thread. `Circuit::process` never allocates or locks.
//
// The parts are textbook models: diodes by Shockley's law, transistors by Ebers and Moll,
// field-effect transistors by the square law, op-amps with a bandwidth, a slew rate and rails.
// Their figures are typical ones, not measurements of particular units.
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace namb_circuit
{

constexpr int kKnobs = 24;         // knobs and switches on a pedal's face
constexpr int kMaxParts = 400;
constexpr int kMaxWires = 1000;
constexpr int kMaxNodes = 64;      // unknown voltages in one section
constexpr int kMaxPorts = 16;      // diode, transistor and op-amp voltages in one section
constexpr double kVolts = 3.0;     // volts at the pedal's input for a full-scale sample
constexpr double kSupply = 9.0;
constexpr double kThermal = 0.02585;

// ---------------------------------------------------------------------------
// The design

enum class Kind { In, Out, Gnd, V9, Vref, R, C, L, Pot, Switch, Diode, Npn, Pnp, Jfet, OpAmp, Delay, Reverb, Lfo, Opto };

struct KindInfo
{
  Kind kind;
  const char* id;     // in the text
  const char* letter; // names parts: R1, C2 ...
  int pins;
  std::array<std::array<int, 2>, 3> at; // where the pins are, unrotated
};

// The editor draws the same places (`pedal_pins` in src/pedal.blood).
inline const std::vector<KindInfo>& kinds()
{
  static const std::vector<KindInfo> list = {
    {Kind::In, "in", "IN", 1, {{{2, 0}}}},
    {Kind::Out, "out", "OUT", 1, {{{-2, 0}}}},
    {Kind::Gnd, "gnd", "GND", 1, {{{0, 0}}}},
    {Kind::V9, "v9", "9V", 1, {{{0, 0}}}},
    {Kind::Vref, "vref", "4.5V", 1, {{{0, 0}}}},
    {Kind::R, "r", "R", 2, {{{-2, 0}, {2, 0}}}},
    {Kind::C, "c", "C", 2, {{{-2, 0}, {2, 0}}}},
    {Kind::L, "l", "L", 2, {{{-2, 0}, {2, 0}}}},
    {Kind::Pot, "pot", "P", 3, {{{-2, 0}, {0, 2}, {2, 0}}}},       // low end, wiper, high end
    {Kind::Switch, "sw", "S", 3, {{{-2, 0}, {2, -1}, {2, 1}}}},    // common, up, down
    {Kind::Diode, "d", "D", 2, {{{-2, 0}, {2, 0}}}},               // anode, cathode
    {Kind::Npn, "npn", "Q", 3, {{{-2, 0}, {1, -2}, {1, 2}}}},      // base, collector, emitter
    {Kind::Pnp, "pnp", "Q", 3, {{{-2, 0}, {1, 2}, {1, -2}}}},      // base, collector, emitter
    {Kind::Jfet, "jfet", "J", 3, {{{-2, 0}, {1, -2}, {1, 2}}}},    // gate, drain, source
    {Kind::OpAmp, "opamp", "U", 3, {{{-3, 1}, {-3, -1}, {3, 0}}}}, // +, -, output
    {Kind::Delay, "delay", "U", 3, {{{-3, 0}, {0, 3}, {3, 0}}}},   // in, time, out
    {Kind::Reverb, "reverb", "U", 3, {{{-3, 0}, {0, 3}, {3, 0}}}}, // in, decay, out
    {Kind::Lfo, "lfo", "U", 2, {{{0, 3}, {3, 0}}}},                // rate, out
    {Kind::Opto, "opto", "K", 3, {{{-2, 0}, {1, -2}, {1, 2}}}},    // light, one end, other end
  };
  return list;
}

inline const KindInfo& info(Kind k) { return kinds()[size_t(k)]; }

// The parts that work by themselves, a sample at a time, and give a voltage that nothing can change.
inline bool is_chip(Kind k) { return k == Kind::Delay || k == Kind::Reverb || k == Kind::Lfo; }
// Their pins: where a resistor to ground sets the time, and the output.
inline int time_pin(Kind k) { return k == Kind::Lfo ? 0 : 1; }
inline int out_pin(Kind k) { return k == Kind::Lfo ? 1 : 2; }

struct Part
{
  int id = 0;
  Kind kind = Kind::R;
  int x = 0, y = 0;
  int rot = 0;         // quarter turns clockwise; + 4 when flipped top to bottom first
  double value = 0;    // ohms, farads, henries
  std::string model;   // which diode, transistor or op-amp
  int taper = 0;       // of a pot: 0 linear, 1 audio, 2 reverse audio
  int knob = -1;       // its place on the pedal's face, 0..7; -1 for a trimmer inside
  double pos = 5.0;    // where a pot starts, 0..10; a switch: 0 up, 10 down
  std::string label;   // a knob's name
};

// From one grid point to another in one bend: along x first (0) or along y first (1).
struct Wire
{
  int x1 = 0, y1 = 0, x2 = 0, y2 = 0, bend = 0;
};

struct Design
{
  std::string name;
  int color = 0;
  // Built from ready-made pieces: which ones, kept as the editor wrote it.
  bool easy = false;
  std::string pieces;
  std::vector<Part> parts;
  std::vector<Wire> wires;
};

inline std::array<int, 2> pin_at(const Part& p, int pin)
{
  auto [x, y] = info(p.kind).at[size_t(pin)];
  if (p.rot & 4)
    y = -y;
  for (int i = 0; i < (p.rot & 3); ++i)
  {
    const int t = x;
    x = -y;
    y = t;
  }
  return {p.x + x, p.y + y};
}

// What a part is called in messages: R1, C2 ... The id counts over all parts.
inline std::string part_name(const Part& p)
{
  if (!p.label.empty() && (p.kind == Kind::Pot || p.kind == Kind::Switch))
    return p.label;
  if (p.kind == Kind::In)
    return "The input";
  if (p.kind == Kind::Out)
    return "The output";
  if (p.kind == Kind::Gnd || p.kind == Kind::V9 || p.kind == Kind::Vref)
    return info(p.kind).letter;
  return info(p.kind).letter + std::to_string(p.id);
}

inline std::string number(double v)
{
  char b[40];
  std::snprintf(b, sizeof b, "%.6g", v);
  return b;
}

// The text form, one thing a line:
//   nbpedal 1
//   name NAME
//   color N
//   part ID KIND X Y ROT VALUE MODEL TAPER KNOB POS LABEL     (MODEL "-" for none)
//   wire X1 Y1 X2 Y2 BEND
inline std::string write(const Design& d)
{
  std::ostringstream s;
  s << "nbpedal 1\nname " << d.name << "\ncolor " << d.color << "\n";
  if (d.easy)
    s << "easy" << (d.pieces.empty() ? "" : " ") << d.pieces << "\n";
  for (const Part& p : d.parts)
    s << "part " << p.id << ' ' << info(p.kind).id << ' ' << p.x << ' ' << p.y << ' ' << p.rot << ' ' << number(p.value) << ' '
      << (p.model.empty() ? "-" : p.model) << ' ' << p.taper << ' ' << p.knob << ' ' << number(p.pos) << (p.label.empty() ? "" : " ") << p.label << "\n";
  for (const Wire& w : d.wires)
    s << "wire " << w.x1 << ' ' << w.y1 << ' ' << w.x2 << ' ' << w.y2 << ' ' << w.bend << "\n";
  return s.str();
}

// Reads the text form. Throws std::runtime_error when it is not a pedal, or holds something no
// editor writes: the file may come from anyone.
// The first `most` bytes at the most, never half a letter.
inline std::string cut(std::string s, size_t most)
{
  if (s.size() <= most)
    return s;
  while (most > 0 && (static_cast<unsigned char>(s[most]) & 0xC0) == 0x80)
    --most;
  s.resize(most);
  return s;
}

inline Design parse(const std::string& text)
{
  Design d;
  std::istringstream in(text);
  std::string line;
  auto trim = [](std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == ' '))
      s.pop_back();
    size_t a = 0;
    while (a < s.size() && s[a] == ' ')
      ++a;
    return s.substr(a);
  };
  if (!std::getline(in, line) || trim(line) != "nbpedal 1")
    throw std::runtime_error("not a NAM Blood pedal");
  auto grid = [](int v) { return v >= -1000 && v <= 1000; };
  std::array<bool, kKnobs> taken{};
  while (std::getline(in, line))
  {
    std::istringstream w(line);
    std::string word;
    w >> word;
    if (word == "name")
    {
      std::getline(w, d.name);
      d.name = cut(trim(d.name), 120);
    }
    else if (word == "color")
      w >> d.color;
    else if (word == "easy")
    {
      d.easy = true;
      std::getline(w, d.pieces);
      d.pieces = trim(d.pieces).substr(0, 200);
    }
    else if (word == "part")
    {
      Part p;
      std::string kind, value, pos;
      if (!(w >> p.id >> kind >> p.x >> p.y >> p.rot >> value >> p.model >> p.taper >> p.knob >> pos))
        throw std::runtime_error("a part of the pedal can't be read");
      p.value = std::strtod(value.c_str(), nullptr);
      p.pos = std::strtod(pos.c_str(), nullptr);
      std::getline(w, p.label);
      p.label = cut(trim(p.label), 60);
      bool found = false;
      for (const KindInfo& k : kinds())
        if (kind == k.id)
        {
          p.kind = k.kind;
          found = true;
        }
      if (!found)
        throw std::runtime_error("the pedal has a part this version doesn't know: " + kind.substr(0, 20));
      if (!grid(p.x) || !grid(p.y) || p.rot < 0 || p.rot > 7 || p.taper < 0 || p.taper > 2 || !std::isfinite(p.value) || !std::isfinite(p.pos))
        throw std::runtime_error("a part of the pedal is out of range");
      if (p.model == "-")
        p.model.clear();
      p.pos = std::clamp(p.pos, 0.0, 10.0);
      if (p.kind != Kind::Pot && p.kind != Kind::Switch)
        p.knob = -1;
      if (p.knob < 0 || p.knob >= kKnobs || taken[size_t(p.knob)])
        p.knob = -1;
      else
        taken[size_t(p.knob)] = true;
      d.parts.push_back(p);
      if (d.parts.size() > size_t(kMaxParts))
        throw std::runtime_error("the pedal has too many parts");
    }
    else if (word == "wire")
    {
      Wire r;
      if (!(w >> r.x1 >> r.y1 >> r.x2 >> r.y2 >> r.bend) || !grid(r.x1) || !grid(r.y1) || !grid(r.x2) || !grid(r.y2))
        throw std::runtime_error("a wire of the pedal can't be read");
      r.bend = r.bend ? 1 : 0;
      d.wires.push_back(r);
      if (d.wires.size() > size_t(kMaxWires))
        throw std::runtime_error("the pedal has too many wires");
    }
  }
  return d;
}

// ---------------------------------------------------------------------------
// Part data

struct DiodeModel { const char* id; double is, nvt; };
struct BjtModel { const char* id; double is, beta; };
struct JfetModel { const char* id; double beta, pinch; };
struct OpAmpModel { const char* id; double bandwidth, slew, low, high; };
// A delay chip with its clock and filters: seconds at the ends of its range, the stages of a bucket
// brigade (0: it keeps bits, not charges), and the volts it holds either way before it clips.
struct DelayModel { const char* id; double shortest, longest, stages, loud; };

// A reverb unit, a tank or a brick in one box: the seconds its tail takes to fall by 60 dB at the ends
// of its range, where its treble ends, how large the space is (0: springs), how much sooner the
// treble dies than the rest, how long before it answers, and what brings it to its input's level.
struct ReverbModel { const char* id; double shortest, longest, corner, size, damp, wait, level; };

constexpr DiodeModel kDiodes[] = {
  {"1N4148", 2.52e-9, 0.0453}, // silicon, about 0.6 V
  {"1N34A", 2.0e-7, 0.0336},   // germanium, about 0.3 V
  {"LED", 2.3e-18, 0.05},      // a red one, about 1.7 V
  {"BAT41", 1.0e-8, 0.0285},   // Schottky
};
constexpr BjtModel kNpn[] = {{"2N3904", 6.7e-15, 200}, {"2N5088", 5.9e-15, 500}, {"BC108", 1.8e-14, 330}, {"AC127", 1.0e-7, 90}};
constexpr BjtModel kPnp[] = {{"2N3906", 1.4e-14, 180}, {"2N5087", 6.7e-15, 350}, {"AC128", 1.0e-7, 90}};
constexpr JfetModel kJfets[] = {{"2N5457", 1.33e-3, -1.5}, {"J201", 7.8e-4, -0.8}};
constexpr OpAmpModel kOpAmps[] = {{"TL072", 3e6, 13e6, 1.5, 7.5}, {"JRC4558", 3e6, 1.7e6, 1.2, 7.8}, {"LM308", 1e6, 0.3e6, 1.0, 8.0}};
constexpr DelayModel kDelays[] = {{"PT2399", 0.0297, 1.0, 0, 2.2}, {"MN3205", 0.02048, 0.2048, 4096, 1.5}, {"MN3207", 0.00256, 0.0512, 1024, 1.5}, {"SAD1024", 0.0005, 0.025, 512, 1.5}};
constexpr ReverbModel kReverbs[] = {{"Spring", 0.2, 4.0, 3900, 0, 0, 0, 1.0}, {"Plate", 0.2, 4.0, 9000, 0.55, 0.45, 0, 1.0}, {"Hall", 0.3, 8.0, 6500, 1.25, 0.35, 0.018, 1.2}};
constexpr double kReverbLoud = 1.5; // volts either way before it clips

// A slow oscillator: the shape of its wave.
struct LfoModel { const char* id; int shape; };
constexpr LfoModel kLfos[] = {{"Sine", 0}, {"Triangle", 1}, {"Square", 2}};
constexpr double kLfoShortest = 0.05, kLfoLongest = 20.0; // seconds for one wave
constexpr double kLfoSwing = 3.5;                         // volts either way of 4.5

// An optocoupler: a light with its driver, and a resistor that follows it, in one box. Its ohms go
// from `dark` at 1 V to `lit` at 8 V, by the same factor for each volt; `up` and `down` are the
// seconds it takes to follow a brighter light and a darker one.
struct OptoModel { const char* id; double lit, dark, up, down; };
constexpr OptoModel kOptos[] = {{"Fast", 1000, 2e6, 0.0015, 0.004}, {"Slow", 1000, 2e6, 0.006, 0.030}};
constexpr double kOptoLow = 1.0, kOptoHigh = 8.0;

// The Time pin sits behind 2.59k at 2.5 V, and the more current is drawn from it the faster the clock
// runs. With R to ground that gives a PT2399's 11.46 ms for each kilohm over 29.7 ms; a voltage can
// drive it as well.
constexpr double kTimeVolts = 2.5, kTimeOhms = 2590.0;
inline double delay_seconds(const DelayModel& m, double volts)
{
  const double left = 1.0 - std::clamp(volts / kTimeVolts, 0.0, 0.9999);
  return std::min(m.shortest / left, m.longest);
}
// The Decay pin of a reverb unit is the same: the more resistance to ground, the longer the tail.
inline double reverb_seconds(const ReverbModel& m, double volts)
{
  const double left = 1.0 - std::clamp(volts / kTimeVolts, 0.0, 0.9999);
  return std::min(m.shortest / left, m.longest);
}
// And the Rate pin of an oscillator: the more resistance to ground, the slower.
inline double lfo_seconds(double volts)
{
  const double left = 1.0 - std::clamp(volts / kTimeVolts, 0.0, 0.9999);
  return std::min(kLfoShortest / left, kLfoLongest);
}
// Where its treble ends: the longer the same chip has to remember, the less of it it keeps.
inline double delay_corner(const DelayModel& m, double seconds)
{
  if (m.stages > 0) // a third of the rate its buckets are passed on at
    return std::clamp(m.stages / (2.0 * seconds) / 3.0, 1500.0, 9000.0);
  return std::clamp(4500.0 * std::sqrt(0.34 / seconds), 2000.0, 9000.0);
}

template <class T, size_t N>
const T& model(const T (&list)[N], const std::string& id)
{
  for (const T& m : list)
    if (id == m.id)
      return m;
  return list[0];
}

// How far a pot's wiper is from its low end, 0..1, with the knob at 0..10.
inline double travel(int taper, double pos)
{
  const double x = std::clamp(pos / 10.0, 0.0, 1.0);
  auto audio = [](double t) { return (std::pow(81.0, t) - 1.0) / 80.0; }; // a tenth, half way up
  if (taper == 1)
    return audio(x);
  if (taper == 2)
    return 1.0 - audio(1.0 - x);
  return x;
}

// ---------------------------------------------------------------------------
// Oversampling: half-band filters of two all-pass chains each (R. A. Valenzuela and
// A. G. Constantinides, "Digital signal processing schemes for efficient interpolation and
// decimation", IEE Proc. G, 1983).

template <int N>
struct HalfBand
{
  double a[N] = {}, x1[N] = {}, y1[N] = {};

  // `transition` is the width of the transition band as a share of the higher rate.
  void design(double transition)
  {
    const double k = std::pow(std::tan((1.0 - 2.0 * transition) * M_PI / 4.0), 2);
    const double r = std::pow(1.0 - k * k, 0.25);
    const double e = 0.5 * (1.0 - r) / (1.0 + r), e4 = e * e * e * e;
    const double q = e * (1.0 + e4 * (2.0 + e4 * (15.0 + 150.0 * e4)));
    const int order = 2 * N + 1;
    for (int i = 0; i < N; ++i)
    {
      double num = 0, den = 0.5;
      for (int j = 0; j < 8; ++j)
        num += (j % 2 ? -1.0 : 1.0) * std::pow(q, j * (j + 1)) * std::sin((2 * j + 1) * (i + 1) * M_PI / order);
      for (int j = 1; j < 8; ++j)
        den += (j % 2 ? -1.0 : 1.0) * std::pow(q, j * j) * std::cos(2 * j * (i + 1) * M_PI / order);
      const double w = std::pow(std::pow(q, 0.25) * num / den, 2);
      const double x = std::sqrt((1.0 - w * k) * (1.0 - w / k)) / (1.0 + w);
      a[i] = (1.0 - x) / (1.0 + x);
    }
  }
  void reset()
  {
    std::fill(std::begin(x1), std::end(x1), 0.0);
    std::fill(std::begin(y1), std::end(y1), 0.0);
  }
  // Every other section belongs to the same chain.
  inline double chain(int first, double x)
  {
    for (int i = first; i < N; i += 2)
    {
      const double y = a[i] * (x - y1[i]) + x1[i];
      x1[i] = x;
      y1[i] = y;
      x = y;
    }
    return x;
  }
  inline void up(double x, double& first, double& second)
  {
    first = chain(0, x);
    second = chain(1, x);
  }
  inline double down(double first, double second) { return 0.5 * (chain(0, second) + chain(1, first)); }
};

struct Oversampler
{
  static constexpr int kTimes = 8;
  HalfBand<8> u1, d1;
  HalfBand<4> u2, d2;
  HalfBand<3> u3, d3;

  Oversampler()
  {
    u1.design(0.04);
    d1.design(0.04);
    u2.design(0.146);
    d2.design(0.146);
    u3.design(0.198);
    d3.design(0.198);
  }
  void reset()
  {
    u1.reset(), d1.reset(), u2.reset(), d2.reset(), u3.reset(), d3.reset();
  }
  template <class F>
  inline double process(double x, F&& f)
  {
    double a[2], out2[2];
    u1.up(x, a[0], a[1]);
    for (int i = 0; i < 2; ++i)
    {
      double b[2], out1[2];
      u2.up(a[i], b[0], b[1]);
      for (int j = 0; j < 2; ++j)
      {
        double c0, c1;
        u3.up(b[j], c0, c1);
        const double y0 = f(c0), y1 = f(c1);
        out1[j] = d3.down(y0, y1);
      }
      out2[i] = d2.down(out1[0], out1[1]);
    }
    return d1.down(out2[0], out2[1]);
  }
};

// ---------------------------------------------------------------------------
// One section: parts whose voltages depend on each other

// Where a voltage comes from: ground, one of the section's own unknown nodes, or a voltage that is
// given (a supply, the input, an op-amp's output).
struct Net
{
  enum Type { Ground, Node, Given } type = Ground;
  int index = 0;
};

struct Section
{
  struct Resistor
  {
    Net a, b;
    double g = 0;
    int pot = -1; // follows this pot or switch ...
    int leg = 0;  // ... 0 its lower part, 1 its upper part
  };
  struct Store // a capacitor or an inductor
  {
    Net a, b;
    double value = 0;
    bool coil = false;
    double g = 0;
  };
  struct Flow // a current into some nodes, or an op-amp's output voltage
  {
    Net into[3];
    double share[3] = {0, 0, 0};
    int output = -1; // an op-amp's: which given voltage it is
  };
  struct Port // a voltage that a diode, a transistor or an op-amp follows
  {
    enum Type { Diodes, Junction, Channel, Amp, Cell } type = Diodes;
    Net plus, minus;
    int flow = 0, flow2 = -1; // flow2: a field-effect transistor's gate current
    double is = 0, nvt = 1, is2 = 0, nvt2 = 1; // forward and backward
    double beta = 0, pinch = 0; // beta: also what an optocoupler's resistor lets through right now
    double low = 0, high = 9, gain = 0, keep = 1, slew = 1e9; // an op-amp's, per step
    double bandwidth = 0, slew_rate = 0;
    double memory = 4.5;
  };

  int nodes = 0;
  std::vector<Resistor> resistors;
  std::vector<Store> stores;
  std::vector<Flow> flows;
  std::vector<Port> ports;
  std::vector<int> givens; // the circuit's given voltages it uses
  // Nodes that sections after this one, or the output, listen to without drawing current; each
  // becomes one of the circuit's given voltages.
  struct Tap { int node, given; };
  std::vector<Tap> taps;

  // Solved: a row for each port, each store and each tap; a column for each store, each given
  // voltage and each flow.
  int known = 0, cols = 0, rows = 0;
  std::vector<double> to, work, state, z, moved, flowing, all;
  double rate = 1;
  uint64_t steps = 0, rounds = 0, failures = 0;

  static constexpr double kLeak = 1e-12;    // from every node to ground, so none floats
  static constexpr double kAcross = 1e-6;   // moved from the diodes into the linear part
  static constexpr double kAmpClose = 1e-6; // volts at an op-amp's output
  static constexpr int kRounds = 40;        // after which the last guess has to do

  int given_col(int id) const
  {
    for (size_t i = 0; i < givens.size(); ++i)
      if (givens[i] == id)
        return int(stores.size() + i);
    for (size_t f = 0; f < flows.size(); ++f)
      if (flows[f].output == id)
        return known + int(f);
    return -1;
  }

  void allocate()
  {
    known = int(stores.size() + givens.size());
    cols = known + int(flows.size());
    rows = int(ports.size() + stores.size() + taps.size());
    to.assign(size_t(rows * cols), 0.0);
    work.assign(size_t(nodes * (nodes + cols)), 0.0);
    state.assign(stores.size(), 0.0);
    z.assign(ports.size(), 0.0);
    moved.assign(ports.size(), 0.0);
    flowing.assign(flows.size(), 0.0);
    all.assign(size_t(cols), 0.0);
  }

  // Works out the linear part. `share[p]` is how far pot p is from its low end. `rest`: how it is
  // after a long time, when capacitors pass nothing and coils everything. Does not allocate.
  void solve(const double* share, const double* ohms, bool rest)
  {
    const int n = nodes, width = n + cols;
    std::fill(work.begin(), work.end(), 0.0);
    auto at = [&](int r, int c) -> double& { return work[size_t(r * width + c)]; };
    auto half = [&](const Net& a, const Net& b, double g) {
      if (a.type != Net::Node)
        return;
      at(a.index, a.index) += g;
      if (b.type == Net::Node)
        at(a.index, b.index) -= g;
      else if (b.type == Net::Given)
        at(a.index, n + given_col(b.index)) += g;
    };
    auto conduct = [&](const Net& a, const Net& b, double g) {
      half(a, b, g);
      half(b, a, g);
    };
    for (int i = 0; i < n; ++i)
      at(i, i) += kLeak;
    for (const Resistor& r : resistors)
    {
      double g = r.g;
      if (r.pot >= 0)
      {
        const double s = share[r.pot];
        if (ohms[r.pot] > 0)
          g = 1.0 / std::max(ohms[r.pot] * (r.leg ? 1.0 - s : s), 1.0);
        else // a switch, which passes smoothly from 0.1 ohm to a gigaohm
          g = std::pow(10.0, 1.0 - 10.0 * (r.leg ? 1.0 - s : s));
      }
      conduct(r.a, r.b, g);
    }
    for (size_t i = 0; i < stores.size(); ++i)
    {
      Store& s = stores[i];
      s.g = rest ? (s.coil ? 1e3 : 1e-12) : (s.coil ? 0.5 / (s.value * rate) : 2.0 * s.value * rate);
      conduct(s.a, s.b, s.g);
      if (rest)
        continue;
      if (s.a.type == Net::Node)
        at(s.a.index, n + int(i)) += 1.0;
      if (s.b.type == Net::Node)
        at(s.b.index, n + int(i)) -= 1.0;
    }
    for (size_t f = 0; f < flows.size(); ++f)
      if (flows[f].output < 0)
        for (int k = 0; k < 3; ++k)
          if (flows[f].into[k].type == Net::Node)
            at(flows[f].into[k].index, n + known + int(f)) += flows[f].share[k];
    for (const Port& p : ports)
    {
      if (p.type == Port::Diodes)
        conduct(p.plus, p.minus, kAcross);
      else if (p.type != Port::Amp)
        conduct(p.plus, p.minus, 1e-9);
    }

    // Gauss-Jordan with the largest pivot of each column.
    for (int i = 0; i < n; ++i)
    {
      int best = i;
      for (int r = i + 1; r < n; ++r)
        if (std::abs(at(r, i)) > std::abs(at(best, i)))
          best = r;
      if (best != i)
        for (int c = i; c < width; ++c)
          std::swap(at(i, c), at(best, c));
      const double d = at(i, i);
      const double inv = std::abs(d) > 1e-300 ? 1.0 / d : 0.0;
      for (int c = i; c < width; ++c)
        at(i, c) *= inv;
      for (int r = 0; r < n; ++r)
      {
        const double f = r == i ? 0.0 : at(r, i);
        if (f == 0.0)
          continue;
        for (int c = i; c < width; ++c)
          at(r, c) -= f * at(i, c);
      }
    }

    std::fill(to.begin(), to.end(), 0.0);
    auto add = [&](int row, const Net& net, double sign) {
      if (net.type == Net::Node)
        for (int c = 0; c < cols; ++c)
          to[size_t(row * cols + c)] += sign * at(net.index, n + c);
      else if (net.type == Net::Given)
        to[size_t(row * cols + given_col(net.index))] += sign;
    };
    int row = 0;
    for (const Port& p : ports)
    {
      add(row, p.plus, 1);
      add(row++, p.minus, -1);
    }
    for (const Store& s : stores)
    {
      add(row, s.a, 1);
      add(row++, s.b, -1);
    }
    for (const Tap& t : taps)
      add(row++, Net{Net::Node, t.node}, 1);
  }

  void set_rate(double fs)
  {
    rate = fs;
    for (Port& p : ports)
      if (p.type == Port::Amp)
      {
        p.gain = 2.0 * M_PI * p.bandwidth / fs;
        p.keep = 1.0 - std::min(0.5, p.gain / 1e5);
        p.slew = p.slew_rate / fs;
      }
  }

  // An op-amp's output rounds off in the last 0.2 V before its rails.
  static inline void rails(double v, double low, double high, double& y, double& dy)
  {
    constexpr double r = 0.2;
    if (v > high - r)
    {
      const double t = std::tanh((v - (high - r)) / r);
      y = high - r + r * t;
      dy = 1.0 - t * t;
    }
    else if (v < low + r)
    {
      const double t = std::tanh((v - (low + r)) / r);
      y = low + r + r * t;
      dy = 1.0 - t * t;
    }
    else
    {
      y = v;
      dy = 1.0;
    }
  }

  static inline double curve(double is, double nvt, double v, double& slope)
  {
    // Past 60 thermal voltages it goes on in a straight line: no real part gets there.
    const double x = v / nvt;
    const double e = is * std::exp(std::min(x, 60.0));
    slope = e / nvt;
    return x > 60.0 ? e + slope * (v - 60.0 * nvt) - is : e - is;
  }

  // What flows at a port for its voltage, and how steeply. The second pair is the gate current's.
  inline void flow_at(const Port& p, double v, double& f, double& df, double& f2, double& df2) const
  {
    f2 = df2 = 0;
    switch (p.type)
    {
    case Port::Diodes:
    {
      double a = 0, da = 0, b = 0, db = 0;
      if (p.is > 0)
        a = curve(p.is, p.nvt, v, da);
      if (p.is2 > 0)
        b = curve(p.is2, p.nvt2, -v, db);
      f = a - b - kAcross * v;
      df = da + db - kAcross;
      break;
    }
    case Port::Junction:
      f = curve(p.is, p.nvt, v, df);
      break;
    case Port::Channel:
    {
      const double over = std::max(0.0, v - p.pinch);
      f = p.beta * over * over;
      df = 2.0 * p.beta * over;
      f2 = curve(1e-14, kThermal, v, df2);
      break;
    }
    case Port::Cell:
      f = p.beta * v;
      df = p.beta;
      break;
    case Port::Amp:
    {
      const double x = p.gain * v / p.slew;
      const double t = std::abs(x) < 0.01 ? x * (1.0 - x * x / 3.0) : std::tanh(x); // the same, to 11 places
      const double drive = 4.5 + (p.memory - 4.5) * p.keep + p.slew * t;
      double y, dy;
      rails(drive, p.low, p.high, y, dy);
      f = y;
      df = dy * p.gain * (1.0 - t * t);
      break;
    }
    }
  }

  // Keeps a guess from jumping where the curve is steep (as SPICE does for junctions).
  static inline double limit(double next, double last, double is, double nvt)
  {
    const double edge = nvt * std::log(nvt / (1.41421356 * is));
    if (next > edge && std::abs(next - last) > 2.0 * nvt)
    {
      if (last > 0)
      {
        const double a = 1.0 + (next - last) / nvt;
        return a > 0 ? last + nvt * std::log(a) : edge;
      }
      return nvt * std::log(std::max(next / nvt, 1e-9));
    }
    return next;
  }

  template <int P>
  bool newton(const double* given, const double* kernel, int stride)
  {
    double f[P], df[P], f2[P], df2[P], J[P][P], s[P];
    bool done = false, known_flow = false; // known_flow: f and the rest are already those at z
    int round = 0;
    for (; round < kRounds && !done; ++round)
    {
      if (!known_flow)
        for (int j = 0; j < P; ++j)
          flow_at(ports[size_t(j)], z[size_t(j)], f[j], df[j], f2[j], df2[j]);
      known_flow = false;
      for (int r = 0; r < P; ++r)
      {
        const double* k = kernel + r * stride;
        double sum = given[r] - z[size_t(r)];
        for (int j = 0; j < P; ++j)
        {
          const Port& p = ports[size_t(j)];
          sum += k[p.flow] * f[j];
          double slope = k[p.flow] * df[j];
          if (p.flow2 >= 0)
          {
            sum += k[p.flow2] * f2[j];
            slope += k[p.flow2] * df2[j];
          }
          J[r][j] = (r == j ? 1.0 : 0.0) - slope;
        }
        s[r] = sum;
      }
      for (int i = 0; i < P; ++i)
      {
        int best = i;
        for (int r = i + 1; r < P; ++r)
          if (std::abs(J[r][i]) > std::abs(J[best][i]))
            best = r;
        if (best != i)
        {
          for (int c = i; c < P; ++c)
            std::swap(J[i][c], J[best][c]);
          std::swap(s[i], s[best]);
        }
        const double inv = 1.0 / J[i][i];
        for (int r = i + 1; r < P; ++r)
        {
          const double m = J[r][i] * inv;
          for (int c = i + 1; c < P; ++c)
            J[r][c] -= m * J[i][c];
          s[r] -= m * s[i];
        }
      }
      for (int i = P - 1; i >= 0; --i)
      {
        for (int c = i + 1; c < P; ++c)
          s[i] -= J[i][c] * s[c];
        s[i] /= J[i][i];
      }
      done = true;
      bool amps_moved = false; // and nothing else that matters
      // Two guesses that keep swapping are drawn together.
      const double damp = round < 12 ? 1.0 : (round < 24 ? 0.5 : 0.2);
      for (int j = 0; j < P; ++j)
      {
        const Port& p = ports[size_t(j)];
        const double last = z[size_t(j)];
        double next = last + damp * s[j];
        if (!std::isfinite(next))
          return false;
        double scale = 1;
        switch (p.type)
        {
        case Port::Diodes:
          if (next > 0 && p.is > 0)
            next = limit(next, last, p.is, p.nvt);
          else if (next < 0 && p.is2 > 0)
            next = -limit(-next, -last, p.is2, p.nvt2);
          scale = p.is > 0 ? p.nvt : p.nvt2;
          break;
        case Port::Junction:
          next = limit(next, last, p.is, p.nvt);
          scale = p.nvt;
          break;
        case Port::Channel:
          next = std::clamp(next, last - 1.5, last + 1.5);
          next = limit(next, last, 1e-14, kThermal);
          scale = kThermal;
          break;
        case Port::Cell: // a plain resistor: one step is exact, unless something else still moves
          scale = 1e9;
          break;
        case Port::Amp:
        {
          // Never past the span in which its output moves in one go.
          const double span = 0.75 * std::min(p.slew, p.high - p.low) / p.gain;
          const double reach = std::max(span, 0.5 * std::abs(last));
          if (std::abs(next - last) > reach)
          {
            next = std::clamp(next, last - reach, last + reach);
            done = false;
          }
          // Counts by what it does to the output, a millionth of a volt.
          if (std::abs(next - last) * std::max(df[j], 1e-6) > kAmpClose)
            amps_moved = true;
          s[j] = f[j] + df[j] * (next - last); // what its output should be by now
          break;
        }
        }
        if (p.type != Port::Amp && std::abs(next - last) > 0.003 * scale)
          done = false;
        z[size_t(j)] = next;
      }
      if (!amps_moved || !done)
      {
        done = done && !amps_moved;
        continue;
      }
      // Op-amps are nearly straight lines most of the time. When each one's output is where the line
      // said it would be, that was the solution, and there is no need to solve it all once more.
      for (int j = 0; j < P; ++j)
        flow_at(ports[size_t(j)], z[size_t(j)], f[j], df[j], f2[j], df2[j]);
      known_flow = true;
      for (int j = 0; j < P; ++j)
        if (ports[size_t(j)].type == Port::Amp && std::abs(f[j] - s[j]) > kAmpClose)
          done = false;
      if (damp < 1.0)
        done = false;
    }
    rounds += uint64_t(round);
    if (!known_flow)
      for (int j = 0; j < P; ++j)
        flow_at(ports[size_t(j)], z[size_t(j)], f[j], df[j], f2[j], df2[j]);
    for (int j = 0; j < P; ++j)
    {
      const Port& p = ports[size_t(j)];
      flowing[size_t(p.flow)] = f[j];
      if (p.flow2 >= 0)
        flowing[size_t(p.flow2)] = f2[j];
    }
    return done;
  }

  bool find(const double* given, const double* kernel, int stride)
  {
    switch (ports.size())
    {
    case 0: return true;
    case 1: return newton<1>(given, kernel, stride);
    case 2: return newton<2>(given, kernel, stride);
    case 3: return newton<3>(given, kernel, stride);
    case 4: return newton<4>(given, kernel, stride);
    case 5: return newton<5>(given, kernel, stride);
    case 6: return newton<6>(given, kernel, stride);
    case 7: return newton<7>(given, kernel, stride);
    case 8: return newton<8>(given, kernel, stride);
    case 9: return newton<9>(given, kernel, stride);
    case 10: return newton<10>(given, kernel, stride);
    case 11: return newton<11>(given, kernel, stride);
    case 12: return newton<12>(given, kernel, stride);
    case 13: return newton<13>(given, kernel, stride);
    case 14: return newton<14>(given, kernel, stride);
    case 15: return newton<15>(given, kernel, stride);
    case 16: return newton<16>(given, kernel, stride);
    }
    return false;
  }

  // One step. Reads and writes the circuit's given voltages.
  void tick(double* volts, bool rest = false)
  {
    const int P = int(ports.size()), S = int(stores.size()), E = int(givens.size()), F = int(flows.size());
    for (int i = 0; i < S; ++i)
      all[size_t(i)] = state[size_t(i)];
    for (int i = 0; i < E; ++i)
      all[size_t(S + i)] = volts[givens[size_t(i)]];
    double given[kMaxPorts];
    for (int p = 0; p < P; ++p)
    {
      const double* row = to.data() + size_t(p * cols);
      double sum = 0;
      for (int c = 0; c < known; ++c)
        sum += row[c] * all[size_t(c)];
      given[p] = sum;
    }
    ++steps;
    if (P > 0)
    {
      // The last change goes on for a step: a better first guess.
      double was[kMaxPorts];
      for (int p = 0; p < P; ++p)
      {
        was[p] = z[size_t(p)];
        if (ports[size_t(p)].type != Port::Amp)
          z[size_t(p)] += std::clamp(moved[size_t(p)], -0.02, 0.02);
      }
      if (!find(given, to.data() + known, cols))
      {
        ++failures;
        for (int p = 0; p < P; ++p)
          if (!std::isfinite(z[size_t(p)]))
            z[size_t(p)] = 0;
        for (double& f : flowing)
          f = std::isfinite(f) ? std::clamp(f, -20.0, 20.0) : 0.0;
      }
      for (int p = 0; p < P; ++p)
      {
        moved[size_t(p)] = z[size_t(p)] - was[p];
        if (ports[size_t(p)].type == Port::Amp)
          ports[size_t(p)].memory = flowing[size_t(ports[size_t(p)].flow)];
      }
    }
    for (int f = 0; f < F; ++f)
    {
      all[size_t(known + f)] = flowing[size_t(f)];
      if (flows[size_t(f)].output >= 0)
        volts[flows[size_t(f)].output] = flowing[size_t(f)];
    }
    if (!rest)
      for (int i = 0; i < S; ++i)
      {
        const double* row = to.data() + size_t((P + i) * cols);
        double v = 0;
        for (int c = 0; c < cols; ++c)
          v += row[c] * all[size_t(c)];
        const Store& s = stores[size_t(i)];
        const double next = s.coil ? state[size_t(i)] - 2.0 * s.g * v : 2.0 * s.g * v - state[size_t(i)];
        state[size_t(i)] = std::isfinite(next) ? next : 0.0;
      }
    for (size_t t = 0; t < taps.size(); ++t)
    {
      const double* row = to.data() + (size_t(P + S) + t) * size_t(cols);
      double v = 0;
      for (int c = 0; c < cols; ++c)
        v += row[c] * all[size_t(c)];
      volts[taps[t].given] = v;
    }
  }

  // Any voltage of the section after a tick, from the last solution.
  double voltage(int node) const
  {
    const int width = nodes + cols;
    double v = 0;
    for (int c = 0; c < cols; ++c)
      v += work[size_t(node * width + nodes + c)] * all[size_t(c)];
    return v;
  }

  // Charges the capacitors to where they are at rest. The linear part must be solved for rest.
  void charge()
  {
    const int P = int(ports.size());
    for (size_t i = 0; i < stores.size(); ++i)
    {
      const double* row = to.data() + (size_t(P) + i) * size_t(cols);
      double v = 0;
      for (int c = 0; c < cols; ++c)
        v += row[c] * all[size_t(c)];
      const Store& s = stores[i];
      state[i] = s.coil ? -1e3 * v : 2.0 * s.value * rate * v;
    }
    std::fill(moved.begin(), moved.end(), 0.0);
  }
};

// ---------------------------------------------------------------------------
// What is inside a reverb unit, a sample at a time.

class Tank
{
public:
  void prepare(const ReverbModel& m, double rate)
  {
    m_ = &m;
    rate_ = rate;
    if (m.size > 0)
    {
      // Eight lines that all feed each other, of lengths that share no rhythm.
      constexpr double kMs[kLines] = {29.7, 37.1, 41.1, 43.7, 53.9, 59.3, 67.7, 73.1};
      double longest = 0, sum = 0;
      for (int i = 0; i < kLines; ++i)
      {
        length_[i] = std::floor(kMs[i] * m.size * rate / 1000.0);
        longest = std::max(longest, length_[i]);
        sum += length_[i];
      }
      middle_ = sum / kLines;
      ring(lines_, size_t(longest) + 32, kLines);
      constexpr double kSmear[kSmears] = {4.77, 3.59, 12.73, 9.31};
      for (int i = 0; i < kSmears; ++i)
        smear_[i] = size_t(kSmear[i] * std::sqrt(m.size) * rate / 1000.0);
      ring(smears_, size_t(20.0 * std::sqrt(m.size) * rate / 1000.0) + 4, kSmears);
      ring(waits_, size_t(m.wait * rate) + 4, 1);
      wait_ = size_t(m.wait * rate);
    }
    else
    {
      // Two springs. A wave runs along one in 33 or 41 ms, its treble later than its bass.
      hop_ = size_t(std::max(1.0, std::round(rate / 8000.0)));
      length_[0] = std::floor(0.0333 * rate);
      length_[1] = std::floor(0.0411 * rate);
      middle_ = 0.5 * (length_[0] + length_[1]) + kCoils * double(hop_) * (1.0 - kBend) / (1.0 + kBend);
      ring(lines_, size_t(length_[1]) + 4, 2);
      coils_.assign(size_t(kCoils) * hop_ * 2, 0.0);
    }
  }

  void reset(double seconds)
  {
    for (Ring* r : {&lines_, &smears_, &waits_})
      std::fill(r->data.begin(), r->data.end(), 0.0f);
    std::fill(coils_.begin(), coils_.end(), 0.0);
    std::fill(std::begin(low_), std::end(low_), 0.0);
    head_ = at_ = 0;
    seconds_ = seconds;
    for (int i = 0; i < kSwaying; ++i)
      sway_[i] = 0.25 * i, off_[i] = step_[i] = 0;
    aim(seconds, true);
  }

  // Now and then: the tail's length, on its way to `seconds`, and where the swaying lines go next.
  void aim(double seconds, bool now = false)
  {
    const bool turning = now || std::abs(seconds - seconds_) > 1e-4 * seconds;
    if (!turning && turning_)
    {
      std::fill(std::begin(keep_step_), std::end(keep_step_), 0.0);
      std::fill(std::begin(pole_step_), std::end(pole_step_), 0.0);
      level_step_ = 0;
    }
    turning_ = turning;
    if (turning)
    {
      seconds_ = now ? seconds : seconds_ + 0.06 * (seconds - seconds_);
      const int n = m_->size > 0 ? kLines : 2;
      for (int i = 0; i < n; ++i)
      {
        const double way = length_[i] + (m_->size > 0 ? 0.0 : middle_ - 0.5 * (length_[0] + length_[1]));
        const double g = std::pow(10.0, -3.0 * way / (rate_ * seconds_));
        // The treble's own, shorter time, from a pole in each line.
        const double pole = m_->size > 0 ? std::clamp(0.25 * std::log(10.0) * std::log10(g) * (1.0 - 1.0 / (m_->damp * m_->damp)), 0.0, 0.9) : 0.35;
        // There by the next time, without a step.
        const double keep = g * (1.0 - pole);
        if (now)
          keep_[i] = keep, pole_[i] = pole;
        keep_step_[i] = (keep - keep_[i]) / kAim;
        pole_step_[i] = (pole - pole_[i]) / kAim;
      }
      const double g = std::pow(10.0, -3.0 * middle_ / (rate_ * seconds_));
      // A longer tail piles up, and a short one is mostly lost on its first way through the lines:
      // mostly made up for, so Decay doesn't turn the volume up and down with it.
      const double level = m_->level * std::pow(1.0 - g * g, 0.4) * (m_->size > 0 ? std::pow(g, -0.8) : 1.0);
      if (now)
        level_ = level;
      level_step_ = (level - level_) / kAim;
    }
    if (m_->size > 0)
      for (int i = 0; i < kSwaying; ++i)
      {
        sway_[i] += (0.43 + 0.17 * i) * kAim / rate_;
        sway_[i] -= std::floor(sway_[i]);
        step_[i] = (7.0 + 7.0 * std::sin(2.0 * M_PI * sway_[i]) - off_[i]) / kAim;
      }
  }

  inline double run(double x)
  {
    x += 1e-15; // never quite silent, which computers are slow at
    level_ += level_step_;
    for (int i = 0; i < kLines; ++i)
    {
      keep_[i] += keep_step_[i];
      pole_[i] += pole_step_[i];
    }
    return level_ * (m_->size > 0 ? space(x) : springs(x));
  }

  static constexpr int kAim = 64; // samples from one `aim` to the next

private:
  static constexpr int kLines = 8, kSmears = 4, kSwaying = 4, kCoils = 90;
  static constexpr double kBend = 0.62;

  struct Ring
  {
    std::vector<float> data;
    size_t size = 0;
    inline float& at(int line, size_t i) { return data[size_t(line) * size + (i & (size - 1))]; }
  };
  static void ring(Ring& r, size_t least, int lines)
  {
    r.size = 16;
    while (r.size < least)
      r.size *= 2;
    r.data.assign(r.size * size_t(lines), 0.0f);
  }

  inline double space(double x)
  {
    ++head_;
    waits_.at(0, head_) = float(x);
    x = waits_.at(0, head_ - wait_);
    // Smeared first, so that a pick's click doesn't rattle through the lines.
    for (int i = 0; i < kSmears; ++i)
    {
      const double g = i < 2 ? 0.72 : 0.6, old = smears_.at(i, head_ - smear_[i]), v = x - g * old;
      smears_.at(i, head_) = float(v);
      x = g * v + old;
    }
    double a[kLines], out = 0;
    for (int i = 0; i < kLines; ++i)
    {
      double v;
      if (i < kSwaying)
      {
        // Lengths that sway a little keep it from ringing like a pipe.
        off_[i] += step_[i];
        const double back = length_[i] + off_[i];
        const size_t whole = size_t(back);
        const double t = back - double(whole);
        v = lines_.at(i, head_ - whole) * (1.0 - t) + lines_.at(i, head_ - whole - 1) * t;
      }
      else
        v = lines_.at(i, head_ - size_t(length_[i]));
      a[i] = low_[i] = keep_[i] * v + pole_[i] * low_[i];
      out += (i & 1) ? -a[i] : a[i];
    }
    // Every line into every other, as loud together as before.
    for (int half = kLines / 2; half > 0; half /= 2)
      for (int i = 0; i < kLines; i += 2 * half)
        for (int j = i; j < i + half; ++j)
        {
          const double p = a[j], q = a[j + half];
          a[j] = p + q;
          a[j + half] = p - q;
        }
    constexpr double kEven = 0.35355339059327373;
    for (int i = 0; i < kLines; ++i)
      lines_.at(i, head_) = float(kEven * a[i] + ((i & 2) ? -x : x));
    return kEven * out;
  }

  inline double springs(double x)
  {
    ++head_;
    double v[2], out[2];
    for (int s = 0; s < 2; ++s)
    {
      out[s] = lines_.at(s, head_ - size_t(length_[s]));
      low_[s] = keep_[s] * out[s] + pole_[s] * low_[s];
      v[s] = x - low_[s]; // turned over at the end it comes back from
    }
    // Along the coils, each a little allpass: what makes a spring drip. Both at once.
    double* z = coils_.data() + 2 * at_;
    double p = v[0], q = v[1];
    for (int i = 0; i < kCoils; ++i, z += 2 * hop_)
    {
      const double p1 = kBend * p + z[0], q1 = kBend * q + z[1];
      z[0] = p - kBend * p1;
      z[1] = q - kBend * q1;
      p = p1;
      q = q1;
    }
    at_ = at_ + 1 == hop_ ? 0 : at_ + 1;
    lines_.at(0, head_) = float(p);
    lines_.at(1, head_) = float(q);
    return 0.7 * (out[0] - out[1]);
  }

  const ReverbModel* m_ = &kReverbs[0];
  double rate_ = 48000, seconds_ = 1, middle_ = 0, level_ = 1, level_step_ = 0;
  bool turning_ = false;
  double keep_step_[kLines] = {}, pole_step_[kLines] = {};
  Ring lines_, smears_, waits_;
  std::vector<double> coils_;
  size_t head_ = 0, at_ = 0, hop_ = 1, wait_ = 0, smear_[kSmears] = {};
  double length_[kLines] = {}, keep_[kLines] = {}, pole_[kLines] = {}, low_[kLines] = {};
  double sway_[kSwaying] = {}, off_[kSwaying] = {}, step_[kSwaying] = {};
};

// ---------------------------------------------------------------------------
// A delay chip, a reverb unit or a slow oscillator. It draws nothing from its input, and its output (4.5 V at rest) is never newer than a
// sample, so it can feed anything, itself included.

class Chip
{
public:
  int in = -1, time = -1, out = 0; // which of the circuit's given voltages; -1 for ground
  int part = 0;
  bool looped = false; // hears itself
  bool swept = false;  // an oscillator moves its time

  void prepare(const DelayModel& m, double rate, int longest_trial)
  {
    m_ = &m;
    room(rate, std::max(m.longest * rate, double(longest_trial)));
  }
  void prepare(const ReverbModel& m, double rate, int longest_trial)
  {
    reverb_ = &m;
    tank_.prepare(m, rate);
    room(rate, longest_trial);
  }
  void prepare(const LfoModel& m, double rate)
  {
    lfo_ = &m;
    room(rate, 0);
  }
  bool reverb() const { return reverb_ != nullptr; }
  bool lfo() const { return lfo_ != nullptr; }
  // Where an oscillator is, -1..1.
  double sway() const { return now_ / kLfoSwing; }
  // Goes on from where another one was when it began its latest block (`mark`).
  void mark() { began_[0] = turn_, began_[1] = last_, began_[2] = now_; }
  void join(const Chip& o) { turn_ = o.began_[0], last_ = o.began_[1], now_ = o.began_[2]; }
  // For trying a design out: an echo this many samples late whatever the Time pin says, also from a
  // reverb unit; 0 for its own. An oscillator stands still in the middle meanwhile.
  void hold(int samples) { held_ = samples; }
  // How late the echo is, how long the tail lasts, or how long one wave takes.
  double seconds() const { return reverb_ || lfo_ ? target_ : target_ / rate_; }

private:
  void room(double rate, double longest)
  {
    rate_ = rate;
    size_t n = 16;
    while (n < size_t(longest) + 8)
      n *= 2;
    line_.assign(n, 0.0f);
    drift_ = 2.0 * M_PI * 8.0 / (rate * Oversampler::kTimes);
  }
  double wanted(double volts) const { return lfo_ ? lfo_seconds(volts) : reverb_ ? reverb_seconds(*reverb_, volts) : delay_seconds(*m_, volts) * rate_; }

public:
  void reset(double volts_in, double volts_time)
  {
    std::fill(line_.begin(), line_.end(), 0.0f);
    head_ = 0;
    phase_ = until_ = 0;
    mean_ = volts_in;
    last_ = now_ = 0;
    for (Pole2& p : poles_)
      p.s1 = p.s2 = 0;
    target_ = wanted(volts_time);
    samples_ = target_;
    corner_ = 0;
    turn_ = 0;
    if (lfo_)
      return;
    if (reverb_)
      tank_.reset(target_);
    tune();
  }

  // The output for the coming step, and what came in with it: eight of each to a sample.
  inline double next() const { return 4.5 + last_ + (now_ - last_) * (phase_ + 1) * (1.0 / Oversampler::kTimes); }
  inline void hear(double volts_in, double volts_time)
  {
    if (lfo_)
    {
      if (++phase_ < Oversampler::kTimes)
        return;
      phase_ = 0;
      last_ = now_;
      target_ = wanted(volts_time);
      if (held_ > 0)
      {
        now_ = turn_ = 0;
        return;
      }
      turn_ += 1.0 / (target_ * rate_);
      turn_ -= std::floor(turn_);
      const double to = kLfoSwing * wave(turn_);
      // Even a square one takes a millisecond to change over.
      const double most = 2.0 * kLfoSwing / (0.001 * rate_);
      now_ += std::clamp(to - now_, -most, most);
      return;
    }
    const double moving = volts_in - mean_;
    mean_ += drift_ * moving;
    const double x = poles_[1].run(poles_[0].run(moving));
    if (++phase_ < Oversampler::kTimes)
      return;
    phase_ = 0;
    if (!std::isfinite(x))
    {
      reset(4.5, volts_time);
      return;
    }
    if (reverb_)
    {
      const double r = x / kReverbLoud, held = x / std::sqrt(std::sqrt(1.0 + r * r * r * r));
      head_ = (head_ + 1) & (line_.size() - 1);
      line_[head_] = float(held);
      target_ = wanted(volts_time);
      if (--until_ <= 0)
        tune();
      const double wet = tank_.run(held);
      last_ = now_;
      // What builds up in there still has to come out within the supply.
      const double much = wet / (2.0 * kReverbLoud);
      now_ = poles_[2].run(held_ > 0 ? read(double(held_) - 1.0) : wet / std::sqrt(std::sqrt(1.0 + much * much * much * much)));
      return;
    }
    // Clean up to near its limit; a bucket brigade rounds off sooner.
    const double r = x / m_->loud, r2 = r * r;
    head_ = (head_ + 1) & (line_.size() - 1);
    line_[head_] = float(m_->stages > 0 ? x / std::sqrt(1.0 + r2) : x / std::sqrt(std::sqrt(1.0 + r2 * r2)));
    target_ = wanted(volts_time);
    // It slides to a new time, so what it holds bends in pitch: an octave at most.
    samples_ += std::clamp(0.002 * (target_ - samples_), -1.0, 0.5);
    if (--until_ <= 0)
      tune();
    last_ = now_;
    now_ = poles_[2].run(read((held_ > 0 ? double(held_) : samples_) - 1.0));
  }

private:
  struct Pole2 // a low-pass
  {
    double b = 0, a1 = 0, a2 = 0, s1 = 0, s2 = 0;
    void design(double corner, double q, double rate)
    {
      const double k = std::tan(M_PI * corner / rate), n = 1.0 / (1.0 + k / q + k * k);
      b = k * k * n;
      a1 = 2.0 * (k * k - 1.0) * n;
      a2 = (1.0 - k / q + k * k) * n;
    }
    inline double run(double x)
    {
      const double y = b * x + s1;
      s1 = 2.0 * b * x - a1 * y + s2;
      s2 = b * x - a2 * y;
      return y;
    }
  };

  // One wave as `t` goes from 0 to 1; each begins in the middle, going up.
  double wave(double t) const
  {
    if (lfo_->shape == 0)
      return std::sin(2.0 * M_PI * t);
    if (lfo_->shape == 1)
      return t < 0.25 ? 4.0 * t : t < 0.75 ? 2.0 - 4.0 * t : 4.0 * t - 4.0;
    return t < 0.5 ? 1.0 : -1.0;
  }

  void tune()
  {
    until_ = Tank::kAim;
    if (reverb_)
      tank_.aim(target_);
    const double c = reverb_ ? reverb_->corner : delay_corner(*m_, samples_ / rate_);
    if (std::abs(c - corner_) <= 0.01 * c)
      return;
    corner_ = c;
    poles_[0].design(c, 0.5412, rate_ * Oversampler::kTimes);
    poles_[1].design(c, 1.3066, rate_ * Oversampler::kTimes);
    poles_[2].design(c, 0.7071, rate_);
  }
  // Between samples, along a curve through the four around it.
  inline double read(double back) const
  {
    const size_t i = size_t(back), mask = line_.size() - 1;
    const double t = back - double(i);
    const double a = line_[(head_ - i + 1) & mask], b = line_[(head_ - i) & mask], c = line_[(head_ - i - 1) & mask], d = line_[(head_ - i - 2) & mask];
    const double c1 = 0.5 * (c - a), c2 = a - 2.5 * b + 2.0 * c - 0.5 * d, c3 = 0.5 * (d - a) + 1.5 * (b - c);
    return ((c3 * t + c2) * t + c1) * t + b;
  }

  const DelayModel* m_ = &kDelays[0];
  const ReverbModel* reverb_ = nullptr; // when it is one
  const LfoModel* lfo_ = nullptr;       // when it is one
  Tank tank_;
  double rate_ = 48000, drift_ = 0;
  std::vector<float> line_;
  size_t head_ = 0;
  int phase_ = 0, until_ = 0, held_ = 0;
  double mean_ = 0, last_ = 0, now_ = 0, target_ = 0, samples_ = 0, corner_ = 0, turn_ = 0;
  double began_[3] = {0, 0, 0};
  Pole2 poles_[3]; // two before the line, one after
};

// ---------------------------------------------------------------------------
// The whole pedal

struct Message
{
  bool error = false;
  int part = 0; // the part it is about, or 0
  std::string text;
};

class Circuit
{
public:
  std::vector<Message> messages;
  bool playable = false;
  // The voltage at every pin at rest, by part (as in the design) and pin; NAN when unknown.
  std::vector<std::array<double, 3>> pin_volts;

  // Works out the nets and the sections. Never throws for a circuit that makes no sense: it is
  // then not `playable`, and `messages` says why.
  Circuit(const Design& d, double engine_rate) : rate_(engine_rate)
  {
    build(d);
    if (playable)
      reset();
  }

  void set_knob(int slot, double pos)
  {
    for (Pot& p : pots_)
      if (p.slot == slot)
        p.target = std::clamp(pos, 0.0, 10.0);
  }

  // Back to rest, with the knobs where they are asked to be.
  void reset()
  {
    for (Pot& p : pots_)
      p.pos = p.target;
    turn();
    std::fill(volts_.begin(), volts_.end(), 4.5);
    volts_[0] = 0; // the input
    // What an optocoupler's light sees may only be known after its resistor's section: then twice.
    for (int again = cells_.empty() ? 1 : 2; again > 0; --again)
    {
      for (Cell& c : cells_)
      {
        c.light = c.wanted(given(c.light_from));
        c.set(sections_);
      }
      settle();
    }
    for (Chip& c : chips_)
      c.reset(given(c.in), given(c.time));
    over_.reset();
    double v = 0;
    for (int i = 0; i < 16; ++i)
      v = tick(0.0);
    rest_ = v;
    block_x_ = block_y_ = 0;
    clear_counts();
  }

private:
  // Every section at rest, one after another.
  void settle()
  {
    for (Section& s : sections_)
    {
      std::fill(s.z.begin(), s.z.end(), 0.0);
      std::fill(s.moved.begin(), s.moved.end(), 0.0);
      std::fill(s.state.begin(), s.state.end(), 0.0);
      std::fill(s.flowing.begin(), s.flowing.end(), 0.0);
      for (auto& p : s.ports)
        p.memory = 4.5;
      s.solve(share_.data(), ohms_.data(), true);
      // The supply comes up slowly, which finds the resting point reliably; then the op-amps get
      // time to pull their inputs together.
      constexpr int kRise = 60, kMost = 3000;
      double last = 0;
      for (int i = 1; i <= kMost; ++i)
      {
        const double up = std::min(1.0, double(i) / kRise);
        volts_[1] = kSupply * up;
        volts_[2] = 0.5 * kSupply * up;
        s.tick(volts_.data(), true);
        double now = 0;
        for (auto& p : s.ports)
          if (p.type == Section::Port::Amp)
            now += p.memory;
        if (i > kRise + 4 && std::abs(now - last) < 1e-9)
          break;
        last = now;
      }
      volts_[1] = kSupply;
      volts_[2] = 0.5 * kSupply;
      s.charge();
      note_volts(s);
      s.solve(share_.data(), ohms_.data(), false);
    }
  }

public:

  // The other side of a stereo sound: this one's oscillators go along with those of `left`, the same
  // pedal, which has just played the block this one is about to.
  void sway_with(const Circuit& left)
  {
    for (size_t i = 0; i < chips_.size() && i < left.chips_.size(); ++i)
      if (chips_[i].lfo() && left.chips_[i].lfo())
        chips_[i].join(left.chips_[i]);
  }

  template <class In, class Out>
  void process(const In* in, Out* out, int n)
  {
    for (Chip& c : chips_)
      if (c.lfo())
        c.mark();
    if (!playable)
    {
      for (int i = 0; i < n; ++i)
        out[i] = Out(in[i]);
      return;
    }
    const double keep = 1.0 - 2.0 * M_PI * 5.0 / rate_;
    for (int i = 0; i < n; ++i)
    {
      if (--until_ <= 0)
      {
        until_ = 32;
        bool any = false;
        for (Pot& p : pots_)
          if (p.pos != p.target)
          {
            // The whole way takes about 30 ms.
            p.pos += std::clamp(p.target - p.pos, -0.22, 0.22);
            any = true;
          }
        if (any)
        {
          turn();
          for (Section& s : sections_)
            if (s_moves(s))
              s.solve(share_.data(), ohms_.data(), false);
        }
      }
      const double x = std::clamp(double(in[i]), -8.0, 8.0) * kVolts;
      // The jack passes no direct voltage on.
      const double centred = over_.process(x, [this](double v) { return tick(v) - rest_; });
      block_y_ = centred - block_x_ + keep * block_y_;
      block_x_ = centred;
      if (!std::isfinite(block_y_) || std::abs(block_y_) > 1e4)
      {
        block_x_ = block_y_ = 0;
        over_.reset();
      }
      out[i] = Out(std::clamp(block_y_ / kVolts, -8.0, 8.0));
    }
  }

  // Of all steps, the share that found no solution.
  double failed() const
  {
    uint64_t f = 0, n = 0;
    for (const Section& s : sections_)
    {
      f = std::max(f, s.failures);
      n = std::max(n, s.steps);
    }
    return n ? double(f) / double(n) : 0;
  }
  double mean_rounds() const
  {
    uint64_t r = 0, n = 0;
    for (const Section& s : sections_)
      if (!s.ports.empty())
      {
        r += s.rounds;
        n += s.steps;
      }
    return n ? double(r) / double(n) : 0;
  }
  void clear_counts()
  {
    for (Section& s : sections_)
      s.steps = s.rounds = s.failures = 0;
  }
  // The delay chips, reverb units and oscillators.
  const std::vector<Chip>& chips() const { return chips_; }
  // For trying a design out: every echo this many samples late, or all but those an oscillator
  // moves, and every oscillator still. Heard after a `reset`.
  void hold_delays(int samples, bool swept = true)
  {
    for (Chip& c : chips_)
      c.hold(c.swept && !swept ? 0 : samples);
  }
  static constexpr int kTrial = 4360; // the longest such delay, 20 waves of the examined note
  size_t section_count() const { return sections_.size(); }
  size_t largest_ports() const
  {
    size_t n = 0;
    for (const Section& s : sections_)
      n = std::max(n, s.ports.size());
    return n;
  }

private:
  struct Pot
  {
    int slot = -1;
    int taper = 0;
    double pos = 5, target = 5;
  };

  double rate_;
  std::vector<Section> sections_;
  std::vector<Pot> pots_;
  std::vector<double> share_, ohms_;
  std::vector<Chip> chips_;
  struct Cell // the resistor of an optocoupler, a port of its section, and the light on it
  {
    size_t section = 0, port = 0;
    int light_from = -1; // which given voltage drives the light
    const OptoModel* m = &kOptos[0];
    double up = 1, down = 1; // how much of the way it goes in a sample
    double light = 0;        // 0 dark, 1 lit

    static double wanted(double volts) { return std::clamp((volts - kOptoLow) / (kOptoHigh - kOptoLow), 0.0, 1.0); }
    void follow(double volts)
    {
      const double to = wanted(volts);
      light += (to > light ? up : down) * (to - light);
    }
    void set(std::vector<Section>& s) const { s[section].ports[port].beta = std::exp(light * std::log(m->dark / m->lit)) / m->dark; }
  };
  std::vector<Cell> cells_;
  int cell_turn_ = 0;
  // Given voltages: the input, 9 V, 4.5 V, every op-amp's output, every chip's, then the taps.
  std::vector<double> volts_;
  int out_given_ = -1;        // which of them the output is, -1 for ground
  Oversampler over_;
  double rest_ = 0, block_x_ = 0, block_y_ = 0;
  int until_ = 0;
  // Where each pin's voltage is found: its section and net, for `pin_volts`.
  struct PinRef { size_t part; int pin; int section; Net net; };
  std::vector<PinRef> pins_;

  void turn()
  {
    for (size_t i = 0; i < pots_.size(); ++i)
      share_[i] = travel(pots_[i].taper, pots_[i].pos);
  }
  bool s_moves(const Section& s) const
  {
    for (const auto& r : s.resistors)
      if (r.pot >= 0)
        return true;
    return false;
  }

  double given(int id) const { return id >= 0 ? volts_[size_t(id)] : 0.0; }

  inline double tick(double x)
  {
    volts_[0] = x;
    for (const Chip& c : chips_)
      volts_[size_t(c.out)] = c.next();
    for (Section& s : sections_)
      s.tick(volts_.data());
    for (Chip& c : chips_)
      c.hear(given(c.in), given(c.time));
    // Light is slow: once a sample is often enough.
    if (!cells_.empty() && ++cell_turn_ >= Oversampler::kTimes)
    {
      cell_turn_ = 0;
      for (Cell& c : cells_)
      {
        c.follow(given(c.light_from));
        c.set(sections_);
      }
    }
    return out_given_ >= 0 ? volts_[size_t(out_given_)] : 0.0;
  }

  void note_volts(const Section& s)
  {
    const int index = int(&s - sections_.data());
    for (const PinRef& p : pins_)
    {
      double& v = pin_volts[p.part][size_t(p.pin)];
      if (p.net.type == Net::Ground)
        v = 0;
      else if (p.net.type == Net::Given)
        v = volts_[size_t(p.net.index)];
      else if (p.section == index)
        v = s.voltage(p.net.index);
    }
  }

  void say(bool error, int part, std::string text) { messages.push_back({error, part, std::move(text)}); }

  struct Sets
  {
    std::vector<int> up;
    explicit Sets(size_t n) : up(n)
    {
      for (size_t i = 0; i < n; ++i)
        up[i] = int(i);
    }
    int find(int i)
    {
      while (up[size_t(i)] != i)
        i = up[size_t(i)] = up[size_t(up[size_t(i)])];
      return i;
    }
    void join(int a, int b) { up[size_t(find(a))] = find(b); }
  };

  static bool on_wire(const Wire& w, int x, int y)
  {
    const int cx = w.bend ? w.x1 : w.x2, cy = w.bend ? w.y2 : w.y1;
    auto on = [&](int ax, int ay, int bx, int by) {
      return x >= std::min(ax, bx) && x <= std::max(ax, bx) && y >= std::min(ay, by) && y <= std::max(ay, by);
    };
    return on(w.x1, w.y1, cx, cy) || on(cx, cy, w.x2, w.y2);
  }

  void build(const Design& d)
  {
    const size_t np = d.parts.size(), nw = d.wires.size();
    pin_volts.assign(np, {NAN, NAN, NAN});

    // Nets: pins and wires that touch. A wire that ends on another joins it; two that only cross
    // do not.
    auto pin_id = [](size_t part, int pin) { return int(part * 3) + pin; };
    const size_t wires_at = np * 3;
    Sets nets(wires_at + nw);
    struct Point { int x, y, id; };
    std::vector<Point> points;
    for (size_t i = 0; i < np; ++i)
      for (int k = 0; k < info(d.parts[i].kind).pins; ++k)
      {
        const auto at = pin_at(d.parts[i], k);
        points.push_back({at[0], at[1], pin_id(i, k)});
      }
    for (size_t w = 0; w < nw; ++w)
    {
      points.push_back({d.wires[w].x1, d.wires[w].y1, int(wires_at + w)});
      points.push_back({d.wires[w].x2, d.wires[w].y2, int(wires_at + w)});
    }
    for (const Point& p : points)
    {
      for (size_t w = 0; w < nw; ++w)
        if (on_wire(d.wires[w], p.x, p.y))
          nets.join(p.id, int(wires_at + w));
      for (const Point& q : points)
        if (p.x == q.x && p.y == q.y)
          nets.join(p.id, q.id);
    }

    // The sockets.
    int in_part = -1, out_part = -1, ins = 0, outs = 0;
    std::vector<size_t> amps, chips;
    for (size_t i = 0; i < np; ++i)
    {
      if (d.parts[i].kind == Kind::In)
        in_part = int(i), ++ins;
      if (d.parts[i].kind == Kind::Out)
        out_part = int(i), ++outs;
      if (d.parts[i].kind == Kind::OpAmp)
        amps.push_back(i);
      if (is_chip(d.parts[i].kind))
        chips.push_back(i);
    }
    if (ins == 0)
      say(true, 0, "Add the input, where the guitar comes in.");
    if (outs == 0)
      say(true, 0, "Add the output.");
    if (ins > 1)
      say(true, d.parts[size_t(in_part)].id, "There can only be one input.");
    if (outs > 1)
      say(true, d.parts[size_t(out_part)].id, "There can only be one output.");

    // Nets whose voltage is given: ground (-1), then the input, 9 V, 4.5 V and the outputs of op-amps
    // and delay chips.
    constexpr int kFree = -2, kGround = -1;
    std::vector<int> fixed(wires_at + nw, kFree);
    const int first_chip = int(3 + amps.size());
    volts_.assign(3 + amps.size() + chips.size(), 0.0);
    auto fix = [&](size_t part, int pin, int to) {
      int& f = fixed[size_t(nets.find(pin_id(part, pin)))];
      if (f == kFree || f == to)
      {
        f = to;
        return;
      }
      auto name = [&](int g) -> std::string {
        if (g == kGround)
          return "ground";
        if (g == 0)
          return "the input";
        if (g == 1)
          return "9 V";
        if (g == 2)
          return "4.5 V";
        return "the output of " + part_name(d.parts[g < first_chip ? amps[size_t(g - 3)] : chips[size_t(g - first_chip)]]);
      };
      std::string a = name(f), b = name(to);
      a[0] = char(std::toupper(a[0]));
      say(true, d.parts[part].id, a + " is wired straight to " + b + ".");
    };
    for (size_t i = 0; i < np; ++i)
      switch (d.parts[i].kind)
      {
      case Kind::Gnd: fix(i, 0, kGround); break;
      case Kind::In: fix(i, 0, 0); break;
      case Kind::V9: fix(i, 0, 1); break;
      case Kind::Vref: fix(i, 0, 2); break;
      default: break;
      }
    for (size_t a = 0; a < amps.size(); ++a)
      fix(amps[a], 2, int(3 + a));
    for (size_t c = 0; c < chips.size(); ++c)
      fix(chips[c], out_pin(d.parts[chips[c]].kind), first_chip + int(c));

    // Loose ends.
    std::vector<int> users(wires_at + nw, 0);
    for (size_t i = 0; i < np; ++i)
      for (int k = 0; k < info(d.parts[i].kind).pins; ++k)
        ++users[size_t(nets.find(pin_id(i, k)))];
    for (size_t i = 0; i < np; ++i)
    {
      const Part& p = d.parts[i];
      if (p.kind == Kind::Pot || p.kind == Kind::Switch)
        continue; // often has an end that goes nowhere
      const int pins = info(p.kind).pins;
      int loose = 0;
      for (int k = 0; k < pins; ++k)
        loose += users[size_t(nets.find(pin_id(i, k)))] < 2;
      if (loose == 0)
        continue;
      if (loose == pins)
        say(false, p.id, part_name(p) + " isn't connected.");
      else
        say(false, p.id, part_name(p) + (loose == 1 ? " has an end that isn't connected." : " has two ends that aren't connected."));
    }
    if (std::any_of(messages.begin(), messages.end(), [](const Message& m) { return m.error; }))
      return;

    // Unknown nets, numbered.
    std::vector<int> free_id(wires_at + nw, -1);
    std::vector<int> free_nets;
    auto root = [&](size_t part, int pin) { return nets.find(pin_id(part, pin)); };
    for (size_t i = 0; i < np; ++i)
      for (int k = 0; k < info(d.parts[i].kind).pins; ++k)
      {
        const int r = root(i, k);
        if (fixed[size_t(r)] == kFree && free_id[size_t(r)] < 0)
        {
          free_id[size_t(r)] = int(free_nets.size());
          free_nets.push_back(r);
        }
      }

    // Which unknown nets are joined by parts that carry current; and which have a path for
    // direct current to a given voltage.
    const size_t nf = free_nets.size();
    Sets islands(nf + 1), biased(nf + 1); // the last one stands for the given voltages
    auto link = [&](size_t part, int a, int b, bool dc) {
      const int ra = free_id[size_t(root(part, a))], rb = free_id[size_t(root(part, b))];
      if (ra >= 0 && rb >= 0)
        islands.join(ra, rb);
      if (dc)
        biased.join(ra >= 0 ? ra : int(nf), rb >= 0 ? rb : int(nf));
    };
    for (size_t i = 0; i < np; ++i)
      switch (d.parts[i].kind)
      {
      case Kind::C: link(i, 0, 1, false); break;
      case Kind::R:
      case Kind::L:
      case Kind::Diode: link(i, 0, 1, true); break;
      case Kind::Pot:
      case Kind::Switch:
      case Kind::Npn:
      case Kind::Pnp:
        link(i, 0, 1, true);
        link(i, 0, 2, true);
        link(i, 1, 2, true);
        break;
      case Kind::Jfet: // its gate sets no level
        link(i, 0, 1, false);
        link(i, 0, 2, false);
        link(i, 1, 2, true);
        break;
      case Kind::Delay:
      case Kind::Reverb:
      case Kind::Lfo: // its Time pin sets its own level
        if (const int f = free_id[size_t(root(i, time_pin(d.parts[i].kind)))]; f >= 0)
          biased.join(f, int(nf));
        break;
      case Kind::Opto: link(i, 1, 2, true); break; // its light draws nothing
      default: break;
      }
    for (size_t a : amps)
      for (int k = 0; k < 2; ++k)
      {
        const int f = free_id[size_t(root(a, k))];
        if (f >= 0 && users[size_t(root(a, k))] >= 2 && biased.find(f) != biased.find(int(nf)))
          say(false, d.parts[a].id, std::string("The ") + (k == 0 ? "+" : "−") + " input of " + part_name(d.parts[a]) +
                                      " needs a resistor to 4.5 V to set its level.");
      }
    for (size_t i = 0; i < np; ++i)
      if (d.parts[i].kind == Kind::Jfet)
      {
        const int f = free_id[size_t(root(i, 0))];
        if (f >= 0 && users[size_t(root(i, 0))] >= 2 && biased.find(f) != biased.find(int(nf)))
          say(false, d.parts[i].id, "The gate of " + part_name(d.parts[i]) + " needs a resistor to ground to set its level.");
      }

    // Islands and op-amps, and what depends on what. Those that depend on each other are one
    // section (Tarjan's strongly connected components, which come out in reverse order).
    std::vector<int> island_no(nf + 1, -1);
    int count = 0;
    for (size_t i = 0; i < nf; ++i)
    {
      const int r = islands.find(int(i));
      if (island_no[size_t(r)] < 0)
        island_no[size_t(r)] = count++;
    }
    auto island_of = [&](int r) { return island_no[size_t(islands.find(free_id[size_t(r)]))]; };
    const int things = count + int(amps.size());
    std::vector<std::vector<int>> needs(static_cast<size_t>(things));
    // The delay chips each of them hears. What comes out of one is from before, so nothing has to be
    // worked out first.
    std::vector<std::vector<int>> hears(static_cast<size_t>(things));
    // And the nets that drive the lights on its optocouplers, which are from before as well.
    std::vector<std::vector<int>> lit_by(static_cast<size_t>(things));
    auto follow = [&](int thing, int g) {
      if (g >= first_chip)
        hears[size_t(thing)].push_back(g - first_chip);
      else if (g >= 3)
        needs[size_t(thing)].push_back(count + g - 3);
    };
    for (size_t a = 0; a < amps.size(); ++a)
      for (int k = 0; k < 2; ++k)
      {
        const int r = root(amps[a], k);
        if (fixed[size_t(r)] == kFree)
          needs[size_t(count) + a].push_back(island_of(r));
        else
          follow(count + int(a), fixed[size_t(r)]);
      }
    for (size_t i = 0; i < np; ++i)
    {
      if (d.parts[i].kind == Kind::OpAmp || is_chip(d.parts[i].kind))
        continue;
      const int pins = info(d.parts[i].kind).pins, first = d.parts[i].kind == Kind::Opto ? 1 : 0;
      if (first == 1)
        for (int k = 1; k < 3; ++k)
          if (fixed[size_t(root(i, k))] == kFree)
            lit_by[size_t(island_of(root(i, k)))].push_back(root(i, 0));
      for (int k = first; k < pins; ++k)
        for (int j = first; j < pins; ++j)
          if (fixed[size_t(root(i, k))] == kFree)
            follow(island_of(root(i, k)), fixed[size_t(root(i, j))]);
    }
    std::vector<int> section_of(size_t(things), -1), mark(size_t(things), -1), low(size_t(things), 0), stack;
    std::vector<bool> on(size_t(things), false);
    int clock = 0, made = 0;
    auto visit = [&](auto&& self, int v) -> void {
      mark[size_t(v)] = low[size_t(v)] = clock++;
      stack.push_back(v);
      on[size_t(v)] = true;
      for (int w : needs[size_t(v)])
      {
        if (mark[size_t(w)] < 0)
        {
          self(self, w);
          low[size_t(v)] = std::min(low[size_t(v)], low[size_t(w)]);
        }
        else if (on[size_t(w)])
          low[size_t(v)] = std::min(low[size_t(v)], mark[size_t(w)]);
      }
      if (low[size_t(v)] == mark[size_t(v)])
      {
        for (;;)
        {
          const int w = stack.back();
          stack.pop_back();
          on[size_t(w)] = false;
          section_of[size_t(w)] = made;
          if (w == v)
            break;
        }
        ++made;
      }
    };
    // Only what the output depends on is played.
    const int out_root = root(size_t(out_part), 0);
    const int out_fixed = fixed[size_t(out_root)];
    // The one of them, if any, that a net's voltage comes from; and through `chip`, the delay chip.
    auto behind = [&](int r, int& chip) {
      const int g = fixed[size_t(r)];
      chip = g >= first_chip ? g - first_chip : -1;
      return g == kFree ? island_of(r) : g >= 3 && g < first_chip ? count + g - 3 : -1;
    };
    // Goes through all that nets `from` depend on, delay chips included, in the order found.
    auto trace = [&](std::vector<int> from, auto&& meet, std::vector<bool>& chip_met) {
      std::vector<bool> met(static_cast<size_t>(things), false);
      chip_met.assign(chips.size(), false);
      std::vector<int> todo; // things, and chips from `things` on
      auto add = [&](int v) {
        if (v < things ? met[size_t(v)] : bool(chip_met[size_t(v - things)]))
          return;
        if (v < things)
          met[size_t(v)] = true;
        else
          chip_met[size_t(v - things)] = true;
        todo.push_back(v);
      };
      auto add_net = [&](int r) {
        int chip = -1;
        const int v = behind(r, chip);
        if (v >= 0)
          add(v);
        if (chip >= 0)
          add(things + chip);
      };
      for (int r : from)
        add_net(r);
      for (size_t i = 0; i < todo.size(); ++i)
      {
        const int v = todo[i];
        if (v >= things)
        {
          add_net(root(chips[size_t(v - things)], 0));
          add_net(root(chips[size_t(v - things)], 1));
          continue;
        }
        meet(v);
        for (int w : needs[size_t(v)])
          add(w);
        for (int c : hears[size_t(v)])
          add(things + c);
        for (int n : lit_by[size_t(v)])
          add_net(n);
      }
    };
    std::vector<bool> heard, around;
    trace({out_root}, [&](int v) {
      if (mark[size_t(v)] < 0)
        visit(visit, v);
    }, heard);
    out_given_ = out_fixed;

    // Fill the sections. What a section needs was visited before it, so they are in order.
    sections_.resize(size_t(made));
    std::vector<int> node_no(nf, -1);
    auto net_of = [&](size_t part, int pin) -> Net {
      const int r = root(part, pin);
      if (fixed[size_t(r)] == kGround)
        return {Net::Ground, 0};
      if (fixed[size_t(r)] != kFree)
        return {Net::Given, fixed[size_t(r)]};
      const int f = free_id[size_t(r)];
      const int s = section_of[size_t(island_of(r))];
      if (s < 0)
        return {Net::Ground, 0};
      if (node_no[size_t(f)] < 0)
        node_no[size_t(f)] = sections_[size_t(s)].nodes++;
      return {Net::Node, node_no[size_t(f)]};
    };
    // The voltage of a net as another section sees it, which must not load it.
    std::vector<int> tap_of(nf, -1);
    auto tap = [&](size_t part, int pin) -> int {
      const Net n = net_of(part, pin);
      int& t = tap_of[size_t(free_id[size_t(root(part, pin))])];
      if (t < 0)
      {
        t = int(volts_.size());
        volts_.push_back(0.0);
        sections_[size_t(section_of[size_t(island_of(root(part, pin)))])].taps.push_back({n.index, t});
      }
      return t;
    };
    auto section_for = [&](size_t part) -> Section* {
      if (d.parts[part].kind == Kind::OpAmp)
      {
        for (size_t a = 0; a < amps.size(); ++a)
          if (amps[a] == part)
          {
            const int s = section_of[size_t(count) + a];
            return s < 0 ? nullptr : &sections_[size_t(s)];
          }
        return nullptr;
      }
      for (int k = d.parts[part].kind == Kind::Opto ? 1 : 0; k < info(d.parts[part].kind).pins; ++k)
      {
        const int r = root(part, k);
        if (fixed[size_t(r)] == kFree)
        {
          const int s = section_of[size_t(island_of(r))];
          return s < 0 ? nullptr : &sections_[size_t(s)];
        }
      }
      return nullptr;
    };
    auto same = [](const Net& a, const Net& b) { return a.type == b.type && a.index == b.index; };
    using Port = Section::Port;
    for (size_t i = 0; i < np; ++i)
    {
      const Part& p = d.parts[i];
      const bool turns = p.kind == Kind::Pot || p.kind == Kind::Switch;
      int pot = -1;
      if (turns)
      {
        pot = int(pots_.size());
        Pot t;
        t.slot = p.knob;
        t.taper = p.kind == Kind::Pot ? p.taper : 0;
        t.pos = t.target = p.pos;
        pots_.push_back(t);
        ohms_.push_back(p.kind == Kind::Pot ? std::clamp(p.value, 10.0, 1e8) : 0.0);
        share_.push_back(0);
      }
      // A voltage that is only listened to, wherever it comes from.
      auto listen = [&](int pin) {
        const int g = fixed[size_t(root(i, pin))];
        return g == kFree ? tap(i, pin) : g;
      };
      if (is_chip(p.kind))
      {
        const size_t n = size_t(std::find(chips.begin(), chips.end(), i) - chips.begin());
        if (!heard[n])
          continue;
        const int time = time_pin(p.kind);
        Chip c;
        c.part = p.id;
        c.in = p.kind == Kind::Lfo ? -1 : listen(0);
        c.time = listen(time);
        c.out = first_chip + int(n);
        if (fixed[size_t(root(i, time))] == kFree)
        {
          // 2.5 V behind 2.59k, from the supply.
          Section& t = sections_[size_t(section_of[size_t(island_of(root(i, time)))])];
          const double share = kTimeVolts / kSupply;
          t.resistors.push_back({net_of(i, time), {Net::Given, 1}, share / kTimeOhms, -1, 0});
          t.resistors.push_back({net_of(i, time), {Net::Ground, 0}, (1.0 - share) / kTimeOhms, -1, 0});
        }
        if (p.kind == Kind::Lfo)
          c.prepare(model(kLfos, p.model), rate_);
        else
        {
          trace({root(i, 0)}, [](int) {}, around);
          c.looped = around[n];
          trace({root(i, 1)}, [](int) {}, around);
          for (size_t k = 0; k < chips.size(); ++k)
            c.swept = c.swept || (around[k] && d.parts[chips[k]].kind == Kind::Lfo);
          if (p.kind == Kind::Reverb)
            c.prepare(model(kReverbs, p.model), rate_, kTrial);
          else
            c.prepare(model(kDelays, p.model), rate_, kTrial);
        }
        chips_.push_back(std::move(c));
        continue;
      }
      Section* s = section_for(i);
      if (s == nullptr)
        continue;
      switch (p.kind)
      {
      case Kind::R:
        s->resistors.push_back({net_of(i, 0), net_of(i, 1), 1.0 / std::clamp(p.value, 0.1, 1e10), -1, 0});
        break;
      case Kind::C:
        s->stores.push_back({net_of(i, 0), net_of(i, 1), std::clamp(p.value, 1e-13, 1.0), false, 0});
        break;
      case Kind::L:
        s->stores.push_back({net_of(i, 0), net_of(i, 1), std::clamp(p.value, 1e-7, 1e3), true, 0});
        break;
      case Kind::Pot:
        s->resistors.push_back({net_of(i, 0), net_of(i, 1), 0, pot, 0});
        s->resistors.push_back({net_of(i, 1), net_of(i, 2), 0, pot, 1});
        break;
      case Kind::Switch: // position 0 closes the upper contact
        s->resistors.push_back({net_of(i, 0), net_of(i, 1), 0, pot, 0});
        s->resistors.push_back({net_of(i, 0), net_of(i, 2), 0, pot, 1});
        break;
      case Kind::Diode:
      {
        const DiodeModel& m = model(kDiodes, p.model);
        const Net a = net_of(i, 0), b = net_of(i, 1);
        if (same(a, b))
          break;
        // Two that sit on the same nets the other way round are one curve.
        bool shared = false;
        for (Port& q : s->ports)
          if (!shared && q.type == Port::Diodes)
          {
            if (same(q.plus, b) && same(q.minus, a) && q.is2 == 0)
              q.is2 = m.is, q.nvt2 = m.nvt, shared = true;
            else if (same(q.plus, a) && same(q.minus, b) && q.is == 0)
              q.is = m.is, q.nvt = m.nvt, shared = true;
          }
        if (shared)
          break;
        Port q;
        q.type = Port::Diodes;
        q.plus = a;
        q.minus = b;
        q.is = m.is;
        q.nvt = m.nvt;
        q.flow = int(s->flows.size());
        Section::Flow f;
        f.into[0] = a, f.share[0] = -1;
        f.into[1] = b, f.share[1] = 1;
        s->flows.push_back(f);
        s->ports.push_back(q);
        break;
      }
      case Kind::Npn:
      case Kind::Pnp:
      {
        const bool pnp = p.kind == Kind::Pnp;
        const BjtModel& m = pnp ? model(kPnp, p.model) : model(kNpn, p.model);
        const Net b = net_of(i, 0), c = net_of(i, 1), e = net_of(i, 2);
        const double sign = pnp ? -1.0 : 1.0, back = 4.0;
        for (int j = 0; j < 2; ++j)
        {
          Port q;
          q.type = Port::Junction;
          const Net& other = j ? c : e;
          q.plus = pnp ? other : b;
          q.minus = pnp ? b : other;
          q.is = m.is;
          q.nvt = kThermal;
          q.flow = int(s->flows.size());
          Section::Flow f;
          f.into[0] = c, f.into[1] = b, f.into[2] = e;
          if (j == 0)
            f.share[0] = -sign, f.share[1] = -sign / m.beta, f.share[2] = sign * (1.0 + 1.0 / m.beta);
          else
            f.share[0] = sign * (1.0 + 1.0 / back), f.share[1] = -sign / back, f.share[2] = -sign;
          s->flows.push_back(f);
          s->ports.push_back(q);
        }
        break;
      }
      case Kind::Jfet:
      {
        const JfetModel& m = model(kJfets, p.model);
        const Net gate = net_of(i, 0), drain = net_of(i, 1), source = net_of(i, 2);
        for (int j = 0; j < 2; ++j)
        {
          const Net& near = j ? drain : source;
          const Net& far = j ? source : drain;
          Port q;
          q.type = Port::Channel;
          q.plus = gate;
          q.minus = near;
          q.beta = m.beta;
          q.pinch = m.pinch;
          q.flow = int(s->flows.size());
          q.flow2 = q.flow + 1;
          Section::Flow channel, leak;
          channel.into[0] = far, channel.share[0] = -1;
          channel.into[1] = near, channel.share[1] = 1;
          leak.into[0] = gate, leak.share[0] = -1;
          leak.into[1] = near, leak.share[1] = 1;
          s->flows.push_back(channel);
          s->flows.push_back(leak);
          s->ports.push_back(q);
        }
        break;
      }
      case Kind::Opto:
      {
        const Net a = net_of(i, 1), b = net_of(i, 2);
        if (same(a, b))
          break;
        Port q;
        q.type = Port::Cell;
        q.plus = a;
        q.minus = b;
        q.flow = int(s->flows.size());
        Section::Flow f;
        f.into[0] = a, f.share[0] = -1;
        f.into[1] = b, f.share[1] = 1;
        s->flows.push_back(f);
        Cell c;
        c.m = &model(kOptos, p.model);
        c.section = size_t(s - sections_.data());
        c.port = s->ports.size();
        c.light_from = listen(0);
        c.up = 1.0 - std::exp(-1.0 / (c.m->up * rate_));
        c.down = 1.0 - std::exp(-1.0 / (c.m->down * rate_));
        cells_.push_back(c);
        s->ports.push_back(q);
        break;
      }
      case Kind::OpAmp:
      {
        const OpAmpModel& m = model(kOpAmps, p.model);
        Port q;
        q.type = Port::Amp;
        auto heard = [&](int pin) -> Net {
          const int r = root(i, pin);
          if (fixed[size_t(r)] == kFree && &sections_[size_t(section_of[size_t(island_of(r))])] != s)
            return {Net::Given, tap(i, pin)};
          return net_of(i, pin);
        };
        q.plus = heard(0);
        q.minus = heard(1);
        q.low = m.low;
        q.high = m.high;
        q.bandwidth = m.bandwidth;
        q.slew_rate = m.slew;
        q.flow = int(s->flows.size());
        Section::Flow f;
        for (size_t a = 0; a < amps.size(); ++a)
          if (amps[a] == i)
            f.output = int(3 + a);
        s->flows.push_back(f);
        s->ports.push_back(q);
        break;
      }
      case Kind::Out: // what follows loads it with a megohm
        s->resistors.push_back({net_of(i, 0), {Net::Ground, 0}, 1e-6, -1, 0});
        break;
      default: break;
      }
    }
    if (out_fixed == kFree)
      out_given_ = tap(size_t(out_part), 0);
    // Every pin's place, which also numbers the last nodes before the sections are laid out.
    for (size_t i = 0; i < np; ++i)
      for (int k = 0; k < info(d.parts[i].kind).pins; ++k)
      {
        const int r = root(i, k);
        int s = -1;
        if (fixed[size_t(r)] == kFree)
        {
          s = section_of[size_t(island_of(r))];
          if (s < 0)
            continue;
        }
        pins_.push_back({i, k, s, net_of(i, k)});
      }

    for (Section& s : sections_)
    {
      if (s.nodes > kMaxNodes || s.ports.size() > size_t(kMaxPorts))
      {
        say(true, 0, "One stage has more diodes and transistors than can be played live. Put an op-amp between its halves.");
        return;
      }
      auto use = [&](const Net& n) {
        if (n.type != Net::Given)
          return;
        for (const auto& f : s.flows)
          if (f.output == n.index)
            return;
        if (std::find(s.givens.begin(), s.givens.end(), n.index) == s.givens.end())
          s.givens.push_back(n.index);
      };
      for (const auto& r : s.resistors)
        use(r.a), use(r.b);
      for (const auto& c : s.stores)
        use(c.a), use(c.b);
      for (const auto& p : s.ports)
        use(p.plus), use(p.minus);
      s.allocate();
      s.set_rate(rate_ * Oversampler::kTimes);
    }
    playable = true;
  }
};

// ---------------------------------------------------------------------------
// Trying a design out, for the editor

struct Report
{
  std::vector<Message> messages;
  bool playable = false;
  double load = 0;                    // percent of one core, mono
  std::vector<double> response;       // dB at `kPoints` frequencies from 30 Hz to 15 kHz, quiet input
  std::vector<double> wave_in, wave_out; // two periods of a 220 Hz note, volts
  std::vector<std::array<double, 3>> pin_volts;
  struct Echo { int part; double ms; };
  std::vector<Echo> echoes;           // each delay chip's time with the knobs where they are
  struct Tail { int part; double seconds; };
  std::vector<Tail> tails;            // and how long each reverb unit's tail takes to fall by 60 dB
  struct Sway { int part; double hz; };
  std::vector<Sway> sways;            // how fast each oscillator goes
};

constexpr int kPoints = 60;
inline double point_hz(int i) { return 30.0 * std::pow(500.0, double(i) / (kPoints - 1)); }

inline Report examine(const Design& d, double rate)
{
  Report r;
  Circuit c(d, rate);
  r.messages = c.messages;
  r.playable = c.playable;
  r.pin_volts = c.pin_volts;
  if (!c.playable)
    return r;

  // A firm note: what it does to the wave, how long it takes and whether it can be solved.
  // Echoes are tried a set time late, so that what is seen and measured doesn't hang on Time: the
  // note's first one comes in on top of it, wave on wave.
  const bool echoes = std::any_of(c.chips().begin(), c.chips().end(), [](const Chip& e) { return !e.lfo(); });
  const int period = int(std::lround(rate / 220.0));
  const int late = std::min(20 * period, Circuit::kTrial), settle = int(rate * 0.08) + (echoes ? late : 0);
  for (const Chip& e : c.chips())
    if (e.lfo())
      r.sways.push_back({e.part, 1.0 / e.seconds()});
    else if (e.reverb())
      r.tails.push_back({e.part, e.seconds()});
    else
      r.echoes.push_back({e.part, e.seconds() * 1000.0});
  if (!c.chips().empty())
  {
    c.hold_delays(late);
    c.reset();
  }
  std::vector<double> x(size_t(settle + 2 * period)), y(x.size());
  for (size_t i = 0; i < x.size(); ++i)
    x[i] = 0.5 / kVolts * std::sin(2.0 * M_PI * double(i) / period);
  // Timed wave by wave, and the middle one taken: the computer may be busy with something else.
  std::vector<double> took;
  for (size_t i = 0; i < x.size();)
  {
    const size_t n = std::min(size_t(period), x.size() - i);
    const auto t0 = std::chrono::steady_clock::now();
    c.process(x.data() + i, y.data() + i, int(n));
    took.push_back(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() / double(n));
    i += n;
  }
  std::nth_element(took.begin(), took.begin() + long(took.size() / 2), took.end());
  r.load = 100.0 * took[took.size() / 2] * rate;
  const double failed = c.failed();
  for (size_t i = size_t(settle); i < x.size(); ++i)
  {
    r.wave_in.push_back(x[i] * kVolts);
    r.wave_out.push_back(y[i] * kVolts);
  }
  double peak = 0;
  for (double v : r.wave_out)
    peak = std::max(peak, std::abs(v));

  // A click so quiet that nothing bends, for the frequency response.
  // With delay chips the answer comes in parts as long as they are late: the pedal itself, the first
  // echo, and the next.
  constexpr int kLen = 4096;
  const int parts = echoes ? 3 : 1, kAll = kLen * parts;
  std::vector<double> answer;
  double own = 0;
  auto ring = [&] {
    std::vector<double> click(size_t(kAll), 0.0), hum(size_t(kAll), 0.0);
    answer.assign(size_t(kAll), 0.0);
    c.reset();
    c.process(hum.data(), hum.data(), kAll); // what it does by itself
    for (double v : hum)
      own = std::max(own, std::abs(v));
    c.reset();
    click[0] = 1e-4;
    c.process(click.data(), answer.data(), kAll);
    // Only what the click did: what the circuit does by itself would read as deep bass.
    for (int i = 0; i < kAll; ++i)
      answer[size_t(i)] -= hum[size_t(i)];
  };
  c.hold_delays(kLen);
  ring();
  double loud[3] = {0, 0, 0};
  for (int i = 0; i < kAll; ++i)
    loud[i / kLen] += answer[size_t(i)] * answer[size_t(i)];
  // What a chorus or a flanger does to the tone is what its short echo does on top of the note: so
  // once more, with that as late as it is.
  if (std::any_of(c.chips().begin(), c.chips().end(), [](const Chip& e) { return e.swept; }))
  {
    c.hold_delays(kLen, false);
    ring();
  }
  // The answer may still be ringing at the end: fading it out keeps the cut from rippling the curve.
  for (int p = 0; p < parts; ++p)
    for (int i = kLen / 2; i < kLen; ++i)
      answer[size_t(p * kLen + i)] *= 0.5 + 0.5 * std::cos(M_PI * (i - kLen / 2) / double(kLen / 2));
  for (int k = 0; k < kPoints; ++k)
  {
    // Goertzel's way: one cosine for each frequency.
    const double w = 2.0 * M_PI * point_hz(k) / rate, turn = 2.0 * std::cos(w);
    double sum = 0;
    // An echo adds its loudness, not its wave: they are heard one after the other.
    for (int p = 0; p < std::min(parts, 2); ++p)
    {
      double s1 = 0, s2 = 0;
      for (int i = p * kLen; i < (p + 1) * kLen; ++i)
      {
        const double s0 = answer[size_t(i)] + turn * s1 - s2;
        s2 = s1;
        s1 = s0;
      }
      const double re = s1 - s2 * std::cos(w), im = s2 * std::sin(w);
      sum += re * re + im * im;
    }
    r.response.push_back(20.0 * std::log10(std::max(std::sqrt(sum) / 1e-4, 1e-7)));
  }

  if (failed > 0.001)
    r.messages.push_back({false, 0, "This circuit is unstable: it may crackle or whistle."});
  else if (own * kVolts > 0.003)
    r.messages.push_back({false, 0, "This circuit makes a sound by itself: it oscillates."});
  // A reverb in a loop grows at the pitch it likes best, which only the real one shows.
  for (const Chip& e : c.chips())
    if (e.looped && e.reverb())
    {
      const int part = int(0.3 * rate);
      std::vector<double> z(size_t(3 * part), 0.0);
      c.hold_delays(0);
      c.reset();
      for (int i = 0; i < part / 4; ++i) // a burst with every pitch in it
        z[size_t(i)] = 1e-4 * std::sin(1e-3 * double(i) * double(i));
      c.process(z.data(), z.data(), int(z.size()));
      double then = 0, now = 0;
      for (int i = 0; i < part; ++i)
      {
        then += z[size_t(part + i)] * z[size_t(part + i)];
        now += z[size_t(2 * part + i)] * z[size_t(2 * part + i)];
      }
      if (now >= then && now > 0)
        r.messages.push_back({false, e.part, "The reverb builds up instead of dying away. Send less of it back to the input."});
      break;
    }
  for (const Chip& e : c.chips())
    if (e.looped && !e.reverb() && loud[1] > 0 && loud[2] >= loud[1])
    {
      r.messages.push_back({false, e.part, "The echoes grow instead of dying away. Send less of them back to the input."});
      break;
    }
  if (peak < 1e-4)
    r.messages.push_back({false, 0, "No sound reaches the output yet."});
  if (r.load > 60)
    r.messages.push_back({false, 0, "This circuit is heavy for this computer and may crackle."});
  return r;
}

} // namespace namb_circuit
