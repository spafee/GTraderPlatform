"""python3 -B build.py PATH_TO_CMAKE_RELEASE_BUILD  (Unix Makefiles)"""
import hashlib, json, os, platform, re, shlex, subprocess, sys
from pathlib import Path

if len(sys.argv) != 2:
    sys.exit(__doc__)
build = Path(sys.argv[1]).resolve()
out = Path(__file__).resolve().parent
os.environ.update(TMPDIR=str(out), CLANG_MODULE_CACHE_PATH=str(out / 'modules'))
target = build / 'CMakeFiles/gtrader_leased_counter_v1_test.dir'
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
if [Path(link[i]).name for i in objects] != ['leased_counter_v1_test.cpp.o']:
    sys.exit('Unexpected link inputs')
link[objects[0]] = str(obj)
link[link.index('-o')+1] = str(exe)
libs = [build / a for a in link if a.endswith('.a')]
root = Path(cache['CMAKE_HOME_DIRECTORY'])
projection = root / 'applications/execution_projection'
def projection_files(names):
    return [d / (base + suffix)
            for d, suffix in [(projection / 'src','.cpp'),
                              (projection / 'include/gtrader/execution_projection','.hpp')]
            for base in names]
check = dict(
    memory_execution_sim=projection_files(['fenced_counter_v1','simulated_counter_v1',
                                            'counter_strategy_directory_v1']) +
        [projection / 'src/memory_gateway_v1.cpp',
         projection / 'include/gtrader/execution_projection/in_memory_execution_v1.hpp'],
    leased_counter_sim=projection_files(['leased_counter_v1']),
    fencing_sim=[root / 'runtime/src/simulated_epoch_fence_v1.cpp',
                 root / 'runtime/internal/include/gtrader/runtime/simulated_receiver_lease_v1.hpp'])
counter_files = []
for name, sources in check.items():
    lib, = (p for p in libs if p.name == 'libgtrader_' + name + '.a')
    if any(p.stat().st_mtime_ns > lib.stat().st_mtime_ns for p in sources):
        sys.exit('Rebuild gtrader_' + name + ' first: newer source or header')
    counter_files.extend(sources)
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
