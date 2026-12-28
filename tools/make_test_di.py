"""Writes assets/test_di.wav: a few seconds of plucked "guitar" (Karplus-Strong) at DI level.

Lets you hear a model without plugging in a guitar. Stdlib only.
"""
import math, random, struct, wave, sys

RATE = 48000
random.seed(7)

def pluck(freq, seconds, level):
    n = int(RATE / freq)
    buf = [random.uniform(-1, 1) for _ in range(n)]
    out = []
    for i in range(int(RATE * seconds)):
        j = i % n
        nxt = buf[(i + 1) % n]
        buf[j] = 0.996 * 0.5 * (buf[j] + nxt)
        out.append(buf[j] * level)
    return out

def chord(freqs, seconds, level, strum=0.012):
    total = [0.0] * int(RATE * seconds)
    for k, f in enumerate(freqs):
        off = int(k * strum * RATE)
        for i, s in enumerate(pluck(f, seconds - k * strum, level)):
            if off + i < len(total):
                total[off + i] += s
    return total

E2, A2, D3, G3, B3, E4 = 82.41, 110.0, 146.83, 196.0, 246.94, 329.63
song = []
song += chord([E2, 123.47, 164.81], 1.0, 0.22)          # E5 power chord
song += chord([A2, 164.81, 220.0], 1.0, 0.22)           # A5
song += chord([146.83, 220.0, 293.66], 1.0, 0.22)       # D5
for f in [E2, 98.0, 110.0, 123.47, 146.83, 164.81, 196.0, 220.0]:  # riff
    song += pluck(f, 0.25, 0.3)
song += chord([E2, 123.47, 164.81, 207.65, 246.94, 329.63], 2.0, 0.12)  # open E
peak = max(abs(s) for s in song)
song = [s * 0.35 / peak for s in song]  # about -9 dBFS peaks, like a DI

path = sys.argv[1] if len(sys.argv) > 1 else "assets/test_di.wav"
with wave.open(path, "wb") as w:
    w.setnchannels(1); w.setsampwidth(2); w.setframerate(RATE)
    w.writeframes(b"".join(struct.pack("<h", int(max(-1, min(1, s)) * 32767)) for s in song))
print("wrote", path, f"{len(song)/RATE:.1f}s")
