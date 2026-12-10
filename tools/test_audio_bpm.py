"""Optional regression for the supplied Westpoint track; audio is not bundled.
Usage: python3 tools/test_audio_bpm.py /path/to/ba_analyse /path/to/Westpoint.mp3
Requires ffmpeg. The expected band is the measured fallback, not verified ground truth.
"""
import pathlib, re, subprocess, sys, tempfile
if len(sys.argv) != 3:
    raise SystemExit(__doc__)
with tempfile.TemporaryDirectory() as directory:
    raw = pathlib.Path(directory) / 'input.f32'
    subprocess.run(['ffmpeg','-v','error','-i',sys.argv[2],'-ac','1','-ar','12000','-f','f32le',str(raw)],check=True)
    result = subprocess.run([sys.argv[1],str(raw)],capture_output=True,text=True,check=True)
    match = re.search(r'BPM=([\d.]+) confidence=([\d.]+)',result.stderr)
    if not match:
        raise SystemExit(result.stderr)
    bpm, confidence = map(float,match.groups())
    assert 92 <= bpm <= 97 and .09 <= confidence < .25, (bpm, confidence)
    alternatives = [float(x) for x in re.findall(r"alternative=([\d.]+)", result.stderr)]
    assert any(69 <= b <= 72 for b in alternatives), alternatives
    assert any(139 <= b <= 144 for b in alternatives), alternatives
    print(result.stderr.strip())
