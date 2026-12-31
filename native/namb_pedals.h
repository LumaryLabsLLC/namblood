// namb_pedals.h: the pedals a player can start from, open and rewire. Standard textbook stages,
// drawn on the editor's grid in the text form of namb_circuit.h.
#pragma once

namespace namb_pedals
{

struct Starter
{
  const char* name;
  const char* type; // the heading it is listed under; "" for none
  const char* about;
  const char* text;
};

constexpr Starter kStarters[] = {
  {"Empty board", "", "An input, an output and nothing between them",
   R"(nbpedal 1
name New pedal
color 0
part 1 in 6 14 0 0 - 0 -1 0
part 2 out 42 14 0 0 - 0 -1 0
)"},

  {"Clean boost", "Boost", "One op-amp: louder, without changing the tone",
   R"(nbpedal 1
name Clean boost
color 2
part 1 in 6 14 0 0 - 0 -1 0
part 2 out 39 15 0 0 - 0 -1 0
part 3 c 11 14 0 1e-07 - 0 -1 0
part 4 r 13 17 1 1e+06 - 0 -1 0
part 5 vref 13 19 2 0 - 0 -1 0
part 6 opamp 21 13 0 0 TL072 0 -1 0
part 7 pot 21 7 4 100000 - 1 0 5 Gain
part 8 r 17 17 1 4700 - 0 -1 0
part 9 c 17 21 1 4.7e-07 - 0 -1 0
part 10 gnd 17 23 0 0 - 0 -1 0
part 11 c 28 13 0 1e-06 - 0 -1 0
part 12 pot 32 15 3 100000 - 1 1 9 Volume
part 13 gnd 32 17 0 0 - 0 -1 0
wire 8 14 9 14 0
wire 13 14 18 14 0
wire 13 14 13 15 0
wire 18 12 17 12 0
wire 17 12 17 15 0
wire 18 12 18 7 0
wire 18 7 19 7 0
wire 21 5 23 7 0
wire 23 7 24 7 0
wire 24 7 24 13 0
wire 24 13 26 13 0
wire 30 13 32 13 0
wire 34 15 37 15 0
)"},

  {"Soft drive", "Drive and fuzz", "Diodes in an op-amp's feedback: a smooth overdrive",
   R"(nbpedal 1
name Soft drive
color 3
part 1 in 4 16 0 0 - 0 -1 0
part 2 out 49 17 0 0 - 0 -1 0
part 3 c 9 16 0 2.2e-08 - 0 -1 0
part 4 r 11 19 1 510000 - 0 -1 0
part 5 vref 11 21 2 0 - 0 -1 0
part 6 opamp 20 15 0 0 JRC4558 0 -1 0
part 7 r 15 19 1 4700 - 0 -1 0
part 8 c 15 23 1 4.7e-08 - 0 -1 0
part 9 gnd 15 25 0 0 - 0 -1 0
part 10 d 20 10 0 0 1N4148 0 -1 0
part 11 d 20 7 2 0 1N4148 0 -1 0
part 12 r 19 3 0 51000 - 0 -1 0
part 13 pot 23 3 4 500000 - 1 0 5 Drive
part 14 r 29 15 0 4700 - 0 -1 0
part 15 pot 33 18 3 25000 - 0 1 5 Tone
part 16 c 33 22 1 4.7e-08 - 0 -1 0
part 17 gnd 33 24 0 0 - 0 -1 0
part 18 c 38 15 0 1e-06 - 0 -1 0
part 19 pot 42 17 3 100000 - 1 2 6 Level
part 20 gnd 42 19 0 0 - 0 -1 0
wire 6 16 7 16 0
wire 11 16 17 16 0
wire 11 16 11 17 0
wire 17 14 15 14 0
wire 15 14 15 17 0
wire 17 14 17 3 0
wire 18 10 17 10 0
wire 18 7 17 7 0
wire 22 10 26 10 0
wire 22 7 26 7 0
wire 23 1 25 3 0
wire 25 3 26 3 0
wire 26 3 26 15 0
wire 23 15 27 15 0
wire 31 15 36 15 0
wire 33 15 33 16 0
wire 35 18 35 16 1
wire 35 16 33 16 0
wire 40 15 42 15 0
wire 44 17 47 17 0
)"},

  {"Hard clip", "Drive and fuzz", "A lot of gain into diodes to ground: a biting distortion",
   R"(nbpedal 1
name Hard clip
color 1
part 1 in 4 16 0 0 - 0 -1 0
part 2 out 60 17 0 0 - 0 -1 0
part 3 c 9 16 0 2.2e-08 - 0 -1 0
part 4 r 11 19 1 1e+06 - 0 -1 0
part 5 vref 11 21 2 0 - 0 -1 0
part 6 opamp 20 15 0 0 LM308 0 -1 0
part 7 r 15 19 1 1000 - 0 -1 0
part 8 c 15 23 1 1e-06 - 0 -1 0
part 9 gnd 15 25 0 0 - 0 -1 0
part 10 pot 20 9 4 150000 - 1 0 5 Gain
part 11 c 20 5 0 1e-10 - 0 -1 0
part 12 c 26 15 0 4.7e-06 - 0 -1 0
part 13 r 31 15 0 1000 - 0 -1 0
part 14 d 35 18 1 0 1N4148 0 -1 0
part 15 d 41 18 3 0 1N4148 0 -1 0
part 16 gnd 35 20 0 0 - 0 -1 0
part 17 gnd 41 20 0 0 - 0 -1 0
part 18 pot 46 15 4 100000 - 1 1 3 Filter
part 19 c 49 22 1 3.3e-09 - 0 -1 0
part 20 gnd 49 24 0 0 - 0 -1 0
part 21 pot 55 17 3 500000 - 1 2 6 Level
part 22 gnd 55 19 0 0 - 0 -1 0
wire 6 16 7 16 0
wire 11 16 17 16 0
wire 11 16 11 17 0
wire 17 14 15 14 0
wire 15 14 15 17 0
wire 17 14 17 5 0
wire 17 5 18 5 0
wire 17 9 18 9 0
wire 20 7 22 9 0
wire 22 9 23 9 0
wire 22 5 23 5 0
wire 23 5 23 15 0
wire 23 15 24 15 0
wire 28 15 29 15 0
wire 33 15 44 15 0
wire 35 15 35 16 0
wire 41 15 41 16 0
wire 46 13 48 15 0
wire 48 15 55 15 0
wire 49 15 49 20 0
wire 57 17 58 17 0
)"},

  {"Two-transistor fuzz", "Drive and fuzz", "Two transistors that feed back into each other",
   R"(nbpedal 1
name Round fuzz
color 5
part 1 in 4 18 0 0 - 0 -1 0
part 2 out 43 12 0 0 - 0 -1 0
part 3 c 9 18 0 2.2e-06 - 0 -1 0
part 4 npn 16 18 0 0 BC108 0 -1 0
part 5 gnd 17 20 0 0 - 0 -1 0
part 6 r 17 11 1 33000 - 0 -1 0
part 7 v9 17 9 0 0 - 0 -1 0
part 8 npn 25 15 0 0 BC108 0 -1 0
part 9 r 26 11 1 8200 - 0 -1 0
part 10 r 26 7 1 470 - 0 -1 0
part 11 v9 26 5 0 0 - 0 -1 0
part 12 r 19 23 0 100000 - 0 -1 0
part 13 pot 26 25 3 1000 - 2 0 8 Fuzz
part 14 gnd 26 27 0 0 - 0 -1 0
part 15 c 30 27 1 2.2e-05 - 0 -1 0
part 16 gnd 30 29 0 0 - 0 -1 0
part 17 c 31 9 0 1e-08 - 0 -1 0
part 18 pot 36 12 3 500000 - 1 1 6 Volume
part 19 gnd 36 14 0 0 - 0 -1 0
wire 6 18 7 18 0
wire 11 18 14 18 0
wire 17 13 17 16 0
wire 17 15 23 15 0
wire 26 9 29 9 0
wire 12 18 12 23 0
wire 12 23 17 23 0
wire 21 23 26 23 0
wire 26 17 26 23 0
wire 28 25 30 25 0
wire 33 9 36 9 0
wire 36 9 36 10 0
wire 38 12 41 12 0
)"},

  {"One-transistor boost", "Boost", "One transistor pushed hard: a rough, simple boost",
   R"(nbpedal 1
name Rough boost
color 4
part 1 in 6 16 0 0 - 0 -1 0
part 2 out 39 15 0 0 - 0 -1 0
part 3 c 11 16 0 1e-07 - 0 -1 0
part 4 r 15 11 1 430000 - 0 -1 0
part 5 v9 15 9 0 0 - 0 -1 0
part 6 r 15 20 1 43000 - 0 -1 0
part 7 gnd 15 22 0 0 - 0 -1 0
part 8 npn 20 16 0 0 2N5088 0 -1 0
part 9 r 21 10 1 10000 - 0 -1 0
part 10 v9 21 8 0 0 - 0 -1 0
part 11 r 21 20 1 390 - 0 -1 0
part 12 gnd 21 22 0 0 - 0 -1 0
part 13 c 26 13 0 1e-07 - 0 -1 0
part 14 pot 32 15 3 100000 - 1 0 6 Boost
part 15 gnd 32 17 0 0 - 0 -1 0
wire 8 16 9 16 0
wire 13 16 18 16 0
wire 15 13 15 16 0
wire 15 16 15 18 0
wire 21 12 21 14 0
wire 21 13 24 13 0
wire 28 13 32 13 0
wire 34 15 37 15 0
)"},

  {"FET preamp", "Boost", "A field-effect transistor: warm, and gentle when pushed",
   R"(nbpedal 1
name FET preamp
color 6
part 1 in 6 16 0 0 - 0 -1 0
part 2 out 39 15 0 0 - 0 -1 0
part 3 c 11 16 0 2.2e-08 - 0 -1 0
part 4 r 15 19 1 1e+06 - 0 -1 0
part 5 gnd 15 21 0 0 - 0 -1 0
part 6 jfet 20 16 0 0 J201 0 -1 0
part 7 r 21 10 1 22000 - 0 -1 0
part 8 v9 21 8 0 0 - 0 -1 0
part 9 pot 21 20 3 5000 - 2 0 5 Bite
part 10 gnd 21 22 0 0 - 0 -1 0
part 11 c 25 22 1 2.2e-05 - 0 -1 0
part 12 gnd 25 24 0 0 - 0 -1 0
part 13 c 26 13 0 4.7e-08 - 0 -1 0
part 14 pot 32 15 3 500000 - 1 1 6 Volume
part 15 gnd 32 17 0 0 - 0 -1 0
wire 8 16 9 16 0
wire 13 16 18 16 0
wire 15 16 15 17 0
wire 21 12 21 14 0
wire 21 13 24 13 0
wire 23 20 25 20 0
wire 28 13 32 13 0
wire 34 15 37 15 0
)"},

  {"Echo", "Delay", "A delay chip: what goes in comes out again later, and some of it goes round",
   R"(nbpedal 1
name Echo
color 0
part 1 in 4 14 0 0 - 0 -1 0
part 2 c 10 14 0 1e-07 - 0 -1 0
part 3 r 12 17 1 1e+06 - 0 -1 0
part 4 vref 12 19 2 0 - 0 -1 0
part 5 opamp 17 13 0 0 TL072 0 -1 0
part 6 r 24 24 0 100000 - 0 -1 0
part 7 opamp 29 23 4 0 TL072 0 -1 0
part 8 vref 26 20 0 0 - 0 -1 0
part 9 r 29 28 0 100000 - 0 -1 0
part 10 delay 36 23 0 0 PT2399 0 -1 0
part 11 pot 36 29 3 50000 - 0 0 5 Time
part 12 gnd 36 31 0 0 - 0 -1 0
part 13 pot 33 34 4 100000 - 0 1 4 Repeats
part 14 vref 29 34 2 0 - 0 -1 0
part 15 r 29 32 0 110000 - 0 -1 0
part 16 pot 44 25 3 100000 - 0 2 5 Mix
part 17 vref 44 27 2 0 - 0 -1 0
part 18 r 46 21 1 100000 - 0 -1 0
part 19 r 30 14 0 100000 - 0 -1 0
part 20 opamp 47 13 4 0 TL072 0 -1 0
part 21 vref 44 10 0 0 - 0 -1 0
part 22 r 48 17 0 100000 - 0 -1 0
part 23 c 55 14 0 1e-06 - 0 -1 0
part 24 r 59 17 1 100000 - 0 -1 0
part 25 gnd 59 19 0 0 - 0 -1 0
part 26 out 66 14 0 0 - 0 -1 0
wire 6 14 8 14 0
wire 12 14 12 15 0
wire 12 14 14 14 0
wire 14 12 14 9 0
wire 14 9 20 9 0
wire 20 9 20 13 0
wire 20 13 22 14 0
wire 22 14 22 24 0
wire 26 22 26 20 0
wire 26 24 26 28 0
wire 26 28 27 28 0
wire 31 28 32 28 0
wire 32 28 32 23 0
wire 32 23 33 23 0
wire 36 26 36 27 0
wire 38 29 38 27 0
wire 38 27 36 27 0
wire 39 23 44 23 0
wire 35 34 39 23 0
wire 29 34 31 34 0
wire 31 32 33 32 0
wire 26 28 26 32 0
wire 26 32 27 32 0
wire 46 25 46 23 0
wire 46 19 44 14 0
wire 22 14 28 14 0
wire 32 14 44 14 0
wire 44 12 44 10 0
wire 44 17 46 17 0
wire 50 17 50 13 0
wire 50 13 53 14 0
wire 57 14 62 14 0
wire 59 14 59 15 0
wire 62 14 64 14 0
)"},
  {"Spring reverb", "Reverb", "A spring unit beside the guitar, with Decay, Tone and Mix",
   R"(nbpedal 1
name Spring reverb
color 7
part 1 in 4 14 0 0 - 0 -1 0
part 2 c 10 14 0 1e-07 - 0 -1 0
part 3 r 12 17 1 1e+06 - 0 -1 0
part 4 vref 12 19 2 0 - 0 -1 0
part 5 opamp 17 13 0 0 TL072 0 -1 0
part 6 c 24 23 0 2.2e-08 - 0 -1 0
part 7 r 26 26 1 68000 - 0 -1 0
part 8 vref 26 28 2 0 - 0 -1 0
part 9 reverb 33 23 0 0 Spring 0 -1 0
part 10 pot 33 29 3 50000 - 0 0 4 Decay
part 11 gnd 33 31 0 0 - 0 -1 0
part 12 r 38 23 0 4700 - 0 -1 0
part 13 pot 42 26 3 25000 - 1 1 7 Tone
part 14 c 42 30 1 4.7e-08 - 0 -1 0
part 15 gnd 42 32 0 0 - 0 -1 0
part 16 pot 49 25 3 100000 - 0 2 5 Mix
part 17 vref 49 27 2 0 - 0 -1 0
part 18 r 51 21 1 100000 - 0 -1 0
part 19 r 30 14 0 100000 - 0 -1 0
part 20 opamp 52 13 4 0 TL072 0 -1 0
part 21 vref 49 10 0 0 - 0 -1 0
part 22 r 53 17 0 100000 - 0 -1 0
part 23 c 60 14 0 1e-06 - 0 -1 0
part 24 r 64 17 1 100000 - 0 -1 0
part 25 gnd 64 19 0 0 - 0 -1 0
part 26 out 71 14 0 0 - 0 -1 0
wire 6 14 8 14 0
wire 12 14 12 15 0
wire 12 14 14 14 0
wire 14 12 14 9 0
wire 14 9 20 9 0
wire 20 9 20 13 0
wire 20 13 22 14 0
wire 22 14 22 23 0
wire 26 23 26 24 0
wire 26 23 30 23 0
wire 33 26 33 27 0
wire 35 29 35 27 0
wire 35 27 33 27 0
wire 40 23 49 23 0
wire 42 23 42 24 0
wire 44 26 44 24 0
wire 44 24 42 24 0
wire 51 25 51 23 0
wire 51 19 49 14 0
wire 22 14 28 14 0
wire 32 14 49 14 0
wire 49 12 49 10 0
wire 49 17 51 17 0
wire 55 17 55 13 0
wire 55 13 58 14 0
wire 62 14 67 14 0
wire 64 14 64 15 0
wire 67 14 69 14 0
)"},
};

constexpr int kStarterCount = int(sizeof(kStarters) / sizeof(kStarters[0]));

} // namespace namb_pedals
