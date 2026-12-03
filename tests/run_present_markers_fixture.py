"""Compile an extraction fixture of the actual production token queue and present functions.

External SDK/GPU/OS effects are mocked; no game, graphics device or injected module
is started. The production regions are copied verbatim, never reimplemented here.
Use --inputs with a saved source snapshot to prove that a regression fails before
its fix. Generated source, compiler log and executable stay under --build-dir.
"""
from pathlib import Path
import argparse
import hashlib
import json
import subprocess
import sys

root=Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--inputs',type=Path,default=root/'src/inputs.cpp')
p.add_argument('--zig',type=Path,default=root.parent/'toolchain/ziglang/zig.exe')
p.add_argument('--deps',type=Path,required=True)
p.add_argument('--build-dir',type=Path,required=True)
a=p.parse_args()
a.build_dir.mkdir(parents=True,exist_ok=True)
source=a.inputs.read_text(encoding='utf-8-sig')
regions=[('static DlssActivity dlssActivity;', '// UIColorAndAlpha transparent image'),
         ('bool PresentMarkersBegin(', 'bool HasRecentDLSSInput(')]
parts=[]
for begin,end in regions:
    i=source.index(begin);j=source.index(end,i)
    parts.append(f'\n#line {source[:i].count(chr(10))+1} "{a.inputs.as_posix()}"\n'+source[i:j])
prefix=(root/'tests/present_markers_fixture.prefix.inc').read_text(encoding='utf-8-sig')
body=(root/'tests/present_markers_fixture.body.inc').read_text(encoding='utf-8-sig')
generated=a.build_dir/'present_markers_fixture.cpp'
generated.write_text(prefix+''.join(parts)+'\n#line 1 "present_markers_fixture.body.inc"\n'+body,encoding='utf-8')
exe=a.build_dir/'present_markers_fixture.exe'
args=[str(a.zig),'c++','-std=c++17','-O2','-DWIN32_LEAN_AND_MEAN','-DNOMINMAX',
      '-DVK_NO_PROTOTYPES','-Wno-macro-redefined',f'-I{root / "src"}',
      f'-I{a.deps / "Streamline-2.14.1/include"}',f'-I{a.deps / "Vulkan-Headers/include"}',
      str(generated),'-o',str(exe)]
compile_run=subprocess.run(args,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
(a.build_dir/'present_markers_fixture-build.log').write_text(compile_run.stdout,encoding='utf-8')
if compile_run.returncode:
    print(compile_run.stdout)
    sys.exit(compile_run.returncode)
result=subprocess.run([str(exe)],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
print(result.stdout,end='')
(a.build_dir/'present_markers_fixture-run.log').write_text(result.stdout,encoding='utf-8')
(a.build_dir/'present_markers_fixture-report.json').write_text(json.dumps({
    'inputs':str(a.inputs),'inputs_sha256':hashlib.sha256(source.encode()).hexdigest(),
    'regions':regions,'production_region_sha256':hashlib.sha256(''.join(parts).encode()).hexdigest(),
    'compiled':True,'exit_code':result.returncode,'passed':result.returncode==0,
},indent=2),encoding='utf-8')
sys.exit(result.returncode)
