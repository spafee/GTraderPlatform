"""python3 -B build.py PATH_TO_CMAKE_RELEASE_BUILD  (Unix Makefiles)"""
import hashlib, json, os, platform, re, shlex, subprocess, sys
from pathlib import Path

if len(sys.argv) != 2:
    sys.exit(__doc__)
build = Path(sys.argv[1]).resolve()
out = Path(__file__).resolve().parent
os.environ.update(TMPDIR=str(out), CLANG_MODULE_CACHE_PATH=str(out / 'modules'))
target = build / 'CMakeFiles/gtrader_fenced_counter_v1_test.dir'
cache = dict(re.findall(r'^([A-Za-z_]+):[^=]+=(.*)$', (build / 'CMakeCache.txt').read_text(), re.M))
if cache['CMAKE_BUILD_TYPE'] != 'Release':
    sys.exit('Require a Release build')
flags = dict(re.findall(r'^(CXX_[A-Z]+) = *(.*)$', (target / 'flags.make').read_text(), re.M))
compile_cmd = [cache['CMAKE_CXX_COMPILER']]
for name in ['CXX_DEFINES','CXX_INCLUDES','CXX_FLAGS']:
    compile_cmd.extend(shlex.split(flags[name]))
source, obj, exe = (out / n for n in ('receiver.cpp','receiver.o','receiver'))
compile_cmd.extend(['-c',str(source),'-o',str(obj)])
link = shlex.split((target / 'link.txt').read_text())
objects = [i for i, a in enumerate(link) if a.endswith('.cpp.o')]
if [Path(link[i]).name for i in objects] != ['fenced_counter_v1_test.cpp.o']:
    sys.exit('Unexpected link inputs')
link[objects[0]] = str(obj)
link[link.index('-o')+1] = str(exe)
libs = [build / a for a in link if a.endswith('.a')]
core, = (p for p in libs if p.name == 'libgtrader_memory_execution_sim.a')
projection = Path(cache['CMAKE_HOME_DIRECTORY']) / 'applications/execution_projection'
counter_files = [d / (base + suffix)
                 for d, suffix in [(projection / 'src','.cpp'),
                                   (projection / 'include/gtrader/execution_projection','.hpp')]
                 for base in ['fenced_counter_v1','simulated_counter_v1']]
if any(p.stat().st_mtime_ns > core.stat().st_mtime_ns for p in counter_files):
    sys.exit('Rebuild gtrader_memory_execution_sim first: newer counter source or header')
files = [source] + libs + counter_files + [target / 'flags.make', target / 'link.txt']
def hashes():
    return {str(p): hashlib.sha256(p.read_bytes()).hexdigest() for p in files}
inputs = hashes()
for cmd in [compile_cmd,link]:
    subprocess.check_call(cmd,cwd=str(build))
if hashes() != inputs:
    sys.exit('Changed build inputs')
(out / 'build.json').write_text(json.dumps(dict(system=platform.system(),machine=platform.machine(),
    src=cache['CMAKE_HOME_DIRECTORY'],commands=[compile_cmd,link],inputs=inputs,
    binary=hashlib.sha256(exe.read_bytes()).hexdigest()),indent=2)+'\n')
