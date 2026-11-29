# GRC2 business-thread syscall evidence

## Intent and boundary

Issue #73 requires observable proof that business hot-path calls do not
perform storage I/O. The merged GRC2 route fixture already counts owner-thread
allocations and marks selected calls, but those checks do not intercept
syscalls. This slice adds Linux CI evidence for the existing simulated
single-source GRC2 route path. It does not certify every trading call path,
physical databases, live Gateway traffic or production deployment.

## Design

- The existing route fixture emits six short, distinctly labeled begin/end
  markers to stderr
  only when `GTRADER_TRACE_HOT_PATH=1`. Marked windows cover GRC2 gate
  submit/completion, projection apply, and bounded Ready/Claim submissions
  on the business owner thread. The markers are test instrumentation only.
- A Linux runner traces each thread into a separate file with `strace -ff`
  and the `%file,%desc` syscall classes. A Python checker requires all six
  labels in order on one trace thread, verifies complete marker writes, and
  rejects any traced syscall between markers except the two marker writes.
  Worker-thread
  storage calls remain outside the owner-thread windows and do not count as
  violations. The checker reports the thread and offending syscall.
- A positive control injects an `open` of `/dev/null` inside the classified
  projection window. The fixture still completes, but the checker must reject
  this exact window, syscall and path.
  A missing trace tool, trace files, markers or successful positive control
  fails the CI step; there is no silent skip.
- The normal CTest run does not set tracing environment variables. On
  Ubuntu Debug and Release CI, install `strace` if absent, run the positive
  control and clean trace. macOS Debug/Release continue the full suite.

## Acceptance

The parser's synthetic tests cover a clean owner window plus worker I/O,
owner storage I/O, unbalanced markers, missing windows and the injected
positive control. Both Linux CI configurations produce a clean live trace
and a rejected injected trace at the exact PR HEAD. The ordinary four-matrix
CTest and post-merge main CI remain mandatory. Record the traced methods,
host/tool versions and gaps; do not call this complete Issue #73 acceptance.

The trace is observational and may slow the fixture. The fixed markers
themselves write to stderr, which the checker exempts by exact marker text;
the production paths do not emit them. This controlled test assertion does
not replace a future whole-call-graph I/O injection layer or performance
benchmark under uninstrumented load.
