#!/bin/sh
# Builds NAM Blood for Linux in an Ubuntu 24.04 container and packs a portable folder, for the
# kind of machine it runs on:
#   build/release/NAM-Blood-<version>-Linux-x64.tar.gz     (x86-64)
#   build/release/NAM-Blood-<version>-Linux-arm64.tar.gz   (64-bit ARM, such as a Raspberry Pi 5)
#
# Runs on a Linux machine with Docker and Blood 0.0.25 installed in ~/.blood.
#   sh tools/build_linux.sh [path/to/wgpu-linux-{x86_64,aarch64}-release.zip]
# The wgpu-native v29 zip is needed the first time (it is unpacked into tools/linux/wgpu).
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

docker build -q -t "$IMAGE" tools/linux >/dev/null
# The build runs as you, with your home mounted, so Blood and its package cache come from ~/.blood.
run() {
  docker run --rm --user "$(id -u):$(id -g)" -e HOME="$HOME" -v "$HOME:$HOME" -v "$ROOT:$ROOT" -w "$ROOT" "$IMAGE" \
    sh -c "export PATH=\"$HOME/.blood/bin:\$PATH\"; $1"
}
rm -f build/obj/t3k.o # the client key is compiled into it
run "make -j${JOBS:-\$(nproc)} lib CXX=clang++ CC=clang T3K_CLIENT_ID='$CLIENT_ID'"
run "blood pkg fetch" # what package.lock names; a new machine has none of it yet
run "blood build namblood.main -o build/namblood"

rm -rf "$OUT" && mkdir -p "$OUT"
cp build/namblood "$OUT/namblood"
cp -R assets/drums "$OUT/drums"
cp -R assets/riffs "$OUT/riffs"
cp icon/NAM-Blood-icon.png "$OUT/NAMBlood-icon.png"
cat > "$OUT/install.sh" <<'EOF'
#!/bin/sh
# Installs NAM Blood for you (no sudo): ~/.local/share/nam-blood, a launcher in ~/.local/bin,
# and a menu entry. Run it again to update; remove ~/.local/share/nam-blood to uninstall.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
dest="$HOME/.local/share/nam-blood"
mkdir -p "$dest" "$HOME/.local/bin" "$HOME/.local/share/applications" "$HOME/.local/share/icons/hicolor/512x512/apps"
rm -rf "$dest/drums" "$dest/riffs"
cp -R "$here/namblood" "$here/drums" "$here/riffs" "$here/NAMBlood-icon.png" "$dest/"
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
echo "Installed. Open NAM Blood from your app menu, or run: namblood"
EOF
chmod +x "$OUT/install.sh" "$OUT/namblood"
cat > "$OUT/README.txt" <<EOF
NAM Blood $VERSION for Linux ($CPU)

Run ./namblood from this folder, or ./install.sh to add it to your app menu.
Needs Vulkan graphics (Mesa or your GPU driver), PipeWire, PulseAudio or ALSA for sound,
and zenity or kdialog for file dialogs. Built on Ubuntu 24.04: runs there and on newer systems.
EOF
tar -C build/release -czf "build/release/$NAME.tar.gz" "$NAME"
echo "built build/release/$NAME.tar.gz"
