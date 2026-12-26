#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
[[ $(uname -s) == Darwin ]] || { echo 'macOS required; from Windows use the included GitHub Actions workflow.'; exit 1; }
ARCH=$(uname -m); [[ $ARCH == arm64 || $ARCH == x86_64 ]] || exit 1
if [[ $(sysctl -in sysctl.proc_translated 2>/dev/null || true) == 1 ]]; then echo 'Run Terminal natively, not via Rosetta.'; exit 1; fi
VERSION=0.6.10
for t in cmake git python3 curl shasum unzip gzip lipo; do command -v "$t" >/dev/null || { echo "Developer dependency missing: $t"; exit 1; }; done
xcode-select -p >/dev/null
BUILD="$PWD/build-mac-$ARCH"; DIST="$PWD/dist"; ROOT="$BUILD/pkgroot"; mkdir -p "$BUILD" "$DIST"
rm -rf "$ROOT"; mkdir -p "$ROOT/Library/Audio/Plug-Ins/VST3" "$ROOT/Library/Audio/Plug-Ins/Components" "$ROOT/Applications"
ENGINES="$ROOT/Library/Application Support/PALM Sampling Engine/Engines/$ARCH"; mkdir -p "$ENGINES/video" "$ENGINES/ai"
# Use fixed, prebuilt runtime assets for both architectures; never compile Homebrew formulas.
# SHA-256 values published in the upstream GitHub release asset lists.
TOOLS="$BUILD/palm-runtime-downloads"; mkdir -p "$TOOLS"
fetch_checked() {
 local url="$1" expected="$2" output="$3" actual
 if [[ -f "$output" ]]; then
   actual=$(shasum -a 256 "$output" | awk '{print $1}')
   if [[ "$actual" == "$expected" ]]; then return 0; fi
 fi
 echo "Downloading $(basename "$output")"
 curl -fL --retry 3 --connect-timeout 20 --max-time 300 "$url" -o "$output.part"
 actual=$(shasum -a 256 "$output.part" | awk '{print $1}')
 if [[ "$actual" != "$expected" ]]; then
   rm -f "$output.part"; echo "SHA-256 mismatch: $url" >&2; return 1
 fi
 mv -f "$output.part" "$output"
}
FFBASE=https://github.com/eugeneware/ffmpeg-static/releases/download/b6.1.1
DENOBASE=https://github.com/denoland/deno/releases/download/v2.9.8
if [[ "$ARCH" == arm64 ]]; then
 FFARCH=arm64; DENOARCH=aarch64
 FFSHA=8923876afa8db5585022d7860ec7e589af192f441c56793971276d450ed3bbfa
 FPSHA=d986a8ec7b030899fe66a8a288ed809a3543338705a3ce178cfb85869c5d80be
 DENOSHA=9f0bf660393da2eaff044cdc7444cb08c73f235849b61d224d825a194ce7c98e
 LICSHA=cb48bf09a11f5fb576cddb0431c8f5ed0a60157a9ec942adffc13907cbe083f2
 READMESHA=05ba4b92c96605434b1aaae3eedf5a2c280c9607bf78ffca9a5b536d9af2dc6a
else
 FFARCH=x64; DENOARCH=x86_64
 FFSHA=929b375c1182d956c51f7ac25e0b2b0411fb01f6f407aa15c9758efeb4242106
 FPSHA=d4da574d6e2e197bd259b47d69cf262df9e312af24ad960444f6d806d3d4c186
 DENOSHA=4b2f5edd2639b7470f034238b321d7002d8dfb4726d8558f52c17afac370eb2c
 LICSHA=2e1d16c72fd74e12063776371da757322f8b77589386532f4fd8634bde7de1af
 READMESHA=e88a0325f8e5b75210355e37341824f074d3cd82def2125be54c914b62848a36
fi
fetch_checked "$FFBASE/ffmpeg-darwin-$FFARCH.gz" "$FFSHA" "$TOOLS/ffmpeg.gz"
fetch_checked "$FFBASE/ffprobe-darwin-$FFARCH.gz" "$FPSHA" "$TOOLS/ffprobe.gz"
fetch_checked "$DENOBASE/deno-$DENOARCH-apple-darwin.zip" "$DENOSHA" "$TOOLS/deno.zip"
fetch_checked "$FFBASE/darwin-$FFARCH.LICENSE" "$LICSHA" "$TOOLS/FFmpeg-LICENSE.txt"
fetch_checked "$FFBASE/darwin-$FFARCH.README" "$READMESHA" "$TOOLS/FFmpeg-README.txt"
for tool in ffmpeg ffprobe; do gzip -dc "$TOOLS/$tool.gz" > "$TOOLS/$tool"; done
unzip -oq "$TOOLS/deno.zip" deno -d "$TOOLS"
chmod 755 "$TOOLS/ffmpeg" "$TOOLS/ffprobe" "$TOOLS/deno"
for tool in ffmpeg ffprobe deno; do lipo "$TOOLS/$tool" -verify_arch "$ARCH"; done
# Validate encoder and binaries before the expensive JUCE build.
"$TOOLS/ffmpeg" -version
"$TOOLS/ffprobe" -version
"$TOOLS/deno" --version
"$TOOLS/ffmpeg" -hide_banner -encoders 2>/dev/null | grep -F 'libx264' >/dev/null
cp "$TOOLS/FFmpeg-LICENSE.txt" "$TOOLS/FFmpeg-README.txt" "$ENGINES/video/"
ORTVER=1.22.0; ORTNAME="onnxruntime-osx-universal2-$ORTVER"; ORT="$BUILD/$ORTNAME"
if [[ ! -f "$ORT/include/onnxruntime_cxx_api.h" ]]; then
 curl -fL --retry 3 "https://github.com/microsoft/onnxruntime/releases/download/v$ORTVER/$ORTNAME.tgz" -o "$BUILD/ort.tgz"
 tar -xzf "$BUILD/ort.tgz" -C "$BUILD"
fi
# Use a single native architecture for each setup. Floor = macOS 13.3 (onnxruntime 1.22 minimum; ffmpeg/deno/yt-dlp need 12 or less).
TARGET="${PALM_MACOS_TARGET:-13.3}"
cmake -S . -B "$BUILD/plugin" -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="$ARCH" -DCMAKE_OSX_DEPLOYMENT_TARGET="$TARGET" -DBA_BUILD_PLUGIN=ON
cmake --build "$BUILD/plugin" --config Release --parallel 3
ctest --test-dir "$BUILD/plugin" -C Release --output-on-failure
cmake -S native -B "$BUILD/native" -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="$ARCH" -DCMAKE_OSX_DEPLOYMENT_TARGET="$TARGET" -DORT_ROOT="$ORT"
cmake --build "$BUILD/native" --config Release --parallel 3
"$BUILD/native/ba_stem_dsp_test"; "$BUILD/native/palm_wav_test"
PALM_EXTRA_LIB_DIR="$ORT/lib" python3 scripts/bundle_macho.py "$ENGINES/ai" "ba_stems_native=$BUILD/native/ba_stems_native"
python3 scripts/bundle_macho.py "$ENGINES/video" "ffmpeg=$TOOLS/ffmpeg" "ffprobe=$TOOLS/ffprobe" "deno=$TOOLS/deno"
# Official standalone yt-dlp, checksum published with its release.
YT="https://github.com/yt-dlp/yt-dlp/releases/latest/download"
curl -fL --retry 3 "$YT/yt-dlp_macos" -o "$ENGINES/video/yt-dlp"
curl -fL --retry 3 "$YT/SHA2-256SUMS" -o "$BUILD/yt-sha.txt"
EXPECTED=$(awk '$2=="yt-dlp_macos" || $2=="*yt-dlp_macos" {print $1; exit}' "$BUILD/yt-sha.txt")
[[ ${#EXPECTED} == 64 ]]; [[ $(shasum -a 256 "$ENGINES/video/yt-dlp" | awk '{print $1}') == "$EXPECTED" ]]
chmod 755 "$ENGINES/video/yt-dlp"
# Confirm copied tools resolve with the staged paths, not a developer PATH.
/usr/bin/env -i PATH=/usr/bin:/bin HOME="$HOME" "$ENGINES/video/ffmpeg" -version
/usr/bin/env -i PATH=/usr/bin:/bin HOME="$HOME" "$ENGINES/video/ffprobe" -version
/usr/bin/env -i PATH=/usr/bin:/bin HOME="$HOME" "$ENGINES/video/deno" --version
/usr/bin/env -i PATH=/usr/bin:/bin HOME="$HOME" "$ENGINES/video/yt-dlp" --version
"$ENGINES/video/ffmpeg" -hide_banner -encoders 2>/dev/null | grep -F 'libx264' >/dev/null
# Validate portable library references and native architecture.
for f in "$ENGINES/ai/ba_stems_native" "$ENGINES/video/ffmpeg" "$ENGINES/video/deno"; do lipo "$f" -verify_arch "$ARCH"; done
VST=$(find "$BUILD/plugin/BASample_artefacts" -type d -name '*.vst3' -print -quit); AU=$(find "$BUILD/plugin/BASample_artefacts" -type d -name '*.component' -print -quit)
APP=$(find "$BUILD/plugin/BASample_artefacts" -type d -name '*.app' -print -quit)
[[ -n $VST && -n $AU && -n $APP ]]; ditto "$APP" "$ROOT/Applications/PALM SAMPLING ENGINE.app"; ditto "$VST" "$ROOT/Library/Audio/Plug-Ins/VST3/PALM SAMPLING ENGINE.vst3"; ditto "$AU" "$ROOT/Library/Audio/Plug-Ins/Components/PALM SAMPLING ENGINE.component"
APP_ID="${PALM_APP_SIGN_ID:--}"; SIGN=(--force --sign "$APP_ID"); if [[ $APP_ID != - ]]; then SIGN+=(--timestamp --options runtime); fi
# Sign nested executable files individually before the bundles, preserving yt-dlp's original signature unless needed.
for f in "$ENGINES/ai/"* "$ENGINES/video/"*; do
 if [[ -f $f ]] && file "$f" | grep -q 'Mach-O'; then
   if [[ $(basename "$f") == yt-dlp && $APP_ID == - ]] && codesign --verify "$f" 2>/dev/null; then continue; fi
   codesign "${SIGN[@]}" "$f"
 fi
done
for f in "$ROOT/Library/Audio/Plug-Ins/VST3/"*.vst3 "$ROOT/Library/Audio/Plug-Ins/Components/"*.component "$ROOT/Applications/"*.app; do codesign "${SIGN[@]}" "$f"; codesign --verify --deep --strict "$f"; done
cp THIRD-PARTY-MAC.txt "$ENGINES/"; for f in LICENSE ThirdPartyNotices.txt Privacy.md; do if [[ -f "$ORT/$f" ]]; then cp "$ORT/$f" "$ENGINES/ai/"; fi; done
# Keep the package root restricted to plugin bundles and shared runtime; never install into a user project/cache.
find "$ROOT" -type d -exec chmod 755 {} +
PKG="$DIST/PALM-Sampling-Engine-$VERSION-macOS-$ARCH.pkg"
mkdir -p "$BUILD/pkg-scripts"
# preinstall: readable error dialog instead of a silent "installation failed".
cat > "$BUILD/preinstall.tmpl" <<'EOF'
#!/bin/bash
fail() {
  echo "$1" >&2
  u=$(/usr/bin/stat -f%u /dev/console 2>/dev/null || true)
  if [[ -n $u && $u != 0 ]]; then
    /bin/launchctl asuser "$u" /usr/bin/osascript -e "display dialog \"$1\" with title \"PALM SAMPLING ENGINE\" buttons {\"OK\"} default button 1 with icon stop" >/dev/null 2>&1 || true
  fi
  exit 1
}
if [[ $(/usr/sbin/sysctl -in hw.optional.arm64 2>/dev/null || true) == 1 ]]; then native=arm64; else native=x86_64; fi
# An Intel package runs on Apple Silicon through Rosetta; an Apple Silicon package cannot run on an Intel Mac.
if [[ $native == x86_64 && "__ARCH__" == arm64 ]]; then fail "This is the Apple Silicon (arm64) package but this Mac has an Intel processor. Please download the x86_64 package."; fi
ver=$(/usr/bin/sw_vers -productVersion)
major=${ver%%.*}; rest=${ver#*.}; minor=${rest%%.*}
if (( major < 13 || (major == 13 && minor < 3) )); then fail "PALM SAMPLING ENGINE needs macOS 13.3 or newer. This Mac runs macOS $ver."; fi
exit 0
EOF
sed "s/__ARCH__/$ARCH/" "$BUILD/preinstall.tmpl" > "$BUILD/pkg-scripts/preinstall"
chmod 755 "$BUILD/pkg-scripts/preinstall"
bash -n "$BUILD/pkg-scripts/preinstall"
# Build a component package whose bundles are NOT relocatable (otherwise Installer may "relocate" onto another copy of the app found on disk and fail).
make_pkg() { # root identifier output
  local root="$1" ident="$2" out="$3" plist="$BUILD/$(basename "$out").components.plist"
  pkgbuild --analyze --root "$root" "$plist" >/dev/null
  python3 - "$plist" <<'PY'
import plistlib, sys
p = sys.argv[1]
d = plistlib.load(open(p, 'rb'))
for b in d:
    b['BundleIsRelocatable'] = False
    b['BundleIsVersionChecked'] = False
    b['BundleHasStrictIdentifier'] = False
plistlib.dump(d, open(p, 'wb'))
PY
  if [[ -n ${PALM_INSTALLER_SIGN_ID:-} ]]; then
    pkgbuild --root "$root" --component-plist "$plist" --scripts "$BUILD/pkg-scripts" --install-location / --identifier "$ident" --version "$VERSION" --ownership recommended --sign "$PALM_INSTALLER_SIGN_ID" "$out"
  else
    pkgbuild --root "$root" --component-plist "$plist" --scripts "$BUILD/pkg-scripts" --install-location / --identifier "$ident" --version "$VERSION" --ownership recommended "$out"
  fi
}
make_pkg "$ROOT" com.baaudio.palm.mac."$ARCH" "$PKG"
# Dedicated standalone package: app + shared engines, no VST3/AU plugins.
SPKG="$DIST/PALM-Standalone-$VERSION-macOS-$ARCH.pkg"; SROOT="$BUILD/standalone-root"
rm -rf "$SROOT"; mkdir -p "$SROOT/Applications" "$SROOT/Library/Application Support"
ditto "$ROOT/Applications/PALM SAMPLING ENGINE.app" "$SROOT/Applications/PALM SAMPLING ENGINE.app"
ditto "$ROOT/Library/Application Support/PALM Sampling Engine" "$SROOT/Library/Application Support/PALM Sampling Engine"
find "$SROOT" -type d -exec chmod 755 {} +
make_pkg "$SROOT" com.baaudio.palm.standalone.mac."$ARCH" "$SPKG"
if [[ -n ${PALM_NOTARY_PROFILE:-} ]]; then xcrun notarytool submit "$SPKG" --keychain-profile "$PALM_NOTARY_PROFILE" --wait; xcrun stapler staple "$SPKG"; fi
printf '\nStandalone setup created: %s\n' "$SPKG"
if [[ -n ${PALM_NOTARY_PROFILE:-} ]]; then xcrun notarytool submit "$PKG" --keychain-profile "$PALM_NOTARY_PROFILE" --wait; xcrun stapler staple "$PKG"; xcrun stapler validate "$PKG"; fi
pkgutil --check-signature "$PKG" || true
printf '\nSetup created: %s\n' "$PKG"
# On GitHub Actions only: really install both packages on the runner, so a broken installer fails the build instead of reaching users.
if [[ ${CI:-} == true || ${GITHUB_ACTIONS:-} == true ]]; then
 for p in "$SPKG" "$PKG"; do echo "=== install test: $p ==="; sudo -n installer -pkg "$p" -target / -verbose; done
 ENG="/Library/Application Support/PALM Sampling Engine/Engines/$ARCH"
 [[ -d "/Applications/PALM SAMPLING ENGINE.app" && -d "/Library/Audio/Plug-Ins/VST3/PALM SAMPLING ENGINE.vst3" && -d "/Library/Audio/Plug-Ins/Components/PALM SAMPLING ENGINE.component" ]]
 [[ -x "$ENG/video/ffmpeg" && -x "$ENG/ai/ba_stems_native" ]]
 "$ENG/video/ffmpeg" -version | head -1
 echo "Install test passed."
fi
