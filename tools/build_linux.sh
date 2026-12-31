#!/bin/sh
# Builds NAM Blood for Linux, the app and its VST3 and CLAP plugins, in an Ubuntu 24.04 container
# and packs a portable folder, for the kind of machine it runs on:
#   build/release/NAM-Blood-<version>-Linux-x64.tar.gz     (x86-64)
#   build/release/NAM-Blood-<version>-Linux-arm64.tar.gz   (64-bit ARM, such as a Raspberry Pi 5)
#
# Runs on a Linux machine with Docker and Blood 0.0.25 installed in ~/.blood.
#   sh tools/build_linux.sh [path/to/wgpu-linux-{x86_64,aarch64}-release.zip]
# The wgpu-native v29 zip is needed the first time (it is unpacked into tools/linux/wgpu).
# The plugins need the SDKs in third_party (`make plugin-deps` fetches them).
# JOBS=2 compiles fewer files at once, for a machine with little memory.
# T3K_CLIENT_ID=t3k_pub_... bakes a TONE3000 publishable key in; secret keys are refused.
set -eu
cd "$(dirname "$0")/.."
ROOT=$(pwd)
IMAGE=namblood-linux-build
VERSION=$(sed -n 's/.*version: "\([^"]*\)".*/\1/p' package.blood | head -1)
case "$(uname -m)" in
  x86_64 | amd64) ARCH=x64 WGPU=x86_64 CPU="x86-64" ;;
  aarch64 | arm64) ARCH=arm64 WGPU=aarch64 CPU="64-bit ARM" ;;
  *) echo "no Linux build for $(uname -m)" >&2; exit 1 ;;
esac
NAME="NAM-Blood-$VERSION-Linux-$ARCH"
OUT="build/release/$NAME"
CLIENT_ID=${T3K_CLIENT_ID:-}
case "$CLIENT_ID" in t3k_cs_*) echo "refusing a TONE3000 secret key; use a t3k_pub_ key" >&2; exit 1 ;; esac

if [ ! -f tools/linux/wgpu/lib/libwgpu_native.a ]; then
  [ $# -ge 1 ] || { echo "first run: pass the wgpu-native v29 linux-$WGPU release zip" >&2; exit 1; }
  mkdir -p tools/linux/wgpu
  (cd tools/linux/wgpu && unzip -q -o "$1")
fi

for d in clap/include clap-wrapper/src vst3sdk/pluginterfaces; do
  [ -d "third_party/$d" ] || { echo "third_party/$d is missing: run make plugin-deps first" >&2; exit 1; }
done

docker build -q -t "$IMAGE" tools/linux >/dev/null
# The build runs as you, with your home mounted, so Blood and its package cache come from ~/.blood.
run() {
  docker run --rm --user "$(id -u):$(id -g)" -e HOME="$HOME" -v "$HOME:$HOME" -v "$ROOT:$ROOT" -w "$ROOT" "$IMAGE" \
    sh -c "export PATH=\"$HOME/.blood/bin:\$PATH\"; $1"
}
rm -f build/obj/t3k.o # the client key is compiled into it
run "make -j${JOBS:-\$(nproc)} lib CXX=clang++ CC=clang T3K_CLIENT_ID='$CLIENT_ID'"
run "make -j${JOBS:-\$(nproc)} plugin CXX=clang++ CC=clang T3K_CLIENT_ID='$CLIENT_ID'"
run "blood pkg fetch" # what package.lock names; a new machine has none of it yet
run "blood build namblood.main -o build/namblood"

rm -rf "$OUT" && mkdir -p "$OUT"
cp build/namblood "$OUT/namblood"
cp -R assets/drums "$OUT/drums"
cp -R assets/riffs "$OUT/riffs"
cp icon/NAM-Blood-icon.png "$OUT/NAMBlood-icon.png"
# The plugins: a VST3 bundle, and a folder with the CLAP and its sounds.
mkdir -p "$OUT/plugins/CLAP"
cp -R "build/plugin/plugins/NAM Blood.vst3" "$OUT/plugins/"
cp -R "build/plugin/plugins/CLAP/NAM Blood" "$OUT/plugins/CLAP/"
cat > "$OUT/install.sh" <<'EOF'
#!/bin/sh
# Installs NAM Blood for you (no sudo): ~/.local/share/nam-blood, a launcher in ~/.local/bin,
# a menu entry, and the plugins in ~/.vst3 and ~/.clap. Run it again to update. To uninstall, remove
# ~/.local/share/nam-blood, "~/.vst3/NAM Blood.vst3" and "~/.clap/NAM Blood".
set -eu
here=$(cd "$(dirname "$0")" && pwd -P)
dest="$HOME/.local/share/nam-blood"
# Everything it copies has to be here before anything is removed.
for f in namblood drums riffs NAMBlood-icon.png "plugins/NAM Blood.vst3" "plugins/CLAP/NAM Blood"; do
  if [ ! -e "$here/$f" ]; then
    echo "\"$f\" is missing beside install.sh, so nothing was changed. Unpack the download again and run install.sh from there." >&2
    exit 1
  fi
done
mkdir -p "$dest" "$HOME/.local/bin" "$HOME/.local/share/applications" "$HOME/.local/share/icons/hicolor/512x512/apps"
# An app that updated itself has this script in its own folder: run from there, the app is in place.
if [ "$here" != "$(cd "$dest" && pwd -P)" ]; then
  rm -rf "$dest/drums" "$dest/riffs"
  rm -f "$dest/namblood" # (one that is running cannot be written over)
  cp -R "$here/namblood" "$here/drums" "$here/riffs" "$here/NAMBlood-icon.png" "$dest/"
fi
ln -sf "$dest/namblood" "$HOME/.local/bin/namblood"
cp "$here/NAMBlood-icon.png" "$HOME/.local/share/icons/hicolor/512x512/apps/nam-blood.png"
cat > "$HOME/.local/share/applications/nam-blood.desktop" <<DESK
[Desktop Entry]
Type=Application
Name=NAM Blood
Comment=Neural Amp Modeler with TONE3000 tones
Exec=$dest/namblood
Icon=nam-blood
Categories=AudioVideo;Audio;Music;
Terminal=false
DESK
# The plugins, where DAWs look. What an older version left goes first; one that is loaded in a DAW
# keeps working until it is closed.
mkdir -p "$HOME/.vst3" "$HOME/.clap"
rm -rf "$HOME/.vst3/NAM Blood.vst3" "$HOME/.clap/NAM Blood" "$HOME/.clap/NAM Blood.clap"
cp -R "$here/plugins/NAM Blood.vst3" "$HOME/.vst3/"
cp -R "$here/plugins/CLAP/NAM Blood" "$HOME/.clap/"
echo "Installed. Open NAM Blood from your app menu, or run: namblood"
echo "In your DAW, rescan the plugins: NAM Blood (effect) and NAM Blood Synth (instrument), VST3 and CLAP."
EOF
chmod +x "$OUT/install.sh" "$OUT/namblood"
cat > "$OUT/README.txt" <<EOF
NAM Blood $VERSION for Linux ($CPU)

Run ./namblood from this folder, or ./install.sh to add it to your app menu.
Needs Vulkan graphics (Mesa or your GPU driver), PipeWire, PulseAudio or ALSA for sound,
and zenity or kdialog for file dialogs.

For your DAW, install.sh also puts two plugins in ~/.vst3 and ~/.clap: NAM Blood (an effect) and
NAM Blood Synth (an instrument). By hand: copy "plugins/NAM Blood.vst3" to ~/.vst3 and
"plugins/CLAP/NAM Blood" to ~/.clap. Their windows open this app as the editor.

Built on Ubuntu 24.04: runs there and on newer systems.
EOF
tar -C build/release -czf "build/release/$NAME.tar.gz" "$NAME"
echo "built build/release/$NAME.tar.gz"
