"""Check the owner and both receiver threads of ordinary and pooled forced restarts."""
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


def check(binary, mode, inject, expected):
    env = dict(os.environ, GTRADER_TRACE_HOT_PATH="1")
    env.pop("GTRADER_TRACE_HOT_PATH_INJECT_IO", None)
    if inject:
        env["GTRADER_TRACE_HOT_PATH_INJECT_IO"] = "1"
    with tempfile.TemporaryDirectory() as temp:
        output = Path(temp) / "trace"
        subprocess.run(
            ["strace", "-ff", "-qq", "-s", "256", "-o", str(output),
             "-e", "trace=all", binary, mode],
            env=env, capture_output=True, timeout=30, check=True)
        traces = {p: p.read_text(errors="replace") for p in output.parent.glob("trace.*")}
        marked = {p for p, log in traces.items() if "GTRADER_HOT_" in log}
        if len(marked) != len(expected):
            raise TraceViolation("unexpected number of marked threads")
        for labels in expected:
            (thread,) = [p for p in marked if "GTRADER_HOT_BEGIN:" + labels[0] in traces[p]]
            marked.remove(thread)
            check_trace_files([thread], expected_windows=labels)


def verify(binary, mode, expected, injected_window):
    check(binary, mode, False, expected)
    print("PASS:", mode, sum(map(len, expected)), "syscall-free windows on", len(expected), "threads")
    try:
        check(binary, mode, True, expected)
    except TraceViolation as error:
        if "/dev/null" not in str(error) or injected_window not in str(error):
            raise
        print("PASS:", mode, "negative control detected", error)
    else:
        sys.exit("injected IO escaped detection")


if __name__ == "__main__":
    for mode in ("--restart", "--parent-restart"):
        verify(sys.argv[1], mode, windows, "restart_receive_cancel")
    if len(sys.argv) >= 3:
        for mode in ("--split", "--ambiguous"):
            verify(sys.argv[2], mode, (("parent_receive",), ("parent_apply",)), "parent_apply")
    if len(sys.argv) == 4:
        for mode in ("--raw-split", "--raw-ambiguous"):
            verify(sys.argv[3], mode, (("leased_sparse", "leased_dense"),), "leased_dense")
