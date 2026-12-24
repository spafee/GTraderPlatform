# ADR-0020 Strategy plugin ABI and staged rollout

> 本文涉及 GRO2 外发、存储门禁及全读专项的内容已失效。见 [ADR 0034](ADR-0034-MEMORY-ONLY-EXECUTION.md)。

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

An optional shadow configuration can require an expected 32-byte plugin
SHA-256 value. With that requirement, the helper hashes a trusted regular
module through an open descriptor before loading it and again before sending
the result. It checks the module path and loaded query symbol against the
same device and inode, and rechecks file metadata around the hashes. A
missing, zero, mismatched or changed digest returns Unavailable without
altering the built-in decision. macOS uses system CommonCrypto; supported
Linux builds use OpenSSL EVP. If this build feature is unavailable or
disabled, required verification fails closed while existing shadow mode
continues to work. The supplied expected value is not authenticated by
this helper. Dependent DSOs and the helper executable have separate trust
boundaries, and the operator must keep artifact directories immutable
during evaluation. Selected, approved GPR1 policies pass their expected
artifact SHA-256 to this helper in the offline Strategy worker.

The initial rollout runs a shadow cohort on newly recorded decisions only.
Its inclusion rule starts at a configured inclusive source sequence, ends at
a configured inclusive source sequence, and samples every configured Nth
sequence starting at the first. The Strategy worker compares the module
signal to the recorded QD1 decision and attaches the comparison to the
completion. A load or evaluation failure is visible in that comparison.
Replays and unresolved decisions do not call the plugin. The existing QD1
decision, candidate receipt and downstream intents remain authoritative.

Offline promotion uses a durable rollout generation that binds the exact
artifact and configuration to the source and first selected sequence.
Recovery must verify and replay the policy for each previously recorded
decision. A rollback then takes effect at a future sequence. The storage
owner must continue to verify the host's candidate receipt independently.
The implemented tests cover replay, conflicting generations, missing
artifacts and restart recovery in the simulated route.

The GPR1 ledger records the rollout schedule. Its
header binds one tenant, feed, partition, epoch, venue and instrument. The
ledger uses an absolute, non-symlink file path and one exclusive writer. Each
generation is contiguous from one and has a strictly increasing effective
quote sequence, a fixed 32-byte expected SHA-256 identifier, a deterministic
inclusive cohort, and
one of shadow, offline canary (veto only), or built-in rollback. Transitions
are shadow to canary to rollback; a new shadow cycle may follow rollback.
Canary and rollback retain the preceding shadow artifact and cohort. Before
the first effective sequence, the selected policy is built-in. The ledger
does not hash plugin files or execute any strategy code.

GPR1 writes a CRC-checked prepare and acknowledgment pair for each
generation and fsyncs both. Recovery verifies that each decoded frame
matches the captured prefix and rejects a torn, invalid or dangling pair.
The caller approves an exact path, device, inode, generation and bounded
prefix in a separately durable record. A generation whose approval is
absent opens as history only. A cut mismatch is Unacknowledged and prevents
policy selection, including when a same-generation file holds a different
artifact identity. Successful append also remains history only until the
caller supplies its confirmed cut. Earlier quote sequences retain their
previously confirmed policy while attachment is pending in that process.

An operator can publish a distinct, immutable GPA1 approval file from an
exact GPR1 cut. The Strategy worker selects that file before startup and
verifies the scope and ledger bytes. The schedule is frozen for the
worker's lifetime. A rollout update selects a newly approved file at a
controlled restart. Within an approved schedule, the built-in rollback
stage takes effect at its configured quote sequence.

In Shadow, the helper's result is observed and the built-in candidate
remains eligible. An offline canary can veto an existing candidate or
allow it. A missing result prevents a fresh route receipt for the selected
candidate. QD1 continues recording the original built-in decision, including
after a veto. A rollout-governed QD1 header identifies the route restriction.
Historical inspection can read this journal, and a fresh route requires
an approved live receipt. Older readers reject the new header kind.

The receipt binds the approved ledger cut. The partition owner verifies
the binding before submitting a new command. The storage worker compares
the approved bytes and current ledger identity before Ready, Claim and
economic admission. This integration uses trusted local artifacts and
simulated routes.

GQP1 binds a promoted decision to its QD1 record and approved GPR1 cut.
GRO2 V5 Ready and Claim retain this pair; Gateway results become economic
facts only after the pair is revalidated. Recovery uses the same proof
before restoring the simulated settlement inbox. A future-sequence built-in
rollback stops new promoted appends. An earlier promoted decision remains
readable only when its original immutable approval and GQP1 header match an
exact historical prefix of the current approved rollback schedule. This
preserves old economic facts without allowing a retired plugin generation
to govern new quotes.

The historical prefix remains valid if the approved schedule later enters a
new Shadow or Canary stage. A second OfflinePromoted generation in the same
QD1 epoch cannot append to the first generation's GQP1 file. In that case
Strategy starts in `RecoveryOnly`: it keeps the old QD1/GQP1 history proofs
available for outstanding economic recovery and refuses new quotes. Starting
the next promotion requires a separate QD1 epoch and GQP1 journal after the
old route has been settled. A single QD1 epoch does not support concurrent
promotion generations.
