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
- Downloads land in `~/Music/NAM Blood/TONE3000/<tone>/`. `.nam` files load as the amp; IR tones load as the cab.

## Signal chain

input gain → noise gate → NAM model → bass/mid/treble EQ → cab IR (−18 dB, as in the NAM plugin) → loudness normalize → output gain → soft limiter. 48 kHz, 128-frame buffers.

## Layout

- `src/` — Blood UI (`main.blood`, `widgets.blood`, `t3k.blood`, `engine.blood`), tests, and `snapshot.blood` (renders the window to PNG: `./build/snapshot out.png [demo|live]`).
- `native/` — engine (`namb_engine.cpp`), TONE3000 client (`t3k_mac.mm`), CLI renderer (`namb_cli.c`).
- `third_party/` — NeuralAmpModelerCore, miniaudio, Blood sources.
