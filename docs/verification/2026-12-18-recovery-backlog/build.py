from pathlib import Path
import shlex,sys,subprocess
build=Path(sys.argv[1]).resolve()
root=Path(__file__).resolve().parent
target='gtrader_counter_dense_recovery_v1_test'
folder=build/'CMakeFiles'/(target+'.dir')
flags=[f for line in (folder/'flags.make').read_text().splitlines() if line.startswith("CXX_") for f in shlex.split(line.split('=',1)[1])]
link=shlex.split((folder/'link.txt').read_text())
idx=next(i for i,s in enumerate(link) if s.endswith('/counter_dense_recovery_v1_test.cpp.o'))
source=next(line.split('=',1)[1] for line in (build/'CMakeCache.txt').read_text().splitlines() if line.startswith('CMAKE_HOME_DIRECTORY:'))
subprocess.run([link[0],*flags,'-I'+str(Path(source)/'tests'),'-c',str(root/'scale.cpp'),'-o',str(root/'scale.o')],check=True,cwd=build)
link[idx]=str(root/'scale.o')
link[link.index('-o')+1]=str(root/'scale')
subprocess.run(link,cwd=build,check=True)
