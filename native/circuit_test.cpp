// circuit_test: checks the pedal circuit engine (namb_circuit.h). make circuit-test
//   circuit_test            the checks
//   circuit_test random N   N circuits wired at random (seconds): nothing may crash, hang or blow up
//   circuit_test speed      what each starter costs
#include "namb_circuit.h"
#include "namb_pedals.h"

#include <random>
#include <set>

using namespace namb_circuit;

static int bad = 0;
static void check(bool ok, const std::string& what)
{
  printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
  bad += !ok;
}
static bool near(double a, double b, double share) { return std::abs(a - b) <= share * std::abs(b); }
static std::string f(double v)
{
  char b[40];
  snprintf(b, sizeof b, "%.4g", v);
  return b;
}
static std::string head(const std::string& body) { return "nbpedal 1\nname T\ncolor 0\n" + body; }
static Design starter(int i) { return parse(namb_pedals::kStarters[i].text); }

// The gain for a quiet sine, by correlation.
static double gain_at(Circuit& c, double hz, double volts = 1e-3)
{
  const int n = 48000, from = 24000;
  double re = 0, im = 0;
  std::vector<double> x(n), y(n);
  for (int i = 0; i < n; ++i)
    x[size_t(i)] = volts / kVolts * std::sin(2 * M_PI * hz * i / 48000.0);
  c.process(x.data(), y.data(), n);
  for (int i = from; i < n; ++i)
  {
    re += y[size_t(i)] * std::sin(2 * M_PI * hz * i / 48000.0);
    im += y[size_t(i)] * std::cos(2 * M_PI * hz * i / 48000.0);
  }
  return std::hypot(re, im) * 2 / (n - from) * kVolts / volts;
}

// A delay chip between the jacks, its Time held by `ohms` to ground; `more` is wired on top. The chip
// is part 3, with its pins at (4, 0), (7, 3) and (10, 0).
static Design echo(const std::string& chip, double ohms, const std::string& more = "")
{
  return parse(head("part 1 in 2 0 0 0 - 0 -1 0\npart 2 out 12 0 0 0 - 0 -1 0\npart 3 delay 7 0 0 0 " + chip + " 0 -1 0\npart 4 pot 7 5 3 " +
                    f(ohms) + " - 0 0 10 Time\npart 5 gnd 7 7 0 0 - 0 -1 0\nwire 9 5 7 3 0\n" + more));
}

static void delay_checks()
{
  // How late a click comes out, and how loud: against the PT2399's 11.46 ms for each kilohm over
  // 29.7 ms, and the ends of the bucket brigades' ranges.
  auto late = [](const Design& d, double knob) {
    Circuit c(d, 48000);
    c.set_knob(0, knob);
    c.reset();
    std::vector<double> x(60000, 0.0), y(60000);
    for (int i = 0; i < 48; ++i) // half a wave of 500 Hz
      x[size_t(i)] = 0.1 * std::sin(M_PI * i / 48.0);
    c.process(x.data(), y.data(), int(x.size()));
    const auto top = std::max_element(y.begin(), y.end());
    return std::pair<double, double>(double(top - y.begin() - 24) / 48.0, *top / 0.1);
  };
  struct { const char* chip; double ohms, knob, ms; } times[] = {{"PT2399", 50000, 10, 602.7}, {"PT2399", 50000, 5, 316.2}, {"PT2399", 50000, 0, 29.7},
                                                              {"PT2399", 1e6, 10, 1000}, {"MN3205", 25000, 5, 119.3}, {"MN3207", 50000, 10, 51.2},
                                                              {"MN3207", 50000, 0, 2.56}};
  for (const auto& t : times)
  {
    const auto [ms, loud] = late(echo(t.chip, t.ohms), t.knob);
    check(std::abs(ms - t.ms) < 0.4 + 0.002 * t.ms && loud > 0.85 && loud < 1.1,
          std::string(t.chip) + " with " + f(t.ohms * t.knob / 10) + " ohms: " + f(ms) + " ms, theory " + f(t.ms) + ", " + f(loud) + " times as loud");
  }
  {
    const Report r = examine(echo("PT2399", 50000), 48000);
    check(r.echoes.size() == 1 && r.echoes[0].part == 3 && near(r.echoes[0].ms, 602.7, 0.002) && r.playable && r.messages.empty(),
          "the editor hears its time: " + f(r.echoes.empty() ? 0 : r.echoes[0].ms) + " ms, and nothing to complain about" + (r.messages.empty() ? "" : " [" + r.messages[0].text + "]"));
    // Only the echo comes out here: the curve is the chip's own, full in the middle, dark on top.
    check(std::abs(r.response[25]) < 1 && r.response[58] < -20, "its curve: " + f(r.response[25]) + " dB in the middle, " + f(r.response[58]) + " dB on top");
    double peak = 0;
    for (double v : r.wave_out)
      peak = std::max(peak, std::abs(v));
    check(near(peak, 0.5, 0.05), "the note's echo is in its picture: " + f(peak) + " V");
    const Report longer = examine(echo("PT2399", 1000000), 48000);
    check(longer.response[45] < r.response[45] - 1, "longer is darker");
  }
  // An echo of an echo: from the output back to the input through 100k, against 100k from the jack,
  // is half as loud each time.
  {
    const std::string round = "part 1 in 2 0 0 0 - 0 -1 0\npart 2 out 22 0 0 0 - 0 -1 0\npart 6 r 6 0 0 100000 - 0 -1 0\npart 3 delay 11 0 0 0 PT2399 0 -1 0\n"
                              "part 7 r 11 -4 0 RRR - 0 -1 0\nwire 8 0 9 -4 1\nwire 13 -4 14 0 0\nwire 14 0 20 0 0\npart 4 r 11 5 1 20000 - 0 -1 0\n"
                              "part 5 gnd 11 7 0 0 - 0 -1 0\nwire 4 0 4 0 0\n";
    auto with = [&](const std::string& ohms) {
      std::string t = round;
      t.replace(t.find("RRR"), 3, ohms);
      return parse(head(t));
    };
    Circuit c(with("100000"), 48000);
    std::vector<double> x(72000, 0.0), y(72000);
    for (int i = 0; i < 96; ++i) // a wave of 500 Hz
      x[size_t(i)] = 0.1 * std::sin(M_PI * i / 48.0);
    c.process(x.data(), y.data(), int(x.size()));
    const int gap = int((29.7 + 11.46 * 20) * 48);
    double loud[4];
    for (int k = 0; k < 4; ++k)
      loud[k] = *std::max_element(y.begin() + gap * (k + 1) - 400, y.begin() + gap * (k + 1) + 800);
    check(near(loud[1] / loud[0], 0.5, 0.06) && near(loud[2] / loud[1], 0.5, 0.06) && near(loud[3] / loud[2], 0.5, 0.06),
          "each repeat is half as loud: " + f(loud[0]) + ", " + f(loud[1]) + ", " + f(loud[2]) + ", " + f(loud[3]));
    // Straight back into itself it never grows, and with an op-amp in the loop it does: the player is
    // told, and the chip's own limit holds it.
    const std::string loop = "part 1 in -2 0 0 0 - 0 -1 0\npart 11 c 2 0 0 1e-06 - 0 -1 0\npart 6 r 6 0 0 100000 - 0 -1 0\npart 8 opamp 11 1 0 0 TL072 0 -1 0\npart 9 vref 8 2 2 0 - 0 -1 0\n"
                             "part 3 delay 20 1 0 0 PT2399 0 -1 0\nwire 14 1 17 1 0\npart 4 r 20 6 1 5000 - 0 -1 0\npart 5 gnd 20 8 0 0 - 0 -1 0\n"
                             "part 10 r 11 -4 0 100000 - 0 -1 0\nwire 8 0 9 -4 1\nwire 13 -4 14 1 0\npart 7 r 16 -8 0 RRR - 0 -1 0\nwire 8 0 14 -8 1\n"
                             "wire 18 -8 23 1 0\npart 2 out 27 1 0 0 - 0 -1 0\nwire 23 1 25 1 0\n";
    for (const auto& [ohms, grows] : {std::pair<std::string, bool>{"110000", false}, {"70000", true}})
    {
      std::string t = loop;
      t.replace(t.find("RRR"), 3, ohms);
      const Design d = parse(head(t));
      const Report r = examine(d, 48000);
      bool told = false;
      for (const auto& m : r.messages)
        told = told || m.text.find("grow") != std::string::npos;
      Circuit e(d, 48000);
      std::vector<double> in(48000 * 8, 0.0), out(in.size());
      for (int i = 0; i < 4800; ++i)
        in[size_t(i)] = 0.1 * std::sin(i * 0.03);
      e.process(in.data(), out.data(), int(in.size()));
      double end = 0;
      for (size_t i = in.size() - 9600; i < in.size(); ++i)
        end = std::max(end, std::abs(out[i]) * kVolts);
      check(r.playable && told == grows && e.failed() < 1e-4 && (grows ? end > 0.5 && end < 2.4 : end < 0.05),
            ohms + " ohms back: " + (grows ? "grows, and we say so" : "dies away") + ", " + f(end) + " V after 8 s");
    }
  }
  // Turning Time slides: no clicks, and the pitch never leaves its octave.
  {
    Circuit c(echo("PT2399", 50000), 48000);
    c.set_knob(0, 2);
    c.reset();
    std::vector<double> x(48000 * 3), y(x.size());
    for (size_t i = 0; i < x.size(); ++i)
      x[i] = 0.3 * std::sin(2 * M_PI * 200 * double(i) / 48000.0);
    const size_t part = 24000;
    for (size_t k = 0; k * part < x.size(); ++k)
    {
      c.set_knob(0, k % 2 ? 9 : 1);
      c.process(&x[k * part], &y[k * part], int(part));
    }
    double jump = 0;
    for (size_t i = 24001; i < y.size(); ++i)
      jump = std::max(jump, std::abs(y[i] - y[i - 1]));
    const double most = 0.3 * 2 * M_PI * 400 / 48000.0;
    check(jump < 1.15 * most, "turning Time makes no click: steps of " + f(jump) + ", a 400 Hz wave has " + f(most));
  }
}

// An oscillator, its Rate held by `ohms` to ground, right at the output.
static Design slow(const std::string& shape, double ohms)
{
  return parse(head("part 1 in 2 20 0 0 - 0 -1 0\npart 2 out 12 0 0 0 - 0 -1 0\npart 3 lfo 7 0 0 0 " + shape + " 0 -1 0\npart 4 pot 7 5 3 " +
                    f(ohms) + " - 0 0 10 Rate\npart 5 gnd 7 7 0 0 - 0 -1 0\nwire 9 5 7 3 0\npart 6 r 6 20 0 1000 - 0 -1 0\npart 7 gnd 8 20 0 0 - 0 -1 0\n"));
}

static void sway_checks()
{
  // Each shape goes as fast as its resistor says and as far as it should.
  for (const char* shape : {"Sine", "Triangle", "Square"})
    for (double ohms : {5000.0, 100000.0})
    {
      const double want = 0.05 * (1 + ohms / 2590.0);
      const Design d = slow(shape, ohms);
      const Report r = examine(d, 48000);
      Circuit c(d, 48000);
      c.reset();
      std::vector<double> x(size_t(48000 * want * 4.5), 0.0), y(x.size());
      c.process(x.data(), y.data(), int(x.size()));
      std::vector<double> ups;
      double top = 0, step = 0;
      for (size_t i = 1; i < y.size(); ++i)
      {
        if (i > y.size() / 2)
          top = std::max(top, std::abs(y[i]) * kVolts);
        step = std::max(step, std::abs(y[i] - y[i - 1]) * kVolts);
        if (y[i - 1] < 0 && y[i] >= 0)
          ups.push_back(double(i));
      }
      const double took = ups.size() > 1 ? (ups.back() - ups.front()) / double(ups.size() - 1) / 48000.0 : 0;
      check(r.playable && r.sways.size() == 1 && std::abs(r.sways[0].hz * want - 1) < 0.01 && std::abs(took / want - 1) < 0.01 && step < 0.2,
            std::string(shape) + " with " + f(ohms) + " ohms: " + f(took) + " s for a wave, " + f(want) + " asked; steps of " + f(step) + " V");
      // The output jack holds slow waves back, a sine by just so much.
      const double hz = 1 / want, high = 3.5 * hz / std::sqrt(hz * hz + 25);
      if (std::string(shape) == "Sine")
        check(std::abs(top / high - 1) < 0.02, "and it swings " + f(top) + " V behind the jack, " + f(high) + " expected");
    }
  // An optocoupler's ohms follow its light by the same factor for each volt. The light is a divider
  // from 9 V, 100k in all; the resistor takes 0.9 V dc over 100k against ground.
  auto lit = [](const std::string& type, double low) {
    return parse(head("part 1 in 2 0 0 0 - 0 -1 0\npart 2 out 20 0 0 0 - 0 -1 0\npart 3 r 6 0 0 47000 - 0 -1 0\nwire 8 0 18 0 0\npart 4 opto 11 4 0 0 " + type +
                      " 0 -1 0\nwire 12 0 12 2 0\npart 5 gnd 12 6 0 0 - 0 -1 0\npart 6 r 9 6 1 " + f(low) + " - 0 -1 0\npart 7 gnd 9 8 0 0 - 0 -1 0\npart 8 r 7 4 0 " +
                      f(100000 - low) + " - 0 -1 0\npart 9 v9 5 4 0 0 - 0 -1 0\n"));
  };
  for (double volts : {0.5, 1.0, 4.5, 6.0, 8.5})
  {
    const double at = std::clamp((volts - 1) / 7, 0.0, 1.0), ohms = 2e6 * std::pow(1000 / 2e6, at), load = 1 / (1 / ohms + 1e-6);
    Circuit c(lit("Fast", 100000 * volts / 9), 48000);
    const double got = c.playable ? gain_at(c, 500) : 0, want = load / (load + 47000);
    check(std::abs(got / want - 1) < 0.02, "an optocoupler at " + f(volts) + " V lets " + f(got) + " through, " + f(want) + " expected");
  }
  // A light that an oscillator drives from a part drawn after it, and one that goes nowhere.
  {
    const Report r = examine(parse(head("part 1 in 2 0 0 0 - 0 -1 0\npart 2 out 20 0 0 0 - 0 -1 0\npart 3 r 6 0 0 47000 - 0 -1 0\nwire 8 0 18 0 0\npart 4 opto 11 4 0 0 Fast"
                                        " 0 -1 0\nwire 12 0 12 2 0\npart 5 gnd 12 6 0 0 - 0 -1 0\n")), 48000);
    bool said = false;
    for (const auto& m : r.messages)
      said = said || m.text.find("isn't connected") != std::string::npos;
    check(r.playable && said, "an optocoupler with its light left off plays, and we say it isn't connected");
  }
  // The two sides of a stereo sound swing together, also when one began later.
  {
    Circuit left(slow("Sine", 20000), 48000), right(slow("Sine", 20000), 48000);
    std::vector<double> x(4800, 0.0), a(4800), b(4800);
    for (int i = 0; i < 3; ++i)
      left.process(x.data(), a.data(), 4800);
    double off = 0;
    for (int i = 0; i < 12; ++i)
    {
      left.process(x.data(), a.data(), 512);
      right.sway_with(left);
      right.process(x.data(), b.data(), 512);
      if (left.chips()[0].sway() != right.chips()[0].sway())
        off += 1;
    }
    check(off == 0, "both sides of a stereo sound swing together");
  }
  // A swept delay chip moves the pitch, and settles in the middle for the editor's pictures.
  {
    const Design d = parse(head("part 1 in 2 0 0 0 - 0 -1 0\npart 2 out 12 0 0 0 - 0 -1 0\npart 3 delay 7 0 0 0 MN3207 0 -1 0\npart 4 r 7 5 1 5000 - 0 -1 0\npart 5 gnd 7 7 0 0 - 0 -1 0\n"
                                "part 6 r 3 3 0 22000 - 0 -1 0\nwire 5 3 7 3 0\npart 7 lfo -2 3 0 0 Sine 0 -1 0\npart 8 r -2 8 1 7770 - 0 -1 0\npart 9 gnd -2 10 0 0 - 0 -1 0\n"));
    const Report r = examine(d, 48000);
    Circuit c(d, 48000);
    std::vector<double> x(96000), y(x.size());
    for (size_t i = 0; i < x.size(); ++i)
      x[i] = 0.2 * std::sin(2 * M_PI * 440 * double(i) / 48000.0);
    c.process(x.data(), y.data(), int(x.size()));
    double low = 1e9, high = 0, last = 0;
    for (size_t i = 24000; i < y.size(); ++i)
      if (y[i - 1] < 0 && y[i] >= 0)
      {
        const double at = double(i) - y[i] / (y[i] - y[i - 1]);
        if (last > 0)
          low = std::min(low, 48000 / (at - last)), high = std::max(high, 48000 / (at - last));
        last = at;
      }
    check(r.playable && r.messages.empty() && c.chips()[0].swept && r.echoes.size() == 1 && low < 400 && high > 480 && low > 340 && high < 550,
          "a swept chip bends 440 Hz from " + f(low) + " to " + f(high) + ", " + f(r.echoes.empty() ? 0 : r.echoes[0].ms) + " ms late");
  }
}

// A reverb unit between the jacks, its Decay held by `ohms` to ground.
static Design hall(const std::string& type, double ohms)
{
  return parse(head("part 1 in 2 0 0 0 - 0 -1 0\npart 2 out 12 0 0 0 - 0 -1 0\npart 3 reverb 7 0 0 0 " + type + " 0 -1 0\npart 4 pot 7 5 3 " +
                    f(ohms) + " - 0 0 10 Decay\npart 5 gnd 7 7 0 0 - 0 -1 0\nwire 9 5 7 3 0\n"));
}

static void reverb_checks()
{
  auto power = [](const std::vector<double>& y, size_t from, size_t to) {
    double s = 0;
    for (size_t i = from; i < to; ++i)
      s += y[i] * y[i];
    return 10 * std::log10(s / double(to - from) + 1e-30);
  };
  struct { const char* type; double ohms, seconds; } tails[] = {{"Spring", 5000, 0.586}, {"Spring", 20000, 1.744}, {"Spring", 1e6, 4.0}, {"Plate", 5000, 0.586},
                                                                {"Plate", 20000, 1.744}, {"Hall", 20000, 2.617}, {"Hall", 1e6, 8.0}};
  for (const auto& t : tails)
  {
    const Design d = hall(t.type, t.ohms);
    const Report r = examine(d, 48000);
    check(r.playable && r.messages.empty() && r.echoes.empty() && r.tails.size() == 1 && r.tails[0].part == 3 && near(r.tails[0].seconds, t.seconds, 0.01),
          std::string("the editor hears a ") + t.type + "'s tail: " + f(r.tails.empty() ? 0 : r.tails[0].seconds) + " s" + (r.messages.empty() ? "" : " [" + r.messages[0].text + "]"));
    // A second of noise in the guitar's middle, and how fast what is left of it fades.
    Circuit c(d, 48000);
    std::mt19937 rng(1);
    std::normal_distribution<double> noise;
    const size_t on = 48000 + size_t(48000 * t.seconds), n = on + size_t(48000 * (0.2 + 0.6 * t.seconds));
    std::vector<double> x(n, 0.0), y(n);
    double low = 0, lower = 0;
    for (size_t i = 0; i < on; ++i)
    {
      low += 0.1 * (0.1 * noise(rng) - low);
      lower += 0.03 * (low - lower);
      x[i] = low - lower;
    }
    c.process(x.data(), y.data(), int(n));
    const double loud = power(y, on - 24000, on) - power(x, on - 24000, on);
    const size_t a = on + 4800, gap = size_t(0.4 * 48000 * t.seconds), w = size_t(4800 * std::min(1.0, t.seconds));
    const double took = 60.0 / ((power(y, a, a + w) - power(y, a + gap, a + gap + w)) / (double(gap) / 48000));
    check(std::abs(took - t.seconds) < 0.2 * t.seconds, std::string(t.type) + " with " + f(t.ohms) + " ohms fades by 60 dB in " + f(took) + " s, asked for " + f(t.seconds));
    check(std::abs(loud) < 5, std::string("and is about as loud as what goes in: ") + f(loud) + " dB");
    check(c.failed() == 0, "every step solved");
  }
  // By itself it is silent; after a reset nothing is left of what it was playing.
  for (const char* type : {"Spring", "Plate", "Hall"})
  {
    Circuit c(hall(type, 20000), 48000);
    std::vector<double> x(48000, 0.0), y(48000), z(48000);
    c.process(x.data(), y.data(), 48000);
    double own = 0;
    for (double v : y)
      own = std::max(own, std::abs(v));
    for (int i = 0; i < 48000; ++i)
      x[size_t(i)] = 2.0 * std::sin(i * 0.02); // far too loud: it clips and holds
    c.process(x.data(), y.data(), 48000);
    double peak = 0;
    for (double v : y)
      peak = std::max(peak, std::abs(v) * kVolts);
    c.reset();
    std::fill(x.begin(), x.end(), 0.0);
    c.process(x.data(), z.data(), 48000);
    double left = 0;
    for (double v : z)
      left = std::max(left, std::abs(v));
    check(own < 1e-7 && left < 1e-7 && peak < 4.5, std::string(type) + ": silent by itself, " + f(peak) + " V at the most, nothing left after a reset");
    // A long silence is not slower to work out than sound.
    std::vector<double> quiet(48000 * 4, 0.0), out(quiet.size());
    quiet[0] = 0.1;
    c.set_knob(0, 0);
    c.process(quiet.data(), out.data(), int(quiet.size()));
    auto time = [&](double level) {
      for (int i = 0; i < 24000; ++i)
        quiet[size_t(i)] = level * std::sin(i * 0.02);
      const auto t0 = std::chrono::steady_clock::now();
      c.process(quiet.data(), out.data(), 24000);
      return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    };
    const double still = std::min(time(0), time(0)), sounding = std::min(time(0.1), time(0.1));
    check(still < 2 * sounding + 0.002, std::string(type) + " at rest takes " + f(still * 200) + "% of a core, playing " + f(sounding * 200) + "%");
  }
  // Turning Decay makes no clicks: nothing above the note it is ringing with.
  for (const char* type : {"Spring", "Plate", "Hall"})
  {
    auto rough = [&](bool turning) {
      Circuit c(hall(type, 50000), 48000);
      c.set_knob(0, 5);
      c.reset();
      std::vector<double> x(48000 * 3), y(x.size());
      for (size_t i = 0; i < x.size(); ++i)
        x[i] = 0.2 * std::sin(2 * M_PI * 200 * double(i) / 48000.0) * std::min(1.0, double(i) / 9600);
      for (size_t k = 0; k * 4800 < x.size(); ++k)
      {
        if (turning && k >= 15)
          c.set_knob(0, k % 2 ? 0 : 10);
        c.process(&x[k * 4800], &y[k * 4800], 4800);
      }
      double most = 0; // bend from sample to sample, next to how loud it is there
      for (size_t i = 72000; i + 2400 < y.size(); i += 2400)
      {
        double bend = 0, loud = 1e-3;
        for (size_t j = i; j < i + 2400; ++j)
        {
          bend = std::max(bend, std::abs(y[j + 1] - 2 * y[j] + y[j - 1]));
          loud = std::max(loud, std::abs(y[j]));
        }
        most = std::max(most, bend / loud);
      }
      return most;
    };
    const double still = rough(false), turned = rough(true);
    check(turned < 4 * still + 0.002, std::string("turning a ") + type + "'s Decay makes no click: " + f(turned) + ", " + f(still) + " when left alone");
  }
  // Sent back into itself through an op-amp: a little dies away, a lot builds up, and the player is told.
  for (const char* type : {"Spring", "Plate", "Hall"})
    for (const auto& [ohms, grows] : {std::pair<std::string, bool>{"2000000", false}, {"15000", true}})
    {
      const Design d = parse(head("part 1 in -2 0 0 0 - 0 -1 0\npart 11 c 2 0 0 1e-06 - 0 -1 0\npart 6 r 6 0 0 100000 - 0 -1 0\npart 8 opamp 11 1 0 0 TL072 0 -1 0\npart 9 vref 8 2 2 0 - 0 -1 0\n"
                                  "part 3 reverb 20 1 0 0 " + std::string(type) + " 0 -1 0\nwire 14 1 17 1 0\npart 4 r 20 6 1 5000 - 0 -1 0\npart 5 gnd 20 8 0 0 - 0 -1 0\n"
                                  "part 10 r 11 -4 0 100000 - 0 -1 0\nwire 8 0 9 -4 1\nwire 13 -4 14 1 0\npart 7 r 16 -8 0 " + ohms + " - 0 -1 0\nwire 8 0 14 -8 1\n"
                                  "wire 18 -8 23 1 0\npart 2 out 27 1 0 0 - 0 -1 0\nwire 23 1 25 1 0\n"));
      const Report r = examine(d, 48000);
      bool told = false;
      for (const auto& m : r.messages)
        told = told || m.text.find("builds up") != std::string::npos;
      Circuit c(d, 48000);
      std::vector<double> x(48000 * 8, 0.0), y(x.size());
      for (int i = 0; i < 4800; ++i)
        x[size_t(i)] = 0.1 * std::sin(i * 0.03);
      c.process(x.data(), y.data(), int(x.size()));
      double end = 0;
      for (size_t i = x.size() - 9600; i < x.size(); ++i)
        end = std::max(end, std::abs(y[i]) * kVolts);
      check(r.playable && told == grows && c.failed() < 1e-4 && (grows ? end > 0.3 && end < 4.5 : end < 0.02),
            std::string(type) + ", " + ohms + " ohms back: " + (grows ? "builds up, and we say so" : "dies away") + ", " + f(end) + " V after 8 s");
    }
}

static void checks()
{
  // The text form survives a round trip, and nonsense is turned away.
  for (int i = 0; i < namb_pedals::kStarterCount; ++i)
  {
    const std::string once = write(starter(i));
    check(once == write(parse(once)), std::string(namb_pedals::kStarters[i].name) + ": text round trip");
  }
  for (const char* t : {"", "hello", "nbpedal 1\npart 1 tube 0 0 0 0 - 0 -1 0", "nbpedal 1\npart 1 r 0 0 9 1 - 0 -1 0", "nbpedal 1\nwire 1 2 3",
                        "nbpedal 1\npart 1 r 0 0 0 nan - 0 -1 0"})
  {
    bool threw = false;
    try { parse(t); } catch (const std::exception&) { threw = true; }
    check(threw, std::string("turned away: ") + std::string(t).substr(0, 30));
  }

  // Resistors: a divider of 10k over 10k (with the output's megohm).
  {
    Circuit c(parse(head("part 1 in 0 0 0 0 - 0 -1 0\npart 2 r 4 0 0 10000 - 0 -1 0\npart 3 r 6 2 1 10000 - 0 -1 0\npart 4 gnd 6 4 0 0 - 0 -1 0\n"
                         "part 5 out 8 0 0 0 - 0 -1 0\n")), 48000);
    const double g = gain_at(c, 1000), want = 1.0 / (2.0 + 0.01);
    check(near(g, want, 0.003), "divider " + f(g) + ", theory " + f(want));
  }
  // A resistor and a capacitor: 1 / (1 + jwRC), at its corner and above.
  {
    Circuit c(parse(head("part 1 in 0 0 0 0 - 0 -1 0\npart 2 r 4 0 0 10000 - 0 -1 0\npart 3 c 6 2 1 1.59155e-08 - 0 -1 0\npart 4 gnd 6 4 0 0 - 0 -1 0\n"
                         "part 5 out 8 0 0 0 - 0 -1 0\n")), 48000);
    for (double hz : {100.0, 1000.0, 8000.0})
    {
      const double g = gain_at(c, hz), w = hz / 1000.0, want = 1 / std::sqrt(1.01 * 1.01 + w * w);
      check(near(g, want, 0.01), "low-pass at " + f(hz) + " Hz " + f(g) + ", theory " + f(want));
    }
  }
  // A coil: R into L to ground, R / sqrt(R^2 + (wL)^2) complement.
  {
    Circuit c(parse(head("part 1 in 0 0 0 0 - 0 -1 0\npart 2 r 4 0 0 1000 - 0 -1 0\npart 3 l 6 2 1 0.1 - 0 -1 0\npart 4 gnd 6 4 0 0 - 0 -1 0\n"
                         "part 5 out 8 0 0 0 - 0 -1 0\n")), 48000);
    const double wl = 2 * M_PI * 1000 * 0.1, g = gain_at(c, 1000), want = wl / std::hypot(1000.0, wl);
    check(near(g, want, 0.01), "coil at 1 kHz " + f(g) + ", theory " + f(want));
  }
  // The clean boost: 1 + Zf / Zg into its volume pot.
  {
    Circuit c(starter(1), 48000);
    c.set_knob(0, 10);
    c.set_knob(1, 10);
    c.reset();
    const double w = 2 * M_PI * 1000;
    const double zg = std::hypot(4700.0, 1 / (w * 4.7e-7)), g = gain_at(c, 1000);
    const double want = std::hypot(4700.0 + 1e5, 1 / (w * 4.7e-7)) / zg;
    check(near(g, want, 0.01), "op-amp gain " + f(g) + ", theory " + f(want));
    c.set_knob(0, 0);
    c.reset();
    check(near(gain_at(c, 1000), 1.0, 0.01), "op-amp as a follower");
    // Loud, it stops at its rails: 1.5 to 7.5 V round 4.5.
    c.set_knob(0, 10);
    c.reset();
    std::vector<double> x(4800), y(4800);
    for (int i = 0; i < 4800; ++i)
      x[size_t(i)] = 1.0 / kVolts * std::sin(2 * M_PI * 220 * i / 48000.0);
    c.process(x.data(), y.data(), 4800);
    double top = 0;
    for (int i = 2400; i < 4800; ++i)
      top = std::max(top, y[size_t(i)] * kVolts);
    check(top > 2.7 && top < 3.6, "op-amp stops near its rails: " + f(top) + " V");
  }
  // A diode's drop, fed 0.96 mA or so through 8.2k from 9 V.
  {
    Circuit c(parse(head("part 1 in 0 0 0 0 - 0 -1 0\npart 2 v9 10 0 0 0 - 0 -1 0\npart 3 r 10 2 1 8200 - 0 -1 0\npart 4 d 10 6 1 0 1N4148 0 -1 0\n"
                         "part 5 gnd 10 8 0 0 - 0 -1 0\npart 6 out 12 4 0 0 - 0 -1 0\n")), 48000);
    const double v = c.pin_volts[3][0], i = (9 - v) / 8200, want = 0.0453 * std::log(i / 2.52e-9 + 1);
    check(near(v, want, 0.001), "diode drop " + f(v) + " V, theory " + f(want));
  }
  // The transistor stage rests where the usual sums put it, and amplifies about Rc / (Re + re).
  {
    Circuit c(starter(5), 48000);
    const double vb = c.pin_volts[7][0], vc = c.pin_volts[7][1], ve = c.pin_volts[7][2];
    const double ic = (9 - vc) / 10000;
    check(vb - ve > 0.5 && vb - ve < 0.75 && ic > 1e-4 && ic < 1e-3, "transistor rests at " + f(vb) + " / " + f(vc) + " / " + f(ve) + " V");
    check(near(ve / 390, ic * (1 + 1.0 / 500), 0.01), "its emitter current is its collector current and a little more");
    c.set_knob(0, 10);
    c.reset();
    const double load = 1 / (1 / 1e4 + 1 / 1e5 + 1e-6), want = load / (390 + 0.02585 / ic), g = gain_at(c, 1000);
    check(near(g, want, 0.05), "its gain " + f(g) + ", theory about " + f(want));
  }
  // The field-effect transistor: Id = beta (Vgs - Vp)^2.
  {
    Circuit c(starter(6), 48000);
    const double vg = c.pin_volts[5][0], vd = c.pin_volts[5][1], vs = c.pin_volts[5][2];
    const double id = (9 - vd) / 22000, want = 7.8e-4 * std::pow(vg - vs + 0.8, 2);
    check(vd > vs + 0.8 && near(id, want, 0.02), "FET rests at " + f(id * 1e3) + " mA, theory " + f(want * 1e3));
  }
  // Everything the player should be told.
  auto says = [](const std::string& body, const std::string& what, bool playable) {
    Circuit c(parse(head(body)), 48000);
    bool found = false;
    for (const auto& m : c.messages)
      found = found || m.text.find(what) != std::string::npos;
    check(found && c.playable == playable, "says \"" + what + "\"");
  };
  says("", "Add the input", false);
  says("part 1 in 0 0 0 0 - 0 -1 0\n", "Add the output", false);
  says("part 1 in 0 0 0 0 - 0 -1 0\npart 2 gnd 2 0 0 0 - 0 -1 0\npart 3 out 9 9 0 0 - 0 -1 0\n", "wired straight to", false);
  says("part 1 in 0 0 0 0 - 0 -1 0\npart 2 out 9 9 0 0 - 0 -1 0\npart 3 r 20 20 0 100 - 0 -1 0\n", "R3 isn't connected", true);
  {
    const Report r = examine(starter(0), 48000);
    bool quiet = false;
    for (const auto& m : r.messages)
      quiet = quiet || m.text.find("No sound") != std::string::npos;
    check(r.playable && quiet, "the empty board plays silence and says so");
  }
  // Starters: they build cleanly, pass sound, and every step is solved, knobs anywhere.
  for (int i = 1; i < namb_pedals::kStarterCount; ++i)
  {
    Design d = starter(i);
    const Report r = examine(d, 48000);
    std::string said;
    for (const auto& m : r.messages)
      said += " [" + m.text + "]";
    double peak = 0;
    for (double v : r.wave_out)
      peak = std::max(peak, std::abs(v));
    double worst = 0, loudest = 0;
    for (double k : {0.0, 5.0, 10.0})
      for (double level : {0.01, 0.3, 1.0})
      {
        Circuit c(d, 48000);
        for (int s = 0; s < kKnobs; ++s)
          c.set_knob(s, k);
        c.reset();
        std::vector<float> x(9600), y(9600);
        for (int n = 0; n < 9600; ++n)
          x[size_t(n)] = float(level * (0.6 * std::sin(n * 0.0144) + 0.4 * std::sin(n * 0.0431)));
        c.process(x.data(), y.data(), 4800);
        c.set_knob(0, 10 - k); // turning while it plays
        c.process(x.data() + 4800, y.data() + 4800, 4800);
        worst = std::max(worst, c.failed());
        for (float v : y)
          loudest = std::max(loudest, double(std::abs(v)));
      }
    check(r.playable && r.messages.empty() && peak > 0.05 && worst < 1e-4 && loudest < 4,
          std::string(namb_pedals::kStarters[i].name) + ": " + f(peak) + " V out, " + f(100 * worst) + "% steps unsolved, peak " + f(loudest) + said);
  }
  // The editor's curve agrees with a measured sine.
  {
    const Report r = examine(starter(2), 48000);
    Circuit c(starter(2), 48000);
    const double hz = point_hz(35), want = 20 * std::log10(gain_at(c, hz));
    check(std::abs(r.response[35] - want) < 0.2, "the curve at " + f(hz) + " Hz " + f(r.response[35]) + " dB, a sine " + f(want));
  }
  delay_checks();
  reverb_checks();
  sway_checks();
  // The ready-made ones that move: a steady note through each.
  for (int i = 1; i < namb_pedals::kStarterCount; ++i)
  {
    const std::string name = namb_pedals::kStarters[i].name;
    if (std::string(namb_pedals::kStarters[i].type) != "Modulation")
      continue;
    auto swing = [&](double depth) {
      Design d = starter(i);
      for (Part& p : d.parts)
        if (p.label == "Rate" || p.label == "Depth")
          p.pos = p.label == "Rate" ? 7 : depth;
      Circuit c(d, 48000);
      std::vector<double> x(96000), y(x.size());
      for (size_t k = 0; k < x.size(); ++k)
        x[k] = 0.05 * std::sin(2 * M_PI * 700 * double(k) / 48000.0);
      c.process(x.data(), y.data(), int(x.size()));
      double low = 1e9, high = 0, jump = 0;
      for (size_t k = 24000; k + 480 <= y.size(); k += 480)
      {
        double e = 0;
        for (size_t j = 0; j < 480; ++j)
        {
          e += y[k + j] * y[k + j];
          jump = std::max(jump, std::abs(y[k + j] - y[k + j - 1]));
        }
        low = std::min(low, e);
        high = std::max(high, e);
      }
      check(jump < 0.05 * 2.5 * 2 * M_PI * 900 / 48000.0, name + " moves without a click, steps of " + f(jump));
      return 10 * std::log10(high / low);
    };
    const double still = swing(0), deep = swing(9);
    check(still < 0.1 && deep > 5, name + ": a steady note moves by " + f(still) + " dB with Depth down, " + f(deep) + " dB near the top");
  }
  // Oversampling: a loud high note through the hard clipper leaves little that isn't a harmonic.
  {
    Circuit c(starter(3), 48000);
    c.set_knob(1, 0);
    c.reset();
    const int n = 48000, hz = 5000;
    std::vector<double> x(size_t(n) * 2), y(x.size());
    for (size_t i = 0; i < x.size(); ++i)
      x[i] = 0.2 * std::sin(2 * M_PI * hz * double(i) / 48000.0);
    c.process(x.data(), y.data(), int(x.size()));
    // One whole second holds whole cycles: anything below 5 kHz is aliasing. Some of its bins.
    double alias = 0, tone = 0;
    for (int b : {1000, 2000, 3000, 4000, hz})
    {
      double re = 0, im = 0;
      for (int i = 0; i < n; ++i)
      {
        re += y[size_t(n + i)] * std::cos(2 * M_PI * b * i / n);
        im += y[size_t(n + i)] * std::sin(2 * M_PI * b * i / n);
      }
      (b == hz ? tone : alias) += re * re + im * im;
    }
    const double db = 10 * std::log10(alias / tone);
    // The 77th harmonic folds onto 1 kHz at eight times the rate, so this is near the worst case.
    check(db < -60, "aliasing below a clipped 5 kHz note: " + f(db) + " dB");
  }
}

static void random_circuits(int seconds)
{
  std::mt19937 rng(20261231);
  auto pick = [&](int n) { return int(rng() % unsigned(n)); };
  const auto start = std::chrono::steady_clock::now();
  auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };
  uint64_t made = 0, played = 0, sounding = 0, shaky = 0, wild = 0, big = 0;
  double slowest = 0;
  while (elapsed() < seconds)
  {
    Design d;
    // Half the time a starter with wires and parts changed; else parts and wires thrown down.
    if (pick(2))
    {
      d = starter(1 + pick(namb_pedals::kStarterCount - 1));
      for (int k = 1 + pick(6); k > 0; --k)
        switch (pick(4))
        {
        case 0: if (!d.wires.empty()) d.wires.erase(d.wires.begin() + pick(int(d.wires.size()))); break;
        case 1:
        {
          Part& p = d.parts[size_t(pick(int(d.parts.size())))];
          p.value *= std::pow(10.0, pick(7) - 3);
          p.rot = pick(8);
          break;
        }
        case 2: d.parts.erase(d.parts.begin() + pick(int(d.parts.size()))); break;
        default:
        {
          const auto a = pin_at(d.parts[size_t(pick(int(d.parts.size())))], 0), b = pin_at(d.parts[size_t(pick(int(d.parts.size())))], 0);
          d.wires.push_back({a[0], a[1], b[0], b[1], pick(2)});
        }
        }
    }
    else
    {
      const int n = 3 + pick(22);
      for (int i = 0; i < n; ++i)
      {
        Part p;
        p.id = i + 1;
        p.kind = i == 0 ? Kind::In : i == 1 ? Kind::Out : Kind(2 + pick(15));
        p.x = pick(24), p.y = pick(20), p.rot = pick(8);
        p.value = p.kind == Kind::C ? std::pow(10.0, -12 + pick(9)) : p.kind == Kind::L ? std::pow(10.0, -4 + pick(5)) : std::pow(10.0, 1 + pick(7));
        const char* models[] = {"", "1N34A", "LED", "2N5088", "AC128", "LM308", "J201", "BAT41", "MN3207", "Hall", "Plate"};
        p.model = models[pick(11)];
        p.taper = pick(3), p.pos = pick(11);
        d.parts.push_back(p);
      }
      for (int k = n + pick(n); k > 0; --k)
      {
        const Part &p = d.parts[size_t(pick(n))], &q = d.parts[size_t(pick(n))];
        const auto a = pin_at(p, pick(info(p.kind).pins)), b = pin_at(q, pick(info(q.kind).pins));
        d.wires.push_back({a[0], a[1], b[0], b[1], pick(2)});
      }
    }
    ++made;
    const auto t0 = std::chrono::steady_clock::now();
    Circuit c(d, 48000);
    slowest = std::max(slowest, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    if (!c.playable)
      continue;
    ++played;
    big = std::max<uint64_t>(big, c.largest_ports());
    float x[1200], y[1200];
    for (int i = 0; i < 1200; ++i)
      x[i] = float(0.4 * std::sin(i * 0.03) * (i < 1000));
    c.process(x, y, 1200);
    double peak = 0;
    for (float v : y)
    {
      if (!std::isfinite(v) || std::abs(v) > 8.001)
        ++wild;
      peak = std::max(peak, double(std::abs(v)));
    }
    sounding += peak > 1e-3;
    if (c.failed() > 0.001)
    {
      if (++shaky <= 0)
        printf("%s\n", write(d).c_str());
    }
  }
  printf("%llu circuits, %llu playable, %llu with sound, %llu with unsolved steps (%.2f%%), up to %llu ports, slowest build %.1f ms\n",
         (unsigned long long)made, (unsigned long long)played, (unsigned long long)sounding, (unsigned long long)shaky,
         100.0 * double(shaky) / double(std::max<uint64_t>(1, played)), (unsigned long long)big, slowest * 1e3);
  check(wild == 0, "no sample ran away or stopped being a number");
  check(double(shaky) < 0.03 * double(played), "few random circuits have steps that can't be solved");
}

static void speed()
{
  for (int i = 1; i < namb_pedals::kStarterCount; ++i)
  {
    const Design d = starter(i);
    Circuit c(d, 48000);
    std::vector<double> x(48000 * 4), y(x.size());
    double phase = 0;
    for (size_t n = 0; n < x.size(); ++n)
    {
      const double env = std::exp(-double(n % 24000) / 9000.0);
      phase += 1;
      x[n] = 0.35 * env * (std::sin(phase * 0.0144) + 0.6 * std::sin(phase * 0.0216) + 0.3 * std::sin(phase * 0.0431));
    }
    const auto t0 = std::chrono::steady_clock::now();
    double worst = 0;
    for (size_t n = 0; n < x.size(); n += 64)
    {
      const auto b0 = std::chrono::steady_clock::now();
      c.process(&x[n], &y[n], 64);
      worst = std::max(worst, std::chrono::duration<double>(std::chrono::steady_clock::now() - b0).count());
    }
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    printf("%-22s %5.1f%% of a core (worst block %.1f%%), %zu sections, up to %zu ports, %.2f rounds a step, %.4f%% unsolved\n",
           namb_pedals::kStarters[i].name, 100 * took / 4, 100 * worst / (64 / 48000.0), c.section_count(), c.largest_ports(), c.mean_rounds(),
           100 * c.failed());
  }
}

int main(int argc, char** argv)
{
  const std::string mode = argc > 1 ? argv[1] : "";
  if (mode == "random")
    random_circuits(argc > 2 ? atoi(argv[2]) : 10);
  else if (mode == "speed")
    speed();
  else
    checks();
  printf(bad ? "%d checks FAILED\n" : "all checks passed\n", bad);
  return bad ? 1 : 0;
}
