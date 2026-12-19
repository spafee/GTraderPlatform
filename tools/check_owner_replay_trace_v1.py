"""Check owner-side capture and playback in a real Event Loop session on Linux."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from check_grc2_hot_path_trace import TraceViolation, check_trace_files


def verify(binary, inject):
    env = dict(os.environ, GTRADER_TRACE_HOT_PATH="1")
    env.pop("GTRADER_TRACE_HOT_PATH_INJECT_IO", None)
    if inject:
        env["GTRADER_TRACE_HOT_PATH_INJECT_IO"] = "1"
    with tempfile.TemporaryDirectory() as directory:
        output = Path(directory) / "trace"
        subprocess.run(["strace", "-ff", "-qq", "-s", "256", "-o", output,
                        "-e", "trace=all", binary], env=env, capture_output=True,
                       check=True, timeout=30)
        check_trace_files(list(output.parent.glob("trace.*")),
                          expected_windows=("record_delivery", "replay_delivery"))


if __name__ == "__main__":
    verify(sys.argv[1], False)
    print("Verified record_delivery and replay_delivery without syscalls")
    try:
        verify(sys.argv[1], True)
    except TraceViolation as error:
        if "record_delivery" not in str(error) or "/dev/null" not in str(error):
            raise
        print("Detected injected I/O", error)
    else:
        sys.exit("Expected injection was not detected")
