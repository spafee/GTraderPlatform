# Offline Strategy plugin authoritative promotion

Status: implementation design. This extends ADR-0020 and remains simulation-only.

## Intent and boundary

The current QD1 decision journal records the built-in Strategy evaluator. GPR1
approves a plugin artifact and permits shadow evaluation or a canary veto, but
the plugin cannot create a candidate that the built-in evaluator would not
create. The next rollout stage makes the approved plugin signal authoritative
for selected new quotes while retaining the built-in result as an independently
replayable baseline. It must not turn a missing plugin, an uncertain journal
write, or an unapproved artifact into a fresh route.

This design covers only offline QBO1 inputs, simulated routes, and the current
single Strategy worker. It neither loads native code on the partition owner
nor authorizes a live Gateway, production deployment, or real trading.

## Authority and records

1. QD1 remains an immutable built-in decision history. Its existing frame
   format, replay rules, and historical candidate receipts stay valid.
2. A new versioned promotion ledger (`GQP1`) records the selected plugin
   outcome for each newly recorded QD1 quote in the promoted cohort. Its
   header binds the exact QD1 path, device/inode, source scope and GRF cut,
   plus the initial approved GPR1 cut and expected plugin SHA-256. A later
   approved cut is appended as a synced transition frame at controlled
   restart; it never changes earlier outcomes. The worker opens and verifies
   the entire transition chain before accepting promoted quotes. Old readers
   reject its kind.
3. Each GQP1 outcome binds QD1 record index and frame CRC, quote sequence,
   evaluation time, exact active approval cut, rollout generation, plugin
   digest, selected signal,
   derived intent or explicit no-signal, and the preceding GQP1 sequence.
   A complete frame and successful file and parent-directory sync precede a
   promoted candidate receipt. Duplicate identical outcomes replay; a
   different outcome for the same QD1 index is a conflict and closes fresh
   routing.
4. The storage owner verifies the exact GQP1 prefix, QD1 baseline record,
   approved GPR1 cut, plugin digest, source scope, and generated intent before
   Ready, Claim, and economic admission. A QD1 receipt alone never authorizes
   a promoted intent. The promoted receipt is bounded and process-local;
   historical inspection cannot mint it after restart.
5. GPR1's existing Shadow, OfflineCanaryVetoOnly, and BuiltinRollback stages
   remain readable. Version 2 policy frames retain the fixed GPR1 frame size
   and add OfflinePromoted; old binaries reject version 2 as unsupported.
   GPA1 cut verification must accept the mixed version 1/version 2 prefix
   only in the new binary. Promotion starts only at a future
   source sequence and requires a previously approved shadow and canary for
   the same artifact. Rollback is a later approved generation with a future
   effective sequence; recorded promoted outcomes remain historical facts.

## Worker sequence and recovery

For a new selected quote, the Strategy worker first validates and durably
records the built-in QD1 decision. It then runs the already isolated helper
with the approved digest. The plugin's boolean signal is combined with the
same validated source, reference, time, book, and intent configuration used
for QD1; it only replaces the threshold predicate. The worker appends and
syncs the GQP1 outcome, then publishes a promoted completion and receipt.
Any helper failure, artifact mismatch, GQP1 failure, or changed approval
returns Unavailable and emits no fresh promoted route.

After a crash between QD1 and GQP1, the unmatched QD1 record is a pending
promotion. Recovery verifies the approved cut and exact artifact, re-evaluates
only this pending quote in the isolated helper, and appends the missing GQP1
outcome before new traffic. If the artifact or evidence is unavailable, the
source remains unavailable. A complete GQP1 record is replayed from bytes;
recovery does not execute the plugin to reinterpret an acknowledged outcome.
After a crash between GQP1 sync and completion, replay returns the same
outcome and does not create another intent or route. A promoted record may
become a fresh route only with a new live receipt and independently verified
downstream state; a restarted historical record cannot issue one.

## Failure and upgrade acceptance

- Shadow agreement, disagreement, crash, timeout, bad ABI, changed digest,
  and missing artifact retain the current built-in result.
- Promoted plugin signal false vetoes an otherwise valid built-in candidate;
  signal true can create a candidate when the built-in threshold says no.
  Invalid source, reference, book, time, gap, or config still produce no
  candidate regardless of the plugin signal.
- Exercise QD1 sync, GQP1 append/sync, parent sync, completion loss, route
  proof verification, and restart at each boundary. No duplicate intent or
  simulated Gateway claim is allowed.
- Reject conflicting generations, mismatched artifact, missing approved
  history, same-sequence policy change, modified GQP1 prefix, old software
  reading the promoted policy, and rollback attempts that rewrite history.
- Run the exact PR HEAD and merged main on Linux/macOS Debug/Release. Preserve
  the distinct source/build, offline simulation, and external host evidence.

## Implementation order

1. Versioned policy acceptance and storage-only GQP1 frame/recovery tests.
2. Strategy worker evaluation and pending QD1/GQP1 reconciliation.
3. Promoted receipt and storage-side proof integration, then simulated route
   and economic-admission tests.
4. Future-sequence rollback, upgrade compatibility, fault matrix, and CI.

The implementation may refine frame layout and limits, but must preserve the
authority, crash, and proof invariants above. The builder should record each
cut and the exact behavior of old readers before enabling promoted routing.
