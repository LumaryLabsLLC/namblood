#!/usr/bin/env python3
"""Builds NAM Blood's drum kit (assets/drums) from Karoryfer's Big Rusty Drums (CC0).

Each hit is its close mic and the overheads mixed to stereo, at 48 kHz, with long cymbal
tails trimmed and faded. Every piece is levelled once (all its layers by the same gain),
so the soft, medium and hard layers keep their natural difference.

It also writes kit.json: each hit's loudness (the loudest 400 ms window, EBU R128, in LUFS),
which the engine uses to play every piece at its place in the mix and every velocity at an
even step, whichever layer sounds.

  tools/build_drumkit.py third_party/bigrusty assets/drums
  tools/build_drumkit.py --measure assets/drums      (kit.json only)
"""
import glob, json, os, re, subprocess, sys, shutil

def loudness(path):
    """The loudest momentary (400 ms) loudness of a hit, padded so the window fits."""
    r = subprocess.run(["ffmpeg", "-hide_banner", "-nostats", "-i", path, "-af", "apad=pad_dur=0.5,ebur128=peak=none",
                        "-f", "null", "-"], capture_output=True, text=True)
    ms = [float(m) for m in re.findall(r"M:\s*(-?[\d.]+)", r.stderr)]
    return round(max(ms), 2) if ms else -70.0

def measure(out):
    lufs = {}
    for f in sorted(glob.glob(os.path.join(out, "*.flac"))):
        lufs[os.path.basename(f)[:-5]] = loudness(f)
    with open(os.path.join(out, "kit.json"), "w") as fh:
        json.dump({"format": "namblood-kit", "loudness": lufs}, fh, indent=1, sort_keys=True)
    print(f"kit.json: {len(lufs)} hits measured", flush=True)

if len(sys.argv) == 3 and sys.argv[1] == "--measure":
    measure(sys.argv[2])
    sys.exit(0)

SRC, OUT = sys.argv[1], sys.argv[2]

# piece: (source folder, close mic, seconds kept, peak target dBFS of the hardest layer,
#         close mic level against the overheads)
PIECES = {
    "kick":     ("kick_24/kick",     "kick", 1.2, -2.0, 1.0),
    "snare":    ("snare_14/center",  "top",  1.4, -3.0, 0.8),
    "rimshot":  ("snare_14/rimshot", "top",  1.4, -3.0, 0.8),
    "stick":    ("snare_14/rc",      "top",  0.6, -9.0, 0.8),
    "hat":      ("hihat_14/cl",      "cl",   0.8, -10.0, 0.6),
    "hatpedal": ("hihat_14/chik",    "cl",   0.6, -12.0, 0.6),
    "hatopen":  ("hihat_14/open",    "cl",   2.5, -9.0, 0.6),
    "tom1":     ("tom_14/center",    "cl",   2.0, -4.0, 0.8),
    "tom2":     ("tom_15/center",    "cl",   2.2, -4.0, 0.8),
    "tom3":     ("tom_18/center",    "cl",   2.6, -4.0, 0.8),
    "ride":     ("ride_22/rd",       "cl",   3.0, -11.0, 0.5),
    "bell":     ("ride_22/bl",       "cl",   3.0, -10.0, 0.5),
    "crash":    ("crash_17/cr",      "cl",   4.5, -7.0, 0.5),
}

def ff(*args):
    return subprocess.run(["ffmpeg", "-v", "error", "-y", *args], capture_output=True, text=True, check=True)

def peak_db(path):
    r = subprocess.run(["ffmpeg", "-v", "info", "-i", path, "-af", "volumedetect", "-f", "null", "-"],
                       capture_output=True, text=True)
    m = re.search(r"max_volume: (-?[\d.]+) dB", r.stderr)
    return float(m.group(1)) if m else 0.0

os.makedirs(OUT, exist_ok=True)
tmp = os.path.join(OUT, ".tmp"); os.makedirs(tmp, exist_ok=True)
for piece, (folder, close, secs, target, close_gain) in PIECES.items():
    files = sorted(os.listdir(os.path.join(SRC, folder, close)))
    hits = {}
    for f in files:
        m = re.search(r"vl(\d+)_rr(\d+)\.flac$", f)
        if m:
            hits.setdefault(int(m.group(1)), []).append((int(m.group(2)), f))
    layers = sorted(hits)  # soft, medium, hard
    assert len(layers) == 3, (piece, layers)
    fade = min(0.4, secs * 0.3)
    made = []
    for li, vl in enumerate(layers):
        for rr, f in sorted(hits[vl]):
            a = os.path.join(SRC, folder, close, f)
            b = os.path.join(SRC, folder, "oh", f)
            out = os.path.join(tmp, f"{piece}_{li + 1}_{rr}.wav")
            ff("-i", a, "-i", b, "-filter_complex",
               f"[0:a]pan=stereo|c0=c0|c1=c0,volume={close_gain}[c];"
               f"[c][1:a]amix=inputs=2:normalize=0,aresample=48000:filter_size=64:cutoff=0.97,"
               f"atrim=0:{secs},afade=t=out:st={secs - fade}:d={fade}",
               "-c:a", "pcm_f32le", out)
            made.append((li, out))
    hardest = max(peak_db(p) for li, p in made if li == 2)
    gain = target - hardest
    for li, p in made:
        dst = os.path.join(OUT, os.path.basename(p)[:-4] + ".flac")
        ff("-i", p, "-af", f"volume={gain:.2f}dB", "-sample_fmt", "s16", "-c:a", "flac", "-compression_level", "12", dst)
    print(f"{piece:9s} layers {layers} gain {gain:+.1f} dB, {len(made)} hits", flush=True)
shutil.rmtree(tmp)
shutil.copy(os.path.join(SRC, "LICENSE"), os.path.join(OUT, "LICENSE"))
with open(os.path.join(OUT, "README.md"), "w") as f:
    f.write("Drum samples from Big Rusty Drums by Karoryfer Samples (CC0 1.0, see LICENSE), "
            "remixed for NAM Blood by tools/build_drumkit.py.\n")
measure(OUT)
