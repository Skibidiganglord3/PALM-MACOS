#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
[[ $(uname -s) == Darwin ]] || { echo 'macOS required; from Windows use the included GitHub Actions workflow.'; exit 1; }
ARCH=$(uname -m); [[ $ARCH == arm64 || $ARCH == x86_64 ]] || exit 1
if [[ $(sysctl -in sysctl.proc_translated 2>/dev/null || true) == 1 ]]; then echo 'Run Terminal natively, not via Rosetta.'; exit 1; fi
VERSION=0.3.9
for t in cmake git python3 brew; do command -v "$t" >/dev/null || { echo "Developer dependency missing: $t"; exit 1; }; done
xcode-select -p >/dev/null
BUILD="$PWD/build-mac-$ARCH"; DIST="$PWD/dist"; ROOT="$BUILD/pkgroot"; mkdir -p "$BUILD" "$DIST"
rm -rf "$ROOT"; mkdir -p "$ROOT/Library/Audio/Plug-Ins/VST3" "$ROOT/Library/Audio/Plug-Ins/Components"
ENGINES="$ROOT/Library/Application Support/PALM Sampling Engine/Engines/$ARCH"; mkdir -p "$ENGINES/video" "$ENGINES/ai"
# Homebrew is used on the build machine only. The installed plugin does not call brew.
brew install ffmpeg deno
ORTVER=1.22.0; ORTNAME="onnxruntime-osx-universal2-$ORTVER"; ORT="$BUILD/$ORTNAME"
if [[ ! -f "$ORT/include/onnxruntime_cxx_api.h" ]]; then
 curl -fL --retry 3 "https://github.com/microsoft/onnxruntime/releases/download/v$ORTVER/$ORTNAME.tgz" -o "$BUILD/ort.tgz"
 tar -xzf "$BUILD/ort.tgz" -C "$BUILD"
fi
# Use a single native architecture for each setup; deployment floor follows bundled tools.
TARGET="${PALM_MACOS_TARGET:-15.0}"
cmake -S . -B "$BUILD/plugin" -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="$ARCH" -DCMAKE_OSX_DEPLOYMENT_TARGET="$TARGET" -DBA_BUILD_PLUGIN=ON
cmake --build "$BUILD/plugin" --config Release --parallel 3
ctest --test-dir "$BUILD/plugin" -C Release --output-on-failure
cmake -S native -B "$BUILD/native" -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="$ARCH" -DCMAKE_OSX_DEPLOYMENT_TARGET="$TARGET" -DORT_ROOT="$ORT"
cmake --build "$BUILD/native" --config Release --parallel 3
"$BUILD/native/ba_stem_dsp_test"; "$BUILD/native/palm_wav_test"
PALM_EXTRA_LIB_DIR="$ORT/lib" python3 scripts/bundle_macho.py "$ENGINES/ai" "ba_stems_native=$BUILD/native/ba_stems_native"
python3 scripts/bundle_macho.py "$ENGINES/video" "ffmpeg=$(brew --prefix ffmpeg)/bin/ffmpeg" "ffprobe=$(brew --prefix ffmpeg)/bin/ffprobe" "deno=$(brew --prefix deno)/bin/deno"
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
for f in "$ENGINES/ai/ba_stems_native" "$ENGINES/video/ffmpeg" "$ENGINES/video/deno"; do lipo -verify_arch "$ARCH" "$f"; done
VST=$(find "$BUILD/plugin/BASample_artefacts" -type d -name '*.vst3' -print -quit); AU=$(find "$BUILD/plugin/BASample_artefacts" -type d -name '*.component' -print -quit)
[[ -n $VST && -n $AU ]]; ditto "$VST" "$ROOT/Library/Audio/Plug-Ins/VST3/PALM SAMPLING ENGINE.vst3"; ditto "$AU" "$ROOT/Library/Audio/Plug-Ins/Components/PALM SAMPLING ENGINE.component"
APP_ID="${PALM_APP_SIGN_ID:--}"; SIGN=(--force --sign "$APP_ID"); if [[ $APP_ID != - ]]; then SIGN+=(--timestamp --options runtime); fi
# Sign nested executable files individually before the bundles, preserving yt-dlp's original signature unless needed.
for f in "$ENGINES/ai/"* "$ENGINES/video/"*; do
 if [[ -f $f ]] && file "$f" | grep -q 'Mach-O'; then
   if [[ $(basename "$f") == yt-dlp && $APP_ID == - ]] && codesign --verify "$f" 2>/dev/null; then continue; fi
   codesign "${SIGN[@]}" "$f"
 fi
done
for f in "$ROOT/Library/Audio/Plug-Ins/VST3/"*.vst3 "$ROOT/Library/Audio/Plug-Ins/Components/"*.component; do codesign "${SIGN[@]}" "$f"; codesign --verify --deep --strict "$f"; done
cp THIRD-PARTY-MAC.txt "$ENGINES/"; for f in LICENSE ThirdPartyNotices.txt Privacy.md; do if [[ -f "$ORT/$f" ]]; then cp "$ORT/$f" "$ENGINES/ai/"; fi; done
# Keep the package root restricted to plugin bundles and shared runtime; never install into a user project/cache.
find "$ROOT" -type d -exec chmod 755 {} +
PKG="$DIST/PALM-Sampling-Engine-$VERSION-macOS-$ARCH.pkg"
mkdir -p "$BUILD/pkg-scripts"
cat > "$BUILD/pkg-scripts/preinstall" <<EOF
#!/bin/bash
if [[ \$(/usr/sbin/sysctl -in hw.optional.arm64 2>/dev/null || true) == 1 ]]; then native=arm64; else native=x86_64; fi
if [[ \$native != "$ARCH" ]]; then echo "Wrong PALM package architecture: use \$native" >&2; exit 1; fi
major=\$(/usr/bin/sw_vers -productVersion | /usr/bin/cut -d. -f1)
if [[ \$major -lt 15 ]]; then echo "This PALM build targets macOS 15 or newer" >&2; exit 1; fi
exit 0
EOF
chmod 755 "$BUILD/pkg-scripts/preinstall"
if [[ -n ${PALM_INSTALLER_SIGN_ID:-} ]]; then
 pkgbuild --root "$ROOT" --scripts "$BUILD/pkg-scripts" --install-location / --identifier com.baaudio.palm.mac."$ARCH" --version "$VERSION" --ownership recommended --sign "$PALM_INSTALLER_SIGN_ID" "$PKG"
else
 pkgbuild --root "$ROOT" --scripts "$BUILD/pkg-scripts" --install-location / --identifier com.baaudio.palm.mac."$ARCH" --version "$VERSION" --ownership recommended "$PKG"
fi
if [[ -n ${PALM_NOTARY_PROFILE:-} ]]; then xcrun notarytool submit "$PKG" --keychain-profile "$PALM_NOTARY_PROFILE" --wait; xcrun stapler staple "$PKG"; xcrun stapler validate "$PKG"; fi
pkgutil --check-signature "$PKG" || true
printf '\nSetup created: %s\n' "$PKG"
