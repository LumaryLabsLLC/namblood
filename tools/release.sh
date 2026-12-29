#!/bin/sh
# Builds a NAM Blood release for macOS (Apple silicon) and publishes it on GitHub, with the
# Linux and Windows packages when they are in build/cross/.
#
#   sh tools/release.sh            build, sign, notarize, then publish vX.Y.Z
#   DRY_RUN=1 sh tools/release.sh  everything but publishing (files in build/release)
#
# The version is CFBundleShortVersionString in assets/Info.plist (keep plugin/CMakeLists.txt,
# plugin/nam_blood_clap.cpp and package.blood in step). Release notes come from
# docs/releases/vX.Y.Z.md.
#
# Needs:
#   - a "Developer ID Application" identity in the Keychain (or SIGN_ID="Developer ID ...");
#   - a notarytool Keychain profile, NOTARY_PROFILE (default "lumary"), saved once with
#       xcrun notarytool store-credentials <name> --apple-id <id> --team-id <team> --password <app password>
#   - gh, signed in, with push access to the repository.
# Optional: T3K_CLIENT_ID=t3k_pub_... bakes in a TONE3000 publishable key (never a t3k_cs_ key).
# Linux and Windows builds are made on those systems (tools/build_linux.sh, tools/build_windows.ps1);
# put their NAM-Blood-X.Y.Z-Linux-x64.tar.gz and NAM-Blood-X.Y.Z-Windows-x64.zip in build/cross/
# and they are checked, summed and published with the macOS files.
set -eu
cd "$(dirname "$0")/.."

VERSION=$(plutil -extract CFBundleShortVersionString raw assets/Info.plist)
TAG="v$VERSION"
REPO=${REPO:-LumaryLabsLLC/namblood}
NOTARY_PROFILE=${NOTARY_PROFILE:-lumary}
SIGN_ID=${SIGN_ID:-$(security find-identity -v -p codesigning | awk -F'"' '/Developer ID Application/ {print $2; exit}')}
NOTES="docs/releases/$TAG.md"
OUT=build/release
APP="build/NAM Blood.app"
PLUG=build/plugin/plugins
DMG="$OUT/NAM-Blood-$VERSION-macOS.dmg"
PLUGZIP="$OUT/NAM-Blood-Plugins-$VERSION-macOS.zip"

say() { printf '\n== %s\n' "$*"; }
fail() { printf 'release: %s\n' "$*" >&2; exit 1; }

[ -n "$SIGN_ID" ] || fail "no Developer ID Application identity in the Keychain"
[ -f "$NOTES" ] || fail "write the release notes first: $NOTES"
case "${T3K_CLIENT_ID:-}" in t3k_cs_*) fail "T3K_CLIENT_ID is a secret key; use a publishable t3k_pub_ key" ;; esac
if [ -z "${DRY_RUN:-}" ]; then
  [ -z "$(git status --porcelain)" ] || fail "commit your changes first"
  gh release view "$TAG" -R "$REPO" >/dev/null 2>&1 && fail "$TAG is already released"
fi
xcrun notarytool history --keychain-profile "$NOTARY_PROFILE" >/dev/null 2>&1 ||
  fail "no notarytool profile \"$NOTARY_PROFILE\" (set NOTARY_PROFILE, or store credentials)"

say "Building $TAG, signed as: $SIGN_ID"
export PATH="$HOME/.blood/bin:$PATH"
# The key is compiled into the TONE3000 client: rebuild it so the value in force is the one used.
rm -f build/obj/t3k.o
blood test >/dev/null || fail "the tests failed (run blood test)"
make app plugin SIGN_ID="$SIGN_ID" SIGN_FLAGS="--options runtime --timestamp" T3K_CLIENT_ID="${T3K_CLIENT_ID:-}"
codesign --verify --strict --deep "$APP"
for p in "NAM Blood.clap" "NAM Blood.vst3" "NAM Blood.component"; do codesign --verify --strict --deep "$PLUG/$p"; done

notarize() {
  say "Notarizing $(basename "$1")"
  xcrun notarytool submit "$1" --keychain-profile "$NOTARY_PROFILE" --wait --output-format json >"$OUT/notary.json" || true
  status=$(plutil -extract status raw "$OUT/notary.json" 2>/dev/null || echo unknown)
  if [ "$status" != "Accepted" ]; then
    id=$(plutil -extract id raw "$OUT/notary.json" 2>/dev/null || true)
    [ -n "$id" ] && xcrun notarytool log "$id" --keychain-profile "$NOTARY_PROFILE" >&2 || true
    fail "notarization of $1: $status"
  fi
}

rm -rf "$OUT"
mkdir -p "$OUT"

# The app: notarize it, staple it, then put it in a disk image (also notarized and stapled).
ditto -c -k --keepParent "$APP" "$OUT/app.zip"
notarize "$OUT/app.zip"
xcrun stapler staple "$APP"
rm "$OUT/app.zip"
say "Making the disk image"
STAGE="$OUT/dmg"
mkdir -p "$STAGE"
ditto "$APP" "$STAGE/NAM Blood.app"
ln -s /Applications "$STAGE/Applications"
hdiutil create -volname "NAM Blood $VERSION" -srcfolder "$STAGE" -fs HFS+ -format UDZO -ov "$DMG" >/dev/null
rm -rf "$STAGE"
codesign --force --timestamp --sign "$SIGN_ID" "$DMG"
notarize "$DMG"
xcrun stapler staple "$DMG"

# The plugins: notarize them together, staple each, then zip them with a note on where they go.
ditto -c -k --keepParent "$PLUG" "$OUT/plugins.zip"
notarize "$OUT/plugins.zip"
rm "$OUT/plugins.zip"
PSTAGE="$OUT/NAM Blood Plugins $VERSION"
mkdir -p "$PSTAGE"
for p in "NAM Blood.clap" "NAM Blood.vst3" "NAM Blood.component"; do
  xcrun stapler staple "$PLUG/$p"
  ditto "$PLUG/$p" "$PSTAGE/$p"
done
cat >"$PSTAGE/Install.txt" <<TXT
NAM Blood $VERSION plugins (macOS, Apple silicon)

Copy the one your DAW uses (or all three):

  NAM Blood.clap       ->  ~/Library/Audio/Plug-Ins/CLAP/
  NAM Blood.vst3       ->  ~/Library/Audio/Plug-Ins/VST3/
  NAM Blood.component  ->  ~/Library/Audio/Plug-Ins/Components/   (Audio Unit: Logic, GarageBand)

Then restart your DAW, or rescan its plugins.
TXT
(cd "$OUT" && ditto -c -k --keepParent "$(basename "$PSTAGE")" "$(basename "$PLUGZIP")")
rm -rf "$PSTAGE" "$OUT/notary.json"

say "Checking what Gatekeeper sees"
spctl --assess --type open --context context:primary-signature -v "$DMG"
spctl --assess --type execute -v "$APP"

# The Linux and Windows packages, when they were built for this version.
CROSS=""
for f in "build/cross/NAM-Blood-$VERSION-Linux-x64.tar.gz" "build/cross/NAM-Blood-$VERSION-Windows-x64.zip"; do
  if [ -f "$f" ]; then
    cp "$f" "$OUT/"
    CROSS="$CROSS $OUT/$(basename "$f")"
  else
    echo "note: $f not found, so this release has no build for it" >&2
  fi
done
(cd "$OUT" && shasum -a 256 "$(basename "$DMG")" "$(basename "$PLUGZIP")" $(for f in $CROSS; do basename "$f"; done) >SHA256SUMS.txt)
ls -lh "$OUT"

if [ -n "${DRY_RUN:-}" ]; then
  say "Dry run: built $TAG in $OUT, not published"
  exit 0
fi

say "Publishing $TAG on $REPO"
git tag -a "$TAG" -m "NAM Blood $VERSION"
git push origin "$TAG"
gh release create "$TAG" -R "$REPO" --title "NAM Blood $VERSION" --notes-file "$NOTES" \
  "$DMG" "$PLUGZIP" $CROSS "$OUT/SHA256SUMS.txt"
say "Released: https://github.com/$REPO/releases/tag/$TAG"
