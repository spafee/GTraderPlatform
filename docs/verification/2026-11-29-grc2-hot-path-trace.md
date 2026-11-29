# GRC2 business-thread syscall trace checkpoint

Status: Draft Issue #73 evidence slice, not whole trading hot-path acceptance.

The integration fixture emits six test-only owner-thread begin/end windows
when `GTRADER_TRACE_HOT_PATH=1`. They cover classified projection apply,
GRC2 gate submit, durable completion business apply, Ready submission, Claim
submission and full-ring backpressure. Normal CTest runs emit no markers.

`tools/check_grc2_hot_path_trace.py` runs the fixture under Linux `strace -ff`
with the `%file,%desc` syscall classes. It checks the trace file of each
thread separately, rejects any non-marker syscall inside an owner window,
and requires six labeled windows in order on one thread with complete
marker writes. A controlled `/dev/null` open in the first window must be
reported with that exact path before the clean trace is accepted. The
parser's synthetic tests cover worker I/O outside the owner window,
owner open, missing windows, split owner threads and malformed/short-written
markers.

Observed locally on macOS before the CI run: Python parser tests 6/6;
focused macOS Debug/Release `grc2_route_outbox_v1` CTest 1/1 each; tracing
enabled without `strace` produced six begin/end pairs and the fixture still
passed. The local `dtruss` probe could not initialize because it needs
additional privileges, so no local kernel syscall assertion is claimed.

Exact-head Linux trace results, full four-matrix CI, independent review and
post-merge main CI are pending. This covers only the named GRC2 simulation
calls. It does not inspect every Risk, OMS, Crossing, Gateway or database
call path and does not measure uninstrumented latency or throughput.
