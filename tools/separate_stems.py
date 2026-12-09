"""Optional local separation. Requires Python 3.10/3.11, Demucs and FFmpeg on PATH.
Run: python tools/separate_stems.py input.mp4 output_folder
Then select output_folder in LOAD STEMS. The model may download on first use.
"""
import argparse, pathlib, subprocess, sys, tempfile, shutil

def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('source',type=pathlib.Path);ap.add_argument('destination',type=pathlib.Path)
    ap.add_argument('--device',default='cpu',choices=['cpu','cuda']);args=ap.parse_args()
    if not args.source.is_file(): ap.error('Source file missing')
    ffmpeg=shutil.which('ffmpeg')
    if not ffmpeg: ap.error('FFmpeg not found on PATH')
    if args.destination.exists() and any((args.destination / n).exists() for n in ('vocals.wav','other.wav','bass.wav','drums.wav')): ap.error('Destination already contains stems; choose a new folder')
    with tempfile.TemporaryDirectory(prefix='ba_stems_') as d:
        work=pathlib.Path(d);wav=work/'source.wav'
        subprocess.run([ffmpeg,'-nostdin','-hide_banner','-loglevel','error','-y','-i',str(args.source.resolve()),'-map','0:a:0','-vn','-ac','2','-ar','44100','-t','300','-c:a','pcm_s16le',str(wav)],check=True)
        subprocess.run([sys.executable,'-m','demucs','-n','htdemucs','-d',args.device,'--float32','-o',str(work/'out'),str(wav)],check=True)
        found=work/'out'/'htdemucs'/'source'
        names=('vocals.wav','other.wav','bass.wav','drums.wav')
        if not all((found/n).is_file() and (found/n).stat().st_size>44 for n in names): raise RuntimeError('Incomplete Demucs output')
        args.destination.mkdir(parents=True,exist_ok=True)
        for n in names: shutil.copy2(found/n,args.destination/n)
        print('Stems ready:',args.destination.resolve())
if __name__=='__main__': main()
