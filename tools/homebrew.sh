#!/bin/sh
# Brings NAM Blood's Homebrew cask up to a published release: Casks/nam-blood.rb in
# LumaryLabsLLC/homebrew-tap, with the release's version and the checksums from its
# SHA256SUMS.txt. One cask for macOS (the app, in Applications) and Linux (the app in
# Homebrew's folder, `namblood` in the PATH and an entry in the app menu).
#
#   sh tools/homebrew.sh 0.1.1           # write it in a clone of the tap and commit
#   sh tools/homebrew.sh 0.1.1 --push    # and push it
#
# tools/release.sh runs it with --push after publishing. HOMEBREW_TAP_DIR=<folder> uses a
# clone you already have. For a local test, NAMB_CASK_URL replaces the download folder and
# NAMB_SUMS_FILE the checksums.
set -eu

cd "$(dirname "$0")/.."
usage="usage: sh tools/homebrew.sh <version> [--push]"
version=${1:?$usage}
version=${version#v}
push=
case "${2:-}" in
  --push) push=1 ;;
  "") ;;
  *) echo "$usage" >&2; exit 2 ;;
esac
REPO=${REPO:-LumaryLabsLLC/namblood}

sums=$(if [ -n "${NAMB_SUMS_FILE:-}" ]; then cat "$NAMB_SUMS_FILE"; else gh release download "v$version" -R "$REPO" -p SHA256SUMS.txt -O -; fi)
sha() { echo "$sums" | awk -v f="$1" '$2 == f || $2 == "*" f { print $1 }'; }
macos=$(sha "NAM-Blood-$version-macOS.dmg")
linux=$(sha "NAM-Blood-$version-Linux-x64.tar.gz")
[ -n "$macos" ] && [ -n "$linux" ] || {
  echo "error: v$version's SHA256SUMS.txt doesn't have the macOS and Linux files" >&2
  exit 1
}
base=${NAMB_CASK_URL:-'https://github.com/LumaryLabsLLC/namblood/releases/download/v#{version}'}

tap=${HOMEBREW_TAP_DIR:-}
if [ -z "$tap" ]; then
  tap=$(mktemp -d)
  gh repo clone LumaryLabsLLC/homebrew-tap "$tap" -- --quiet
fi
mkdir -p "$tap/Casks"
cat > "$tap/Casks/nam-blood.rb" <<EOF
cask "nam-blood" do
  arch arm: "arm64", intel: "x86_64"

  version "$version"
  sha256 arm:          "$macos",
         intel:        "$macos",
         x86_64_linux: "$linux"

  on_macos do
    url "$base/NAM-Blood-#{version}-macOS.dmg"

    depends_on arch: :arm64
    depends_on macos: :sequoia

    app "NAM Blood.app"

    uninstall quit: "org.namblood.app"
  end
  on_linux do
    url "$base/NAM-Blood-#{version}-Linux-x64.tar.gz"

    depends_on arch: :x86_64

    binary "NAM-Blood-#{version}-Linux-x64/namblood"
    artifact "NAM-Blood-#{version}-Linux-x64/nam-blood.desktop",
             target: "~/.local/share/applications/nam-blood.desktop"
    artifact "NAM-Blood-#{version}-Linux-x64/NAMBlood-icon.png",
             target: "~/.local/share/icons/hicolor/512x512/apps/nam-blood.png"

    preflight_steps do
      write_file "NAM-Blood-#{version}-Linux-x64/nam-blood.desktop", <<~DESKTOP
        [Desktop Entry]
        Type=Application
        Name=NAM Blood
        Comment=Neural Amp Modeler with TONE3000 tones
        Exec={{HOMEBREW_PREFIX}}/bin/namblood
        Icon=nam-blood
        Categories=AudioVideo;Audio;Music;
        Terminal=false
      DESKTOP
    end
  end

  name "NAM Blood"
  desc "Amp sim for Neural Amp Modeler captures, with a TONE3000 browser"
  homepage "https://github.com/LumaryLabsLLC/namblood"

  livecheck do
    url :url
    strategy :github_latest
  end

  auto_updates true

  zap trash: [
    "~/.cache/nam-blood",
    "~/.config/nam-blood",
    "~/Library/Application Support/NAM Blood",
    "~/Library/Caches/NAM Blood",
  ]

  caveats <<~EOS
    NAM Blood updates itself (Settings > Updates); brew upgrade works too.
    Your presets and downloads in ~/Music/NAM Blood are kept, even by brew uninstall --zap.
    The CLAP, VST3 and Audio Unit plugins (macOS) are a separate download:
      https://github.com/LumaryLabsLLC/namblood/releases/latest
  EOS
end
EOF
echo "== $tap/Casks/nam-blood.rb: $version"

cd "$tap"
if git ls-files --error-unmatch Casks/nam-blood.rb >/dev/null 2>&1 && git diff --quiet -- Casks/nam-blood.rb; then
  echo "== already at $version"
  exit 0
fi
git add Casks/nam-blood.rb
git commit --quiet -m "nam-blood $version"
if [ -n "$push" ]; then
  git push --quiet origin HEAD
  echo "== pushed: brew upgrade --cask nam-blood gets it"
else
  echo "Push it from $tap: git push origin HEAD"
fi
