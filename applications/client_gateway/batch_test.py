"""Run the native CTP Md client and the Md gateway as separate processes."""
import subprocess
import sys

with subprocess.Popen([sys.argv[1], "0"], stdout=subprocess.PIPE, text=True) as gateway:
    try:
        status, port = gateway.stdout.readline().split()
        if status != "READY":
            raise RuntimeError("no Md listener")
        subprocess.run([sys.argv[2], "gt://127.0.0.1:" + port + "/md"], check=True, timeout=10)
    finally:
        if gateway.poll() is None:
            gateway.terminate()
