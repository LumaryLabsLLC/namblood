# NAM Blood

A macOS amp sim that runs [Neural Amp Modeler](https://github.com/sdatkinson/NeuralAmpModelerCore) captures, with a built-in browser for [TONE3000](https://www.tone3000.com) uploads. The UI is written in [Blood](https://blood-lang.org); the audio engine is C++ (NAM Core + miniaudio).

## Build and run

```sh
export PATH="$HOME/.blood/bin:$PATH"
make run          # build and launch build/namblood
make app          # build "build/NAM Blood.app" (asks for microphone access properly)
make test         # Blood tests + an offline render through a sample model
```

Requires macOS 15+, Xcode command line tools and Blood 0.0.25.

## TONE3000

- **Hot** (trending) works without an account.
- New, Liked, Saved, Mine, downloads and **Browse the full catalog** need you to sign in, which needs a TONE3000 **publishable key** (`t3k_pub_…`, from TONE3000 → Settings → API keys). Paste it in the sidebar (stored in your Keychain), set `T3K_CLIENT_ID` in the environment, or bake it in with `make T3K_CLIENT_ID=t3k_pub_…`. Never use a `t3k_cs_` secret key.
- Sign-in uses OAuth with PKCE in your browser and a loopback redirect to `127.0.0.1`.
- Downloads land in `~/Music/NAM Blood/TONE3000/<tone>/` and go into the chain as a new block (**Add**) or in place of the selected one (**Swap**).

## Signal chain

```
IN → input gain → gate → [block 1] → [block 2] → … → [block 6] → EQ → output gain → limiter → OUT
```

- Up to six blocks, each a NAM capture (`.nam`) or an impulse response (`.wav`), in any order: pedal → amp → cab → room, two amps in a row, whatever you like.
- Each block has on/off, input and output gain (±24 dB), wet mix, and (for captures) loudness normalize to −18 dB. Output gain applies after the wet/dry blend.
- IRs are scaled to unit energy; a cab-length IR (≤ 1 s, or a TONE3000 "cab" tone) gets a further −18 dB.
- The gate listens to the clean input and closes after the last capture, where amp hiss appears. Bass/mid/treble use the TONE3000 plugin's voicing.
- 48 kHz, 128-frame buffers. Blocks are swapped without the audio thread allocating or locking.

Add blocks with **+** (files) or **Add** / **Swap** on a TONE3000 capture. Click a block to edit it.

## Presets

- **Save…** writes a `.nbpreset` (JSON: global settings plus each block's file and settings).
- **Open…** reads a `.nbpreset` or a TONE3000 plugin `.t3kpreset`. The models inside a `.t3kpreset` are unpacked to `~/Music/NAM Blood/Imported/<preset>/`. The TONE3000 app's own presets are listed in the Presets panel.
- From a `.t3kpreset` NAM Blood takes the main chain (blocks, gains, mix, normalize), EQ, gate and levels. It leaves out the second (stereo/dual) chain, per-block 6-band EQ, pitch, spread and align, which it does not have.

## Layout

- `src/` — Blood UI (`main.blood`, `widgets.blood`, `t3k.blood`, `engine.blood`), tests, and `snapshot.blood` (renders the window to PNG: `./build/snapshot out.png [demo|live]`).
- `native/` — engine (`namb_engine.cpp`), TONE3000 client (`t3k_mac.mm`), CLI renderer (`namb_cli.c`: `namb_cli IN.wav OUT.wav BLOCK...`, `--preset`, `--t3k-presets`, `--devices`).
- `third_party/` — NeuralAmpModelerCore, miniaudio, Blood sources.
