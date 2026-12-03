# ADR-0020 Strategy plugin ABI and staged rollout

Status: Accepted for offline development.

A Strategy plugin evaluates a validated quote and returns a candidate bit.
The host supplies the quote, its evaluation time, and the configured side and
threshold. The host builds execution intents and owns all decisions that can
reach Risk, OMS and Gateway.

Version 1 uses the C symbol `gtrader_quote_signal_query_v1`. The host supplies
its requested ABI version, table capacity and the output table. The module
fills a versioned table with one synchronous evaluation function. The
function receives a fixed-width input and writes one integer signal. Error
codes, an unknown signal and invalid table layouts fail validation. The
configured module must own the query symbol. Shadow mode requires configured
absolute paths for both the helper executable and plugin module. The host
checks that each is a regular, owner- or root-owned file without group or
world write permission; it checks the module again for each invocation.
The helper loads, queries, evaluates and unloads the module in a fresh
subprocess. The host accepts only an exact three-byte result and successful
exit before a two-second monotonic deadline. On crash, timeout, invalid
result or missing file, the shadow comparison is Unavailable. The host
passes an empty environment, redirects helper stdin and stderr to /dev/null,
and closes unrelated inherited descriptors (macOS close-on-exec default or
Linux glibc 2.34+ closefrom). Other POSIX runtimes fail closed. The host
terminates the child process group on timeout and waits a bounded interval
to reap the direct child. If the kernel has not released it, that one child
is retained by the evaluator; further shadow spawns are suppressed until a
later call reaps it. Worker shutdown also makes a bounded reap attempt.
The Strategy owner and host startup never run module code.
This is failure isolation, not a sandbox: a trusted native module and its
dependencies still have the host user's OS permissions. Keep the files and
their parent directories controlled by the operator. Version 1 targets the
process-native ABI on Linux and macOS.

The initial rollout runs a shadow cohort on newly recorded decisions only.
Its inclusion rule starts at a configured inclusive source sequence, ends at
a configured inclusive source sequence, and samples every configured Nth
sequence starting at the first. The Strategy worker compares the module
signal to the recorded QD1 decision and attaches the comparison to the
completion. A load or evaluation failure is visible in that comparison.
Replays and unresolved decisions do not call the plugin. The existing QD1
decision, candidate receipt and downstream intents remain authoritative.

Promotion requires a durable rollout generation that binds the exact
artifact and configuration to the source and first selected sequence.
Recovery must verify and replay the policy for each previously recorded
decision. A rollback then takes effect at a future sequence. The storage
owner must continue to verify the host's candidate receipt independently.
Promotion is gated on tested replay, conflicting generations, missing
artifacts and upgrade/restart recovery.
