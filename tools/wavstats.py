"""Prints peak/RMS (dBFS) and NaN count for float32 or int16 WAV files."""
import math, struct, sys, wave

def read(path):
    with open(path, "rb") as f:
        data = f.read()
    # Minimal RIFF walk to support WAVE_FORMAT_IEEE_FLOAT / EXTENSIBLE.
    pos, fmt, ch, bits, frames = 12, None, 1, 16, b""
    while pos + 8 <= len(data):
        cid, size = data[pos:pos+4], struct.unpack("<I", data[pos+4:pos+8])[0]
        body = data[pos+8:pos+8+size]
        if cid == b"fmt ":
            fmt, ch = struct.unpack("<HH", body[:4]); bits = struct.unpack("<H", body[14:16])[0]
        elif cid == b"data":
            frames = body
        pos += 8 + size + (size & 1)
    if bits == 32:
        vals = struct.unpack(f"<{len(frames)//4}f", frames)
    else:
        vals = [v / 32768 for v in struct.unpack(f"<{len(frames)//2}h", frames)]
    return vals, ch

for p in sys.argv[1:]:
    v, ch = read(p)
    nan = sum(1 for x in v if x != x)
    good = [x for x in v if x == x]
    peak = max(abs(x) for x in good) or 1e-12
    rms = math.sqrt(sum(x * x for x in good) / max(1, len(good))) or 1e-12
    print(f"{p}: ch={ch} secs={len(v)/ch/48000:.2f} peak={20*math.log10(peak):6.1f} dBFS rms={20*math.log10(rms):6.1f} dBFS nan={nan}")
