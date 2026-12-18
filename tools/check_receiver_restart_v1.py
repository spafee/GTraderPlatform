"""Check the owner and both receiver threads of one forced-restart run."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from check_grc2_hot_path_trace import TraceViolation, check_trace_files

windows = (
    ("restart_order_cancel", "restart_cancel_ack", "restart_submit", "restart_fill"),
    ("restart_receive_cancel",),
    ("restart_receive_order",),
)


def check(binary, inject):
    env = dict(os.environ, GTRADER_TRACE_HOT_PATH="1")
    env.pop("GTRADER_TRACE_HOT_PATH_INJECT_IO", None)
    if inject:
        env["GTRADER_TRACE_HOT_PATH_INJECT_IO"] = "1"
    with tempfile.TemporaryDirectory() as temp:
        output = Path(temp) / "trace"
        subprocess.run(
            ["strace", "-ff", "-qq", "-s", "256", "-o", str(output),
             "-e", "trace=all", binary, "--restart"],
            env=env, capture_output=True, timeout=30, check=True)
        traces = {p: p.read_text(errors="replace") for p in output.parent.glob("trace.*")}
        marked = {p for p, log in traces.items() if "GTRADER_HOT_" in log}
        if len(marked) != len(windows):
            raise TraceViolation("expected exactly three marked threads")
        for labels in windows:
            (thread,) = [p for p in marked if "GTRADER_HOT_BEGIN:" + labels[0] in traces[p]]
            marked.remove(thread)
            check_trace_files([thread], expected_windows=labels)


if __name__ == "__main__":
    check(sys.argv[1], False)
    print("PASS: six syscall-free windows on three threads")
    try:
        check(sys.argv[1], True)
    except TraceViolation as error:
        if "/dev/null" not in str(error) or "restart_receive_cancel" not in str(error):
            raise
        print("PASS: negative control detected", error)
    else:
        sys.exit("injected IO escaped detection")
