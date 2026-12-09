#!/usr/bin/env python3
"""Copy non-system Mach-O dependencies next to the tool, rewriting load paths.
Fail closed for an unresolved reference or basename collision."""
import pathlib as P, shutil, subprocess as S, sys, re, os

def run(*a): return S.check_output(a,text=True)
def deps(p): return [re.split(r'\s+\(compatibility version',l.strip(),maxsplit=1)[0] for l in run('otool','-L',str(p)).splitlines()[1:] if 'compatibility version' in l]
def rpaths(p): return re.findall(r'cmd LC_RPATH\s+cmdsize \d+\s+path (.*?) \(offset',run('otool','-l',str(p)))
def ident(p):
    out=run('otool','-D',str(p)).splitlines()
    return out[1].strip() if len(out)>1 else ''
def system(x): return x.startswith(('/usr/lib/','/System/Library/','/Library/Apple/System/Library/'))
root=P.Path(sys.argv[1]).resolve(); root.mkdir(parents=True,exist_ok=True)
seen={}; finished=set(); entry=None

def resolve(d,src):
    def expand(s): return s.replace('@loader_path',str(src.parent)).replace('@executable_path',str(entry.parent))
    if d.startswith('@rpath/'):
        rel=d[len('@rpath/'):]
        options=[P.Path(expand(r))/rel for r in rpaths(src)+rpaths(entry)]+[src.parent/rel,entry.parent/rel,root/rel]
    else: options=[P.Path(expand(d))]
    if os.environ.get("PALM_EXTRA_LIB_DIR"):
        options.append(P.Path(os.environ["PALM_EXTRA_LIB_DIR"])/P.Path(d).name)
    for q in options:
        if q.is_file(): return q.resolve()
    raise RuntimeError(f'Unresolved {d} in {src}')
def stage(src,name):
    src=src.resolve(); dest=root/name
    if name in seen and seen[name]!=src: raise RuntimeError(f'Name collision: {name}: {seen[name]} / {src}')
    seen[name]=src
    if name in finished: return
    finished.add(name); shutil.copy2(src,dest); dest.chmod(0o755)
    oldid=ident(src)
    for d in deps(src):
        if d==oldid or system(d): continue
        q=resolve(d,src)
        if system(str(q)): continue
        libname=P.Path(d).name
        stage(q,libname)
        S.check_call(['install_name_tool','-change',d,'@loader_path/'+libname,str(dest)])
    if oldid: S.check_call(['install_name_tool','-id','@loader_path/'+name,str(dest)])
    # Remove absolute build-machine rpaths; all copied references use loader_path.
    for rp in set(rpaths(src)):
        if rp.startswith(('/opt/homebrew','/usr/local','/Users','/private','/tmp')):
            S.check_call(['install_name_tool','-delete_rpath',rp,str(dest)])
for arg in sys.argv[2:]:
    name,path=arg.split('=',1); entry=P.Path(path).resolve(); stage(entry,name)
for name in finished:
    S.check_call(['codesign','--force','--sign','-',str(root/name)])
