#!/usr/bin/env python3
"""Builds the riffs the pedal designer plays (assets/riffs): short loops of a dry electric guitar
and bass, an upright piano and an electric one, put together from single notes of Karoryfer
Samples' Black And Green Guitars and Black And Blue Basses, FreePats' Upright piano KW (all CC0)
and Greg Sullivan's Wurlitzer EP200 (CC BY 3.0).

  tools/build_riffs.py --list                          the notes it needs, and nothing else
  tools/build_riffs.py third_party/riffs assets/riffs  fetches the ones missing, then builds

Every note starts on time, every riff is brought to one loudness, and only the click of the pick is
held back a little, as it stands far above the string. Each riff loops without a seam: what still rings at its end is mixed into its start. Needs ffmpeg.
Notes are named as written for guitar and bass, an octave above how they sound; for the pianos as
they sound (c4 is the middle one). Not every key of those was recorded: the nearest one is retuned.
"""
import os, re, subprocess, sys, urllib.parse, urllib.request
from array import array

RATE = 48000
BASE = "https://raw.githubusercontent.com/sfzinstruments"
GUITAR = f"{BASE}/karoryfer.black-and-green-guitars/b3b3249d37dc977a1a297bd2dc053e6d9b6b805c/Samples/black"
BASS = f"{BASE}/karoryfer.black-and-blue-basses/6e7d674cdb41be7a54dbccb15472401ad01099b9/Samples/darkblack"
UPRIGHT = "https://raw.githubusercontent.com/freepats/upright-piano-KW/570f6c60ed2eff67accad3b85d5b452e57a3ad28/samples"
WURLI = f"{BASE}/GregSullivan.E-Pianos/8c3e581acda3594b553948ff0222d4f84a698376/Wurlitzer%20EP200/Samples"
MAX_FILES, MAX_BYTES = 180, 80 * 1024 * 1024

# The keys that were recorded, softly (L) and hard (H), and how many cents the Wurlitzer's are off.
UPRIGHT_KEYS = {
    "L": "c1 d#1 f#1 a1 c2 d#2 f#2 a2 c3 d#3 f#3 a3 c4 d#4 f#4 a4 c5 d#5 f#5 a5 c6".split(),
    "H": "c1 d#1 f#1 a1 b1 c2 d#2 f#2 b2 c3 d#3 f#3 a3 b3 d#4 f#4 a4 b4 c5 d#5 f#5 a5 b5 c6".split(),
}
WURLI_KEYS = {
    "mp": {"a1": -5, "e2": -4, "a2": -2, "eb3": -9, "ab3": -8, "db4": 4, "gb4": 7, "b4": -5, "db5": 3, "g5": -8},
    "f": {"a1": -5, "c2": -7, "f2": -6, "b2": -8, "e3": -4, "ab3": -11, "db4": -2, "ab4": 0, "db5": 3, "g5": -7},
    "ff": {"a1": -5, "c2": -7, "f2": -6, "b2": -8, "e3": -2, "ab3": -8, "db4": 2, "e4": -3, "g4": 3, "db5": -1, "g5": -7},
}


def key(note):
    """c4 is 60."""
    return 12 * int(note[-1]) + 12 + "c d ef g a b".index(note[0]) + note.count("#") - note[1:].count("b")


def url(instrument, note, touch, take):
    """Where a note's recording is, and by how many semitones it has to be moved."""
    if instrument == "upright":
        near = min(UPRIGHT_KEYS[touch], key=lambda k: abs(key(k) - key(note)))
        return f"{UPRIGHT}/{urllib.parse.quote(near.upper())}v{touch}.flac", key(note) - key(near)
    if instrument == "wurli":
        near = min(WURLI_KEYS[touch], key=lambda k: abs(key(k) - key(note)))
        return f"{WURLI}/{near}{touch}.flac", key(note) - key(near) + WURLI_KEYS[touch][near] / 100
    return string(instrument, note, touch, take), 0


def string(instrument, note, touch, take):
    if instrument == "guitar":
        if touch == "stac":
            return f"{GUITAR}/stac/staccato_{note}_rr{take}.wav"
        return f"{GUITAR}/ord/twang_{note}_{touch}_rr{take}.wav"
    if touch == "stac":
        return f"{BASS}/stac/darkblack_{note}_stac_rr{take}.wav"
    return f"{BASS}/reg/darkblack_{note}_{touch}_rr{take}.wav"


# Every riff: bars of four beats, as (beat, length in beats, note, touch, level).

def picking():
    out = []
    chords = [["a3", "e4", "a4", "c5", "e5"], ["f3", "c4", "f4", "a4", "c5"], ["c4", "g4", "c5", "e5", "g5"], ["g3", "d4", "g4", "b4", "d5"]]
    for bar, c in enumerate(chords):
        for i, k in enumerate([0, 1, 2, 3, 4, 3, 2, 1]):
            out.append((bar * 4 + i * 0.5, 4 - i * 0.5, c[k], "mf", 1.0 if i in (0, 4) else 0.8))
    return out


def strumming():
    out = []
    chords = [["g3", "b3", "d4", "g4", "b4", "g5"], ["d4", "a4", "d5", "gb5"], ["e3", "b3", "e4", "g4", "b4", "e5"], ["c4", "e4", "g4", "c5", "e5"]]
    for bar, c in enumerate(chords):
        for at, length, level, up in [(0, 1.5, 1.0, False), (1.5, 0.5, 0.65, True), (2, 1, 0.9, False), (3, 0.5, 0.8, False), (3.5, 0.5, 0.6, True)]:
            strings = list(reversed(c))[:4] if up else c
            for k, note in enumerate(strings):
                out.append((bar * 4 + at + k * 0.022, length, note, "mf", level))
    return out


def rock():
    e, g, a, d = ["e3", "b3", "e4"], ["g3", "d4", "g4"], ["a3", "e4", "a4"], ["d4", "a4", "d5"]
    bar1 = [(0, 1, e), (1, 0, 0), (1.5, 0, 0), (2, 0.5, g), (2.5, 0, 0), (3, 1, a)]
    bar2 = [(0, 0, 0), (0.5, 0, 0), (1, 1, e), (2, 0, 0), (2.5, 0.5, d), (3, 1, a)]
    bar4 = [(0, 1, g), (1, 0.5, g), (1.5, 0.5, a), (2, 2, e)]
    out = []
    for bar, notes in enumerate([bar1, bar2, bar1, bar4]):
        for at, length, chord in notes:
            if not chord:
                out.append((bar * 4 + at, 0.4, "e3", "stac", 1.0))
                continue
            for k, note in enumerate(chord):
                out.append((bar * 4 + at + k * 0.01, length * 0.96, note, "f", 0.9))
    return out


def lead():
    bars = [
        [(0, 0.5, "e5"), (0.5, 0.5, "g5"), (1, 1.5, "a5"), (2.5, 0.5, "c6"), (3, 1, "a5")],
        [(0, 0.5, "g5"), (0.5, 0.5, "a5"), (1, 0.5, "g5"), (1.5, 0.5, "e5"), (2, 2, "d5")],
        [(0, 0.5, "e5"), (0.5, 0.5, "g5"), (1, 0.5, "a5"), (1.5, 0.5, "c6"), (2, 1, "d6"), (3, 1, "c6")],
        [(0, 0.5, "a5"), (0.5, 0.5, "g5"), (1, 0.5, "e5"), (1.5, 0.5, "d5"), (2, 2, "a4")],
    ]
    # The low notes of the line carry more than the high ones: evened out.
    even = {"a4": 0.5, "d5": 0.75}
    return [(b * 4 + at, length, note, "f", even.get(note, 1.0)) for b, bar in enumerate(bars) for at, length, note in bar]


def groove():
    a = [(0, 0.75, "e2"), (1, 0, "e2"), (1.5, 0.5, "g2"), (2, 0.6, "a2"), (2.75, 0, "a2"), (3, 0.5, "b2"), (3.5, 0.5, "d3")]
    b = [(0, 0.75, "e3"), (1, 0, "e2"), (1.5, 0.5, "d3"), (2, 0.6, "b2"), (2.75, 0, "a2"), (3, 0.5, "a2"), (3.5, 0.5, "g2")]
    c = [(0, 0.75, "a2"), (1, 0, "a2"), (1.5, 0.5, "b2"), (2, 1, "d3"), (3, 0.5, "b2"), (3.5, 0.5, "g2")]
    out = []
    for i, bar in enumerate([a, b, a, c]):
        for at, length, note in bar:
            out.append((i * 4 + at, length or 0.25, note, "mf" if length else "stac", 1.0 if length else 0.8))
    return out


def driving():
    return [(bar * 4 + i * 0.5, 0.47, note, "f", 1.0 if i % 2 == 0 else 0.85) for bar, note in enumerate(["e2", "g2", "a2", "d3"]) for i in range(8)]


def ballad():
    out = []
    left = [["d2", "a2", "f#3", "a3"], ["c#2", "a2", "e3", "a3"], ["b1", "f#2", "d3", "a3"], ["g2", "d3", "b3"]]
    chords = [["d4", "f#4"], ["c#4", "e4"], ["d4", "f#4"], ["b3", "d4"]]
    tops = [
        [(0, 2, "a4"), (2, 1, "b4"), (3, 0.5, "a4"), (3.5, 0.5, "f#4")],
        [(0, 2, "a4"), (2, 1, "c#5"), (3, 0.5, "b4"), (3.5, 0.5, "a4")],
        [(0, 2, "b4"), (2, 1, "d5"), (3, 0.5, "c#5"), (3.5, 0.5, "a4")],
        [(0, 2, "a4"), (2, 1, "e4"), (3, 1, "c#5")],
    ]
    for bar in range(4):
        # The pedal is down for the bar; in the last one it changes halfway.
        until = 4 if bar < 3 else 2
        for i, note in enumerate(left[bar]):
            out.append((bar * 4 + i * 0.5, until - i * 0.5, note, "L", 0.95 if i == 0 else 0.6))
        for note in chords[bar]:
            out.append((bar * 4, until, note, "L", 0.7))
        for at, _, note in tops[bar]:
            out.append((bar * 4 + at, (4 if at >= until else until) - at, note, "L", 1.0))
    for at, note in [(14, "a1"), (14.5, "e3"), (15, "a3"), (15.5, "e4")]:
        out.append((at, 16 - at, note, "L", 0.8 if at == 14 else 0.55))
    return out


def boogie():
    swung = lambda i: i // 2 + (2 / 3 if i % 2 else 0)
    left = {"c": "c2 e2 g2 a2 bb2 a2 g2 e2", "f": "f2 a2 c3 d3 eb3 d3 c3 a2", "g": "g2 b2 d3 e3 f3 e3 d3 b2"}
    c, f, g = ["e4", "g4", "bb4"], ["eb4", "a4", "c5"], ["f4", "b4", "d5"]
    out = []
    for bar, root in enumerate("cfcg"):
        for i, note in enumerate(left[root].split()):
            out.append((bar * 4 + swung(i), 0.62 if i % 2 == 0 else 0.33, note, "H", 0.75 if i % 2 == 0 else 0.6))
    right = [
        [(0, 0.6, c), (1 + 2 / 3, 0.33, c), (2 + 2 / 3, 1, ["e4", "g4", "c5"])],
        [(0, 0.6, f), (1 + 2 / 3, 0.33, f), (2 + 2 / 3, 1, f)],
        [(0, 0.33, ["eb4"]), (1 / 3, 0.33, ["e4"]), (2 / 3, 0.33, ["g4"]), (1, 0.9, ["c5"]), (2, 0.6, ["g4", "bb4"]), (2 + 2 / 3, 0.33, ["eb4", "g4"]), (3, 0.9, ["c4", "e4"])],
        [(0, 0.6, g), (1 + 2 / 3, 0.33, g), (2 + 2 / 3, 0.33, ["f4", "a4", "c5"]), (3, 0.9, ["f4", "g4", "b4"])],
    ]
    for bar, stabs in enumerate(right):
        for at, length, chord in stabs:
            for note in chord:
                out.append((bar * 4 + at, length, note, "H", 0.8))
    return out


def electric():
    em, a = ["g3", "b3", "d4", "f#4"], ["g3", "b3", "c#4", "f#4"]
    out = []
    for bar, chord in enumerate([em, a, em, a]):
        root, fifth = ("e2", "b2") if bar % 2 == 0 else ("a1", "e2")
        for at, length, note, level in [(0, 0.9, root, 0.9), (1.75, 0.2, root, 0.6), (2, 0.4, root, 0.8), (3, 0.5, fifth, 0.75)]:
            out.append((bar * 4 + at, length, note, "f", level))
        stabs = [(0.5, 0.95, "f", 0.8), (1.5, 0.35, "ff", 0.85), (2.5, 1.2, "f", 0.8), (3.75, 0.2, "mp", 0.5)]
        for at, length, touch, level in stabs if bar < 3 else stabs[:2]:
            for note in chord:
                out.append((bar * 4 + at, length, note, touch, level))
    for at, length, chord in [(14.5, 0.25, ["d4", "g4"]), (14.75, 0.25, ["e4", "a4"]), (15, 0.5, ["g4", "b4"]), (15.5, 0.4, ["e4", "a4"])]:
        for note in chord:
            out.append((at, length, note, "ff", 0.8))
    return out


def electriclead():
    bars = [
        [(0, 0.75, "d5"), (0.75, 0.25, "c5"), (1, 0.5, "a4"), (1.5, 0.5, "g4"), (2, 1.5, "a4"), (3.5, 0.5, "c5")],
        [(0, 0.5, "d5"), (0.5, 0.5, "f5"), (1, 1, "g5"), (2, 0.5, "f5"), (2.5, 0.5, "d5"), (3, 1, "c5")],
        [(0, 0.95, "a4 d5"), (1, 0.45, "g4 c5"), (1.5, 0.95, "a4 d5"), (2.5, 0.5, "f5"), (3, 0.5, "d5"), (3.5, 0.5, "c5")],
        [(0, 0.5, "a4"), (0.5, 0.5, "g4"), (1, 0.5, "f4"), (1.5, 0.5, "g4"), (2, 1.9, "a3 d4")],
    ]
    return [(b * 4 + at, length, note, "ff", 1.0 if len(notes) == 2 else 0.8) for b, bar in enumerate(bars) for at, length, notes in bar for note in notes.split()]


# file, instrument, beats a minute, loudness in LUFS, takes to go round, the notes
RIFFS = [
    ("picking", "guitar", 96, -25, 2, picking()),
    ("strumming", "guitar", 104, -24, 2, strumming()),
    ("rock", "guitar", 122, -24, 2, rock()),
    ("lead", "guitar", 92, -26, 2, lead()),
    ("groove", "bass", 96, -23, 2, groove()),
    ("driving", "bass", 126, -23, 4, driving()),
    ("ballad", "upright", 72, -25, 1, ballad()),
    ("boogie", "upright", 138, -25, 1, boogie()),
    ("electric", "wurli", 94, -25, 1, electric()),
    ("electriclead", "wurli", 88, -25, 1, electriclead()),
]
# How long a note takes to die once it is let go, in seconds: a hand on a string, a felt damper.
LET_GO = {"guitar": 0.04, "bass": 0.04, "upright": 0.18, "wurli": 0.12}
BEATS = 16
CEILING = -7  # dBFS; a full-scale sample is 3 V at a pedal's input, so this is a hard-struck 1.3 V


def takes(riff):
    """The notes with the recording each one uses, going round the takes so none repeats at once."""
    _, instrument, _, _, rounds, notes = riff
    seen, out = {}, []
    for at, length, note, touch, level in sorted(notes):
        n = seen.get((note, touch), 0)
        seen[(note, touch)] = n + 1
        out.append((at, length, note, level, *url(instrument, note, touch, n % rounds + 1)))
    return out


def local(src, link):
    return os.path.join(src, "-".join(urllib.parse.unquote(link).split("/")[-2:]))


def fetch(src):
    os.makedirs(src, exist_ok=True)
    links = sorted({n[4] for r in RIFFS for n in takes(r)})
    if len(links) > MAX_FILES:
        sys.exit(f"{len(links)} files are more than the {MAX_FILES} allowed")
    total = 0
    for link in links:
        path = local(src, link)
        if not os.path.exists(path):
            with urllib.request.urlopen(link, timeout=60) as r:
                data = r.read()
            if data[:4] != (b"fLaC" if link.endswith(".flac") else b"RIFF"):
                sys.exit(f"not a recording: {link}")
            with open(path + ".part", "wb") as f:
                f.write(data)
            os.replace(path + ".part", path)
        total += os.path.getsize(path)
        if total > MAX_BYTES:
            sys.exit("more than 50 MB: stopping")
    print(f"{len(links)} notes, {total / 1048576:.1f} MB")


def read(path, by, cache={}):
    if (path, by) not in cache:
        tune = ["-af", f"aresample={RATE},asetrate={round(RATE * 2 ** (by / 12))}"] if by else []
        raw = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-ac", "1", *tune, "-ar", str(RATE), "-f", "f32le", "-"], capture_output=True, check=True).stdout
        x = array("f", raw)
        # From just before the string is struck.
        top = max(map(abs, x))
        first = next(i for i, v in enumerate(x) if abs(v) > top * 0.15)
        x = x[max(0, first - RATE // 250):]
        # Up from silence in 2 ms: the string is seldom quite at rest there.
        for k in range(RATE // 500):
            x[k] *= k / (RATE // 500)
        cache[path, by] = x
    return cache[path, by]


def strength(x):
    """How loud a note is over its first 0.3 s."""
    w = x[:RATE * 3 // 10]
    return (sum(v * v for v in w) / len(w)) ** 0.5


def build(riff, src, out):
    name, instrument, tempo, loud, _, _ = riff
    beat = 60.0 / tempo * RATE
    size = round(BEATS * beat)
    mix = [0.0] * size
    notes = takes(riff)
    for at, length, note, level, link, by in notes:
        x = read(local(src, link), by)
        # Keys were struck by hand, some far harder than their neighbours: evened out.
        if instrument in ("upright", "wurli"):
            level *= 0.3 / strength(x)
        # Until it is let go, or its string is played again; then it dies.
        again = [n[0] - at for n in notes if n[2] == note and n[0] > at]
        hold = int(min([length] + again) * beat)
        fade = int(LET_GO[instrument] * RATE)
        start = int(at * beat)
        for k in range(min(len(x), hold + fade)):
            g = level if k < hold else level * (1 - (k - hold) / fade)
            mix[(start + k) % size] += x[k] * g
    mean = sum(mix) / size
    # Three times round, so that measuring and limiting never meet a beginning.
    round_ = array("f", [v - mean for v in mix])
    thrice = (round_ * 3).tobytes()
    raw = ["ffmpeg", "-hide_banner", "-nostats", "-f", "f32le", "-ar", str(RATE), "-ac", "1", "-i", "-"]
    said = subprocess.run(raw + ["-af", "ebur128=framelog=quiet", "-f", "null", "-"], input=thrice, capture_output=True, check=True).stderr.decode()
    gain = loud - float(re.findall(r"I:\s*(-?[\d.]+) LUFS", said)[-1])
    chain = f"volume={gain}dB,alimiter=limit={10 ** (CEILING / 20)}:attack=1:release=30:level=false:latency=true,atrim=start_sample={size}:end_sample={2 * size}"
    subprocess.run(raw + ["-v", "error", "-y", "-af", chain, "-sample_fmt", "s16", "-compression_level", "12", os.path.join(out, name + ".flac")], input=thrice, check=True)
    print(f"{name}: {size / RATE:.1f} s")


if __name__ == "__main__":
    if sys.argv[1:] == ["--list"]:
        for link in sorted({n[4] for r in RIFFS for n in takes(r)}):
            print(link)
    elif len(sys.argv) == 3:
        fetch(sys.argv[1])
        os.makedirs(sys.argv[2], exist_ok=True)
        for r in RIFFS:
            build(r, sys.argv[1], sys.argv[2])
    else:
        sys.exit(__doc__)
