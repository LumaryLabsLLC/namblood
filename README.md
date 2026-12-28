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

- **Hot** (trending) works without an account, and so do its gear chips: All, Amp + Cab, Amp Head, Cabinet, Pedal, Outboard, Spaces, Experimental.
- The search box searches the whole TONE3000 catalog on Hot (best match) and New (newest first), and searches by title on Liked, Saved and Mine. Results update when you stop typing; the gear chips narrow every list. Search needs you to sign in.
- New, Liked, Saved, Mine, downloads and **Browse the full catalog** need you to sign in, which needs a TONE3000 **publishable key** (`t3k_pub_…`, from TONE3000 → Settings → API keys). Paste it in the sidebar (stored in your Keychain), set `T3K_CLIENT_ID` in the environment, or bake it in with `make T3K_CLIENT_ID=t3k_pub_…`. Never use a `t3k_cs_` secret key.
- Sign-in uses OAuth with PKCE in your browser and a loopback redirect to `127.0.0.1`.
- Tone photos show in the list, on the tone page, and on the chain blocks made from them (also after a preset is reopened). They are downloaded in the background and cached in `~/Library/Caches/NAM Blood/images/`.
- NAM Blood talks to tone3000.com directly. It does not use the TONE3000 app or read any of its files.
- Downloads land in `~/Music/NAM Blood/TONE3000/<tone>/` and go into the chain as a new block (**Add**) or in place of the selected one (**Swap**).

## Signal chain

The chain is a grid of 4 rows × 8 slots:

```
        ┌──────────── path A ────────────┐
IN ──── row 1: [ ][ ][ ][ ][ ][ ][ ][ ] ──── OUT (or on to path B)
              └─ row 2: [ ][ ][ ][ ] ─┘      a branch: split → join
        ┌──────────── path B ────────────┐
A / IN ─ row 3: [ ][ ][ ][ ][ ][ ][ ][ ] ──── OUT
              └─ row 4: [ ][ ][ ][ ] ─┘
then: EQ → output gain → limiter
```

- Each block is a NAM capture (`.nam`) or an impulse response (`.wav`), in any slot.
- **Branches:** put a block on row 2 (or row 4) and that row splits off its main row and joins it again. Set where with **Split** and **Join** under the grid. Blocks on a branch row outside that range are not connected and are drawn dimmed.
- **Path B** (rows 3–4) runs **after path A** (series), or **from the input** beside path A, mixed at the output (parallel).
- **Stereo:** each row has a **Level** and **Pan**. A branch's two rows are panned where they join, so path A becomes stereo; blocks after that point run in stereo (each block loads a second instance of its model for the right channel). A stereo IR also makes the signal stereo.
- **Editing:** click an empty slot to pick it, then **Add** a TONE3000 capture (or click it again to open a file). With a block selected, Add puts the new block in the next slot. Drag a block to any slot in any row: it lifts and follows to the slot under the pointer, and a block it would swap with moves into its place. **B** turns the selected block on or off; **Backspace** removes it.
- **IN and OUT:** click the IN jack for input gain and the noise gate, and the OUT jack for the EQ, output level and bypass. Level meters sit in the top bar while audio runs.
- **Presets** are in the chain's header: pick one from the menu, **Save…** or **Open…**. Audio devices are in Settings (⌘,).
- Each block has on/off, input and output gain (±24 dB), wet mix, and (for captures) loudness normalize to −18 dB. Output gain applies after the wet/dry blend.
- Each block shows the controls that suit what it is. They are real DSP on the block's processed signal, not knobs inside the capture (a NAM capture is a fixed snapshot of the gear):
  - **Amp** (amp head, amp + cab): Gain, Bass, Middle, Treble, Presence, Volume.
  - **Pedal**: Drive, Tone, Level, Blend.
  - **Cabinet** IR: Low cut, High cut, Level, Mix.
  - **Reverb / space** IR (a TONE3000 "space" tone, or an IR longer than 1 s): Mix, Pre-delay (0–250 ms), Low cut, High cut, Level.
  - **Outboard / experimental**: Input, Low cut, High cut, Mix, Output.
- IRs are scaled to unit energy; a cab-length IR (≤ 1 s, or a TONE3000 "cab" tone) gets a further −18 dB.
- The gate listens to the clean input and applies after the last capture on each signal path, where amp hiss appears. Bass/mid/treble use the TONE3000 plugin's voicing.
- 48 kHz, 128-frame buffers. Blocks are swapped without the audio thread allocating or locking.


## Presets

- **Save…** writes a `.nbpreset` (JSON: global settings plus each block's file and settings).
- **Open…** reads a `.nbpreset` or a TONE3000 plugin `.t3kpreset`. The models inside a `.t3kpreset` are unpacked to `~/Music/NAM Blood/Imported/<preset>/`. Presets you save go to `~/Music/NAM Blood/Presets/` and are listed in the Presets panel. NAM Blood does not need the TONE3000 app.
- From a `.t3kpreset` NAM Blood takes the chain (blocks, gains, mix, normalize), EQ, gate and levels. A branched (dual) chain goes on rows 1 and 2 with its split, join and left/right pans. It leaves out per-block 6-band EQ, pitch, spread and align, which it does not have.

## Layout

- `src/` — Blood UI (`main.blood`, `widgets.blood`, `t3k.blood`, `engine.blood`), tests, and `snapshot.blood` (renders the window to PNG: `./build/snapshot out.png [demo|live]`).
- `native/` — engine (`namb_engine.cpp`), TONE3000 client (`t3k_mac.mm`), CLI renderer (`namb_cli.c`: `namb_cli IN.wav OUT.wav BLOCK...`, `--preset`, `--presets`, `--devices`).
- `third_party/` — NeuralAmpModelerCore, miniaudio, Blood sources.
