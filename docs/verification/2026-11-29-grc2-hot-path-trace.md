# GRC2 business-thread syscall trace checkpoint

Status: Draft PR #91 checkpoint for Issue #73, not whole trading hot-path
acceptance.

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

Observed locally on macOS: Python parser tests 6/6; full Debug/Release
CMake build and CTest 68/68 each; tracing enabled without `strace` produced
six begin/end pairs and the fixture still passed. The local `dtruss` probe
could not initialize because it needs additional privileges, so no local
kernel syscall assertion is claimed.

Independent read-only review of `7f901c4` reproduced false passes for
short-written markers, a missing sixth window and markers spread across two
trace threads. Commit `6af8415` fixes those cases and requires the six
distinct labels in order on one thread; the six synthetic parser tests pass.
The positive control now checks the first window and exact `/dev/null` open.

Exact code HEAD `6af841553764c21ba2530ad14ab0401ec07fe701` passed both
[push CI](https://github.com/spafee/GTraderPlatform/actions/runs/46230045227)
and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/46230049977):
Ubuntu 24.04/macOS 15 × Debug/Release Test and parser steps succeeded in
both runs. Each Ubuntu Debug/Release trace step succeeded. The Ubuntu Debug
log shows the injected `openat("/dev/null")` rejected in
`classified_projection`, then six clean owner windows with zero traced
file/descriptor syscalls. macOS trace steps were intentionally skipped.

This covers only the named GRC2 simulation calls. It does not inspect every
Risk, OMS, Crossing, Gateway or database call path and does not measure
uninstrumented latency or throughput.

The final PR #91 head `50ca168dcf68f10d9bd77f8483b19428533722fa` passed
exact-head PR and push CI (runs `46230456773` and `46230452526`), including
all four Ubuntu/macOS Debug/Release CTest jobs and the Ubuntu Debug/Release
trace steps. PR #91 merged as `d8a1fb185ce4dc92b8da54059da59ddeaaa96cf4`;
post-merge main run `46230814157` passed all four configurations.
