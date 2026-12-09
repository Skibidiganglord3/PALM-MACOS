PALM SAMPLING ENGINE 0.4.0 BETA 1 — ADAPTIVE BPM (DSP)
======================================================
Source/build pack based on original v0.3.9 OBS RC and macOS builder.
NOT a precompiled Windows EXE or macOS PKG. No new AI runtime/model included.

Features: locally normalized low/mid-band onset tracking, multiple tempo
hypotheses, bounded path search, missing-beat interpolation, straight vs live
grid selection, confidence heuristic. The former detector remains a fallback;
new analysis is version 5, older saved projects retain their analysis version.
Existing chops are preserved on explicit reanalysis (edit history resets).
BPM ANALYSE uses the audio already loaded from a file or downloaded video.
Shift-click BPM ANALYSE keeps the optional catalogue lookup. Manual /2 and x2
remain available (manual tempo adjustment makes grid fixed as before).
No new Python or external database dependency for DSP. Analysis occurs on the
existing worker thread. AI Beat This!, automatic downbeat detection, stem drum
focus and dedicated Vintage/Modern/Deep controls are NOT integrated yet.

WINDOWS (existing development directory required)
1. Close your DAW. Back up the development project.
2. Extract Windows/ CONTENTS into the existing project directory containing
   CMakeLists.txt, src/, build-win/, build-core-win/. Accept replacements.
3. Run Update-PALM-v0.4.0-BETA.cmd (update/build/install, administrator prompt).
   For a distributable setup, run Build-PALM-Setup-v0.4.0-BETA.cmd instead
   (existing Inno Setup + Windows SDK prerequisites). It calls the updater in
   build-only mode. Output dist/PALM-Setup-0.4.0-BETA.exe.
   The updater validates original and updated exact source hashes, backs up
   sources, and aborts on unknown custom modifications. Do not bypass checks.

MAC (from Windows via your existing GitHub repository)
1. Copy CONTENTS of macOS/ into existing PALM-MacOS git checkout, including
   hidden .github and .gitattributes. Do not replace .git/.
2. git add . ; git commit -m "PALM 0.4.0 adaptive BPM beta" ; git push origin main
3. Actions > Build PALM macOS Setup > Run workflow on main.
4. Download PKG artifacts on Summary. Separate zipped VST3/AU are also exposed
   when the build created the bundles; those alone lack shared engines.
Previous CMake C-language and lipo argument-order fixes are included.

VALIDATION: Linux C++ core/installation-progress tests passed. Synthetic beat
fixtures compare v4/v5 with 45ms tolerance. Native VST3/AU, installer build,
DAW behaviour, real vintage tracks, CPU/RAM and Apple notarization remain to
be validated. No claim of Serato-equivalent quality. Confidence is a heuristic,
not a calibrated probability. Some complex rhythms still select half-time.
Original RC third-party notices and release checklist still apply.
