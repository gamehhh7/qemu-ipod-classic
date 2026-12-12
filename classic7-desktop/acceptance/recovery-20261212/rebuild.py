"""Local incremental QEMU/WinForms build. No guest or user database is opened.
Run with the existing MSYS2 MinGW64 and the QEMU build tree on K:. Outputs go
to a new staging directory. Never install or overwrite an existing build.
"""
from pathlib import Path
import argparse,os,json,datetime,tempfile,subprocess,shutil,hashlib,zipfile,sys
from concurrent.futures import ThreadPoolExecutor

here=Path(__file__).resolve().parent
base=Path('K:/CodexResources')
stamp=datetime.datetime.now().strftime('%Y-%m-%d')
default=base/stamp/'classic7-r142-build'
def digest(f):return hashlib.sha256(f.read_bytes()).hexdigest()
def stage(path,ffmpeg_prefix=None):
    project=here.parent.parent
    prefix=ffmpeg_prefix.resolve() if ffmpeg_prefix else None
    if prefix and not all((prefix/subdir).is_dir() for subdir in ('include','lib','bin')):
        raise ValueError('Expected an FFmpeg install prefix containing include, lib, bin')

    out=path.resolve()
    if not out.is_relative_to(base.resolve()) or any(ch.isspace() for ch in str(out)):
        raise ValueError('Use a new staging folder under K:/CodexResources with no spaces')
    config=json.loads((here/'compile.json').read_text(encoding='utf-8'))
    commands=config['jobs']
    compiler=Path(commands[0][0])
    build=Path(config['qemu_build'])
    assert compiler.is_file() and build.is_dir()
    out.mkdir(parents=True,exist_ok=False)
    (out/'bin').mkdir()
    (out/'engine').mkdir()
    with tempfile.TemporaryDirectory(dir=out,prefix='obj-') as work:
        temp=Path(work)
        for f in (here/'src').iterdir():
            if f.is_dir():shutil.copytree(f,temp/f.name)
            else:shutil.copyfile(f,temp/f.name)
        shutil.copyfile(project/'Classic7.cs',temp/'Classic7.cs')
        if prefix:
            for subdir in ('include','lib'):
                shutil.copytree(prefix/subdir,temp/'codec-sdk'/subdir)
        elif not (here/'codec-sdk.zip').is_file():
            raise FileNotFoundError('Use --ffmpeg-prefix with the output of ffmpeg-configure.txt')
        else:
            with zipfile.ZipFile(here/'codec-sdk.zip') as sdk:
                for member in sdk.infolist():
                    assert member.filename.startswith(('include/','lib/'))
                    assert (temp/'codec-sdk'/member.filename).resolve().is_relative_to(temp/'codec-sdk')
                    sdk.extract(member,temp/'codec-sdk')
        def expand(value):
            return value.replace('@PROJECT@',project.as_posix()).replace('@WORK@',temp.as_posix()).replace('@OUT@',out.as_posix())
        env=dict(os.environ,TMP=str(temp),TEMP=str(temp),PATH=str(compiler.parent)+';'+os.environ['PATH'])
        def run(cmd):
            args=[expand(k) for k in cmd]
            if cmd[0].endswith('csc.exe'):
                args[-1]=str(Path(args[-1]))
                args[-2]='/out:'+str(Path(args[-2][5:]))
            subprocess.run(args,cwd=build,env=env,check=True)
        with ThreadPoolExecutor(max_workers=4) as pool:
            list(pool.map(run,commands))
        rsp=temp/'link.rsp'
        rsp.write_text(expand((here/'link.rsp').read_text(encoding='utf8')),encoding='utf8')
        run([str(compiler),'@'+str(rsp)])
        # Keep a stable PE export name independently of the launcher path.
        shutil.copyfile(temp/'qemu-system-arm-classic7.r142.exe',out/'engine/qemu-system-arm-classic7.exe')
        for name,want in config['codec_dlls'].items():
            dll=prefix/'bin'/name if prefix else project/'engine'/name
            if not dll.is_file() or (not prefix and digest(dll)!=want):
                raise RuntimeError('Missing or changed decoder library: '+name)
            shutil.copyfile(dll,out/'engine'/name)
        harness=here/'validation/test_avc.c'
        if harness.exists():
            test=temp/'avc-selftest.exe'
            run([str(compiler),'-Wall','-O2','-I'+str(temp),'-I'+str(temp/'codec-sdk/include'),
                 str(harness),str(temp/'c7_dec.c'),'-L'+str(temp/'codec-sdk/lib'),
                 '-lavcodec','-lswresample','-lavutil','-o',str(test)])
            test_env=dict(env,PATH=str(out/'engine')+';'+env['PATH'])
            subprocess.run([str(test)],cwd=temp,env=test_env,check=True)
            test=temp/'test-audio.exe'
            run([str(compiler),'-Wall','-O2','-I'+str(temp),'-I'+str(temp/'codec-sdk/include'),
                 str(here/'validation/test_audio.c'),str(temp/'c7_dec.c'),'-L'+str(temp/'codec-sdk/lib'),
                 '-lavcodec','-lswresample','-lavutil','-o',str(test)])
            subprocess.run([str(test)],cwd=temp,env=test_env,check=True)
            for name in ['dsound','display','budget']:
                test=temp/('test-'+name+'.exe')
                run([str(compiler),'-Wall','-O2','-I'+str(temp),str(here/'validation'/('test_'+name+'.c')),'-o',str(test)])
                subprocess.run([str(test)],cwd=temp,env=test_env,check=True)
            subprocess.run([sys.executable,'-B',str(here/'validation/test_blocks.py'),str(compiler),str(temp)],
                           cwd=temp,env=test_env,check=True)
            cs=next(cmd for cmd in commands if cmd[0].endswith('csc.exe'))
            test=temp/'test-captures.exe'
            args=cs[:cs.index('/target:winexe')]+['/target:exe','/main:TestCapture','/out:'+str(test),
                         str(Path(expand(cs[-1]))),str(here/'validation/CaptureTest.cs')]
            subprocess.run(args,cwd=temp,env=test_env,check=True)
            subprocess.run([str(test)],cwd=temp,env=test_env,check=True)
            test=temp/'test-controls.exe'
            args=cs[:cs.index('/target:winexe')]+['/target:exe','/main:TestControls','/out:'+str(test),
                         str(Path(expand(cs[-1]))),str(here/'validation/KeyTest.cs')]
            subprocess.run(args,cwd=temp,env=test_env,check=True)
            subprocess.run([str(test)],cwd=temp,env=test_env,check=True)
    for f in sorted(out.glob('*/*')):
        if f.is_file():print(digest(f),f)
if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('--stage',type=Path,default=default)
    parser.add_argument('--ffmpeg-prefix',type=Path,help='Use your own MinGW64 build of FFmpeg 9.1')
    args=parser.parse_args()
    stage(args.stage,args.ffmpeg_prefix)
