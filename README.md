<p align="center">
  <img src="icon/NAM-Blood-icon.png" alt="NAM Blood icon" width="128" height="128">
</p>

<h1 align="center">NAM Blood</h1>

A macOS amp sim that runs [Neural Amp Modeler](https://github.com/sdatkinson/NeuralAmpModelerCore) captures, with a built-in browser for [TONE3000](https://www.tone3000.com) uploads. The UI is written in [Blood](https://blood-lang.org); the audio engine is C++ (NAM Core + miniaudio).

![A bass rig on the grid: pedal, amp and cab on row 1, a plate reverb split off to row 2, the amp's knobs open below, and the master strip along the bottom](docs/images/demo.png)

| Pick a tone from TONE3000 | Split and merge rows |
| --- | --- |
| ![The search window over the grid, with results for "marshall" filtered to amp + cab](docs/images/picker.png) | ![The split point selected, sending lows to row 1 and highs to row 2 at 500 Hz](docs/images/split.png) |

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
- New, Liked, Saved, Mine, downloads and **Browse tone3000.com** (in the search window) need you to sign in, which needs a TONE3000 **publishable key** (`t3k_pub_…`, from TONE3000 → Settings → API keys). Paste it in Settings (stored in your Keychain), set `T3K_CLIENT_ID` in the environment, or bake it in with `make T3K_CLIENT_ID=t3k_pub_…`. Never use a `t3k_cs_` secret key.
- Sign-in uses OAuth with PKCE in your browser and a loopback redirect to `127.0.0.1`.
- Tone photos show in the search window and on the chain blocks made from them (also after a preset is reopened). They are downloaded in the background and cached in `~/Library/Caches/NAM Blood/images/`.
- NAM Blood talks to tone3000.com directly. It does not use the TONE3000 app or read any of its files.
- Downloads land in `~/Music/NAM Blood/TONE3000/<tone>/` and go into the chain as a new block (**Add**) or in place of the selected one (**Swap**).

## Signal chain

The chain is a grid of up to 4 rows × 8 slots. It starts with rows 1–2; **Add rows 3–4** under the grid opens a second path when you need one:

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
- **Branches:** put a block on row 2 (or row 4) and that row splits off its main row and joins it again. Drag the **S** (split) and **J** (join) markers along the row to move where. Blocks on a branch row outside that range are not connected and are drawn dimmed.
  - Click **S** to choose how the signal divides: **Balance** (both rows full, or leaning to one) or **Crossover** (lows on one row, highs on the other, 40 Hz–8 kHz, Linkwitz-Riley 24 dB/oct; **Swap bands** reverses them).
  - Click **J** for each row's level and pan where they mix, and **Invert** to flip the branch's phase.
- **Path B** (rows 3–4) runs **after path A** (series), or **from the input** beside path A, mixed at the output (parallel).
- **Stereo:** each row has a **Level** and **Pan**. A branch's two rows are panned where they join, so path A becomes stereo; blocks after that point run in stereo (each block loads a second instance of its model for the right channel). A stereo IR also makes the signal stereo.
- **Editing:** click an empty slot and a search opens over the window: type, filter by gear type, and click a tone (or its **Add**) to put it in that slot. A tone with several files asks which one; **Open a file…** loads a `.nam` or `.wav` from disk; Esc closes. **+ Add block** (⌘K) does the same for the slot after the selected block, and a block's **Replace…** searches for a capture to swap in. Drag a block to any slot in any row: it lifts and follows to the slot under the pointer, and a block it would swap with moves into its place. **B** turns the selected block on or off; **Backspace** removes it.
- **Master strip** (along the bottom): input level and noise gate, the output EQ (bass, middle, treble, with an on/off switch), output volume, **Bypass all**, and the IN/OUT level meters.
- The window has one size (1280 × 900 at 100%), big enough for the grid, the block editor and the master strip. **⌘+ / ⌘− / ⌘0** (or the − 100% + control in the top bar, or Settings → Interface) zoom the whole interface from 80% to 200%; the window grows with it, up to the size of the screen.
- **Typing values:** click the number under any knob, type a value and press Return (Esc cancels). Units are optional: `-6`, `-6 dB`, `2.5k`, `80%`, `L30` / `R30` / `C` for pan, `off` for the gate and the cuts.
- **Presets** are in the chain's header: pick one from the menu, **Save…** or **Open…**. An **Edited** dot shows a preset changed since it was loaded or saved. Audio devices are in Settings (⌘,).
- **Undo:** ⌘Z undoes and ⇧⌘Z redoes any change to the rig (up to 50 steps), also from the arrows in the chain's header.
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


## In your DAW (VST3, AU, CLAP)

NAM Blood also runs as a plugin. The plugin plays the rig inside the DAW; the full editor is the NAM Blood app, linked to that plugin instance.

```sh
make plugin-install   # builds NAM Blood.vst3, .component and .clap into ~/Library/Audio/Plug-Ins
```

The first build fetches the plugin SDKs (`make plugin-deps`: CLAP, clap-wrapper, the VST3 SDK and Apple's AudioUnitSDK) and needs CMake. Restart the DAW or rescan plugins, then add **NAM Blood** to a guitar track (it is an audio effect; the guitar goes in on the first input channel).

- **Open editor** in the plugin's window opens NAM Blood linked to that instance (one editor per instance, beside the standalone app). The top bar says which DAW it plays in; there is no audio device to pick. Everything you change plays in the DAW at once, and the editor closes when the plugin is removed.
- The rig is saved in the DAW project.
- **Automation:** Input, Gate, EQ, Bass, Middle, Treble, Volume and Bypass. Moving them in the DAW moves the knobs in the editor.
- Captures run at 48 kHz, the rate they are made at. At other project rates the plugin converts and reports the small added latency (75 frames at 44.1 kHz) so the DAW compensates.
- Checks: `make plugin-test CAPTURE=/path/to/capture.nam` (a test host plays a capture through the built plugin), `make link-test CAPTURE=...` (editor and plugin ends of the link), `auval -v aufx NmBd NmBl`, and Steinberg's VST3 validator.

## Presets

- **Save…** writes a `.nbpreset` (JSON: global settings plus each block's file and settings).
- **Open…** reads a `.nbpreset` or a TONE3000 plugin `.t3kpreset`. The models inside a `.t3kpreset` are unpacked to `~/Music/NAM Blood/Imported/<preset>/`. Presets you save go to `~/Music/NAM Blood/Presets/` and are listed in the Presets panel. NAM Blood does not need the TONE3000 app.
- From a `.t3kpreset` NAM Blood takes the chain (blocks, gains, mix, normalize), EQ, gate and levels. A branched (dual) chain goes on rows 1 and 2 with its split, join and left/right pans. It leaves out per-block 6-band EQ, pitch, spread and align, which it does not have.

## Layout

- `src/` — Blood UI (`main.blood`, `widgets.blood`, `t3k.blood`, `engine.blood`), tests, and `snapshot.blood` (renders the window to PNG: `./build/snapshot out.png [demo|live]`).
- `native/` — engine (`namb_engine.cpp`), TONE3000 client (`t3k_mac.mm`), CLI renderer (`namb_cli.c`: `namb_cli IN.wav OUT.wav BLOCK...`, `--preset`, `--presets`, `--devices`).
- `third_party/` — NeuralAmpModelerCore, miniaudio, Blood sources.
