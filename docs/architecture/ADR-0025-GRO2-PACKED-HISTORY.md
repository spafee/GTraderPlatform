# ADR 0025 · Exact verification of lossless GRO2 snapshots

> 本文作为历史记录保留，相关实现与验收任务已退役。见 [ADR 0034](ADR-0034-MEMORY-ONLY-EXECUTION.md)。

Proposed for offline simulation. Existing G2A1 and monolithic writers keep
their exact read contracts. Local macOS and Linux files do not attest to
the readability of unseen bytes. A tree, timestamp or file notification
alone cannot detect an EIO on a cold block before publication.

See [ADR 0026](ADR-0026-STORAGE-AND-EXECUTION-CORRECTNESS.md) for the
reliability targets and the scope of real-time access. The existing
formats below retain their full verification requirements.

## Decision

Introduce an opt-in **fresh** frozen history from a complete canonical
frame stream held by its serialized owner. Rebuild the plan and token
indexes and reject invalid ordering, repeated identities or duplicate risk
tokens before publication. Never accept an unverified external file as an
incremental replacement for existing history. Keep independently custodied
receipts. Validate the complete packed source against a separate exact
replica. Bind both identities, physical and logical lengths, encoded and
decoded SHA-256 digests, paths, activation and active limit to the
retirement and manifest chain. The active WAL, durable cut store,
Ready/Unknown protocol and settlement offsets keep their existing meaning.
Cold recovery expands the frozen prefix. A live lookup extracts only the
requested historical frame during verification. Each live WAL check before
an ACK reads all physical bytes of both copies and checks the sealed chain.
Standalone split extraction
verifies the archive and tail under the snapshot receipt. It cannot grant
send authority. No cached success authorizes an ACK.

G2Z1 stores columns of two interleaved frame sequences. Constant and
arithmetic columns need fixed storage. Arbitrary values need more bytes.
The unit of work is the exact physical representation, independent of
expanded pair count for affine histories. Worst-case unstructured data
still requires linear reads. Seals, recovered indexes and other journals
have separate costs. Measure the varied case alongside the existing fixture.

## Plan identity and on-demand payloads

The serialized WAL indexes a plan ID by its Ready version, logical Ready
offset and optional Unknown offset. These coordinates survive sealing and
rotation. The independent risk-token indexes still cover all admitted Ready
records, including plans which reached Unknown. Recovery rejects duplicate
IDs, reused tokens, missing predecessors and inconsistent versions.

A payload lookup captures the target frame during the existing full read.
For packed history, the frame index uses the decoded byte position. The
active frame comes from the exact image just compared to disk. Release a
Ready only after checking custody, canonical encoding, kind, ID and version.
An absent plan also needs a successful full read. Capturing a pair still
requires a fresh check after sync. This removes the per-plan copy of the
decoded command. The identity indexes and physical verification still grow
with retained history.

## Live rotation

The serialized manifest owner may transfer its plan map, frozen sorted
token vector and appended token set only from its own full, retired packed
writer. Verify the root binding, every earlier seal, store receipt, retained
cut and current bytes before releasing the old writer. Reopen and verify
the seal independently and require the same receipt. The successor must
be empty. Read and verify both copies and all seals before installing the
index. Keep the final sync, byte check and manifest publication fences.
Any failure after releasing the old leases discards the transferred index.
Only the in-process handoff can skip decoding the same records. Process
restart and interrupted rotation always rebuild from authenticated bytes.

## Local rollback witness for new packed stores

Pass the same absolute witness path to packed genesis and manifest publication.
This selects a G2W3 retirement marker. Its digest includes the path. The
manifest root additionally binds both file names, devices and inodes. Reserve
a separate, durable directory outside the source and manifest trees. Keep
the returned receipt and witness under custody independent of route storage.
The benchmark places them on the same volume in different directories and
simulates a rollback of the route files alone. It has no independent fault
domain.

A witnessed manifest requires an empty initial cut. A writer obtains the
exclusive manifest and witness locks and binds the selected cut store with
`bind_writer` on the serialized storage owner. An unbound raw WAL can be
audited but cannot append or seal. The owner rejects a missing manifest or
witness for G2W3. A binding is process-local and cannot be reassigned while
the old writer or a pending binding retains it. Releasing the manifest or
replacing its store invalidates that writer.

G2H1 stores one 232-byte record. Integers are unsigned big endian.

| Offset | Bytes | Contents |
| --- | ---: | --- |
| 0 | 8 | G2H1 and four zero bytes |
| 8 | 32 | Witness-bound manifest root |
| 40 | 8 | Generation index |
| 48 | 32 | Latest chained manifest record digest |
| 80 | 120 | Canonical active cut including identities, logical base and SHA-256 |
| 200 | 32 | SHA-256 of bytes 0 through 199 |

A frame sync and exact byte check precede durable cut retention. Recheck the
manifest and selected store after the callback, advance the witness exactly
one frame, sync it and verify it before returning success. Rotation instead
requires a verified predecessor seal and advances one generation to an
empty successor. Recheck both histories, identities and the selected cut.
Failure during a write invalidates that binding. A torn record or mismatch
between the files on restart blocks recovery. Preserve all objects for
independent reconciliation. Never reinitialize a missing witness, select
the smaller cut or promote a later cut automatically. If a sync reported
failure but all complete objects survived, cold recovery can resync, verify
and recover the durable Unknown.

The witness is a bounded additional check. A coordinated rollback of every
object including the independent witness is outside this model. There is
no device guarantee that an unread byte remains available. Both historical
copies, the seal chain and the local journals retain their exact read checks.
Only an independently qualified storage system with synchronous full-range
fault invalidation and writer fencing could replace them. A digest or a
successful witness check alone never grants Gateway publication.

Use `--history-format packed-varied-witness` with the persistent soak tool
to include 12 irregular Ready columns and the witness. G2Z1 holds at most
41,527 complete pairs in a 32 MiB decoded genesis. Count witness reads
inside GRO2 pread bytes. Account for two separate witness syncs per pair
plus one per rotation. Check both the offer deadline and rolling one-second
minimum. The performance acceptance command for a local Release build is

```sh
python3 -B tools/gro2_persistent_soak.py \
  --binary build/gtrader_grc2_route_outbox_v1_test --build-type Release \
  --history-format packed-varied-witness --history-pairs 41527 \
  --active-segment-frames 4096 --durations 30 300 --rate 20 \
  --require-on-time --require-rolling-pps 20 --output-dir /tmp/gro2-witness-run
```

## Isolated writer for offline witnessed stores

The opt-in `process_backend` path gives one storage child the G2W3 writer,
selected cut store and G2H1 witness. It supports the historical simulation
adapter. Live proofs, correction verifiers, raw correction records and
custom route writes are outside this mode. The host must dispatch
`--gro2-storage-child-v1` before service initialization and call
`enable_gro2_storage_host_v1()` in the parent. The tested hosts are the
storage test and the GRC2 offline fixture. There is no listening endpoint.

The supervisor takes an exclusive manifest lock before spawning the same
executable. A duplicate of that open file description survives in the
supervisor even if the worker dies. The worker checks the manifest, paths,
receipt, complete history and witness before admission. A private socket
carries bounded same-build messages with a random session, process IDs,
strict sequence and SHA-256 links binding each request to the preceding
reply and each reply to its request. The supervisor checks the retained
generation and cut transition, deadline, manifest identity and worker
liveness. Ready and Unknown use complete canonical frames. Unknown compares
the supplied Ready, including the session, against the verified record.
The parent keeps the Gateway reservation, authority rechecks and final
publication fence. At route entry and under the fence, the next Healthy
or Plan request includes the retained cut and witness check. A separate
Retained request would check the same cut immediately before it. The
parent checks the expected generation and forbids a change in that reply.
A lost binding at entry now reports RouteIoError through the route request.
It still faults the owner. Recovery and non-route checks are separate.
The checksums detect transport corruption and stale messages. Both
processes, the executable and its installation directory must be trusted.
This is a cooperative writer lock, with no privilege
separation against an arbitrary process running as the same user.

A disconnected or failed worker cannot reconnect or retry. Stop the owner
and recover from the independently retained receipts. Preserve uncertain
tails for reconciliation. A surviving, verified Unknown prevents resends
after loss of its reply. A pending seal blocks admission in this mode.
Use the existing manifest recovery path under exclusive custody with the
successor path guard before reopening. Never delete the seal to restart.

The worker reads both historical copies, seals, markers, active bytes and
control files. A 512-frame scratch buffer reduces system calls and never
serves as a read cache. The supervisor exchanges fixed-size steady-state
messages. Total work still grows with history. For any skipped byte, an
I/O error observable only when reading that byte is indistinguishable from
a healthy store until the next read. An independent process on one APFS
volume cannot supply synchronous notification of such failures. No
verified-range exemption or weaker publication rule is enabled.

Run `gro2_process_store_v1` and `gro2_process_witness_before_gateway_publish_v1`
for child faults, contention, lost replies and publication recovery. For
the same acceptance gates as above use

```sh
python3 -B tools/gro2_persistent_soak.py \
  --binary build/gtrader_grc2_route_outbox_v1_test --build-type Release \
  --history-format packed-varied-process --history-pairs 41527 \
  --active-segment-frames 4096 --durations 30 300 --rate 20 \
  --require-on-time --require-rolling-pps 20 --output-dir /tmp/gro2-process-run
```

Charge worker GRO2 read bytes, WAL writes, successful syncs and witness
checks to each completed pair. Worker read bytes are already included in
the sum of GRO2 pread and archive counters. Worker CPU covers request
execution and retention checks. IPC counts exclude startup. Host RSS and
process disk counters exclude the worker. Use elapsed completion times
including IPC and rotation for throughput. This bounded run cannot
establish continuous service or the cost of unlimited sealed generations.

## Offline quorum commit authority for new G2W4 namespaces

G2W4 adds a required, independently retained quorum creation revision.
The retirement digest includes the cluster ID, loopback port and unique
32-byte namespace nonce. G2W1 through G2W3 retain their existing encoding.
A missing quorum binding, ordinary manifest opener or raw WAL cannot issue
G2W4 business evidence. A scoped cold audit verifies the remote record and
the complete local image without returning a writer. No existing directory
is converted.

The controller runs a dedicated storage child. Its one serialized connection
to the configured loopback etcd gateway may be reused. No response is reused.
The head key under `/gtrader/offline/gro2/v1/<nonce-hex>` stores G2Q1,
the exact G2H1 image and a 32-byte writer token. The key creation revision
pins the namespace and the key version orders all ownership changes. Writer
acquisition compares the entire idle head and replaces the token. A pending
intent excludes both takeover and restart. An audit never takes a writer
term. Reopening never provisions missing keys.

1. Before writing a WAL frame or creating a seal, conditionally append the
   change type and canonical frame (empty for a seal) to the remote head.
   Compare the creation revision, version, previous value including token,
   and absence of a namespace fault in the same transaction.
2. Perform the existing local writes, syncs, exact reads and independent cut
   and witness retention. An incomplete operation leaves the intent blocked.
3. Compare the exact intent and absent fault. Atomically store the operation
   under a previously absent `/op/<intent-version>` key and install the
   new idle head including the updated G2H1 image. Ordinary reads consult a
   fresh quorum head before the final local observation. Writes recheck
   quorum and local contents before replying. A lost response stops the
   session. Cold recovery accepts only agreement on the exact completed
   state. Never clear an orphan intent or infer success from local files.
4. The fault reporter serializes with the local Gateway publication fence
   and commits a namespace-wide `/fault` veto. The active worker also tries
   to latch any failed full byte comparison at the quorum before failing
   closed. It cannot take a fence held by its waiting supervisor. A failure
   to acknowledge a fault does not prove that the fault was persisted.
   Preserve evidence and keep affected storage offline for reconciliation.
   There is no API to clear quarantine.

This lab trusts the supervisor, worker, installation, retained receipts,
quorum endpoints and their administrative control. Only loopback simulation
is supported. A committed fault covers the entire namespace, including old
generations. The authority enforces conditional updates to its own records.
Local file locks are cooperative. This cannot compel a separate process
with direct write permissions to obey the protocol. The cluster runs on the
same disk. Coordinated rollback, direct administrative edits and synchronous
hardware notification of an unread, silently failing byte are outside its
guarantees. The operation log is additional evidence and never substitutes
for a byte check. Cross-host Gateway publication is outside this model.

With local etcd and etcdctl binaries in the same directory (tested with
v3.6.17), use two new private output directories. These commands start
and stop three disposable members and preserve their data for review.

```sh
python3 -B tools/gro2_quorum_lab.py --etcd-dir "$ETCD_BIN" --build build \
  --output-dir /tmp/gro2-quorum-faults
python3 -B tools/gro2_quorum_lab.py --etcd-dir "$ETCD_BIN" --build build \
  --soak --history-pairs 41527 --durations 30 300 --rate 20 \
  --output-dir /tmp/gro2-quorum-acceptance
```

The lab checks membership and leader agreement, stops two members, confirms
a failed linearizable read, restores the same identities, and checks loss
of authority, stale sessions, local rollback, pending recovery, last-byte
EIO and the simulated Gateway handoff. The separate soak command counts
quorum transactions per pair. End-to-end times include quorum waits. Local
read counters exclude internal etcd work. All previous throughput gates and
full historical reads remain required.

## G2W5 offline comparison

A fresh, packed, witnessed quorum namespace can explicitly bind a 5000 ms
archive audit window. The version marker and retirement digest bind this
choice. G2W1 through G2W4 retain full validation. The default invocation
above still runs G2W4. Add `--tiered` to the soak command to run G2W5
in a separate empty directory. The fault lab exercises both policies.

The worker reconstructs the complete plan and risk-token indexes on open.
Only this writer advances them. The active generation retains a verified
inventory of both packed copies, markers, sealed files and directory entries.
Every ordinary lookup checks the live authority, cut, witness, active bytes,
markers and retained file identities. A plan in an older segment requires
full verification. Missing keys rely on the complete indexes. Cold start,
rotation, explicit evidence reads and patrols verify the full history.
Inventory checks still scale with file count. Losing the verified generation
stops the writer.

The same serialized worker schedules full patrols between requests and on
idle polls, approximately once per second. Each successful scan expires
five seconds after its start, measured by the same host monotonic clock.
A late scan cannot renew an expired observation. The reply checksum covers
the expiry. The supervisor checks freshness and connection state at handoff.
A failed autonomous scan first tries to record an immutable `/review`
notice blocking future opens, then shuts down RPC, waits for the publication
fence and attempts the namespace veto. This order wakes a publisher waiting
for a reply. A G2W5 writer checks for this notice in both the opening read
and the atomic token grant. A delayed notice can advance the cluster revision
without changing the head. If the grant wins first, the notice still blocks
later opens. The separate `/fault` veto covers existing grants.
A lost notice and an unconfirmed veto require offline review.
A worker failure before any independent record survives cannot itself prove
a durable fault. See the [delayed notice and canonical frame tests](../verification/2026-12-17-quorum-open/README.md).

Request byte counts exclude autonomous patrols. Separate counters report
completed patrols and their packed and sealed payload bytes. Patrol totals
are collected on the next successful reply. They exclude metadata, active
bytes, bootstrap and the final cold audit. A scan can delay the next RPC.
This experiment cannot establish a production detection window or a
bounded restart time. See [ADR 0026](ADR-0026-STORAGE-AND-EXECUTION-CORRECTNESS.md).

## Completing a G2W5 background request

An ordinary Ready append and an applied economic report each finish with
one independent observation after the external evidence they depend on.
An appended Ready already has a fresh head read after commit, then local
verification and an authenticated reply. The economic resolver ends with
a fresh Unknown Plan observation after checking the source and its
witnessed acknowledgement. The historical process adapter has no live
candidate provider or correction or fill verifier. The supervisor only
constructs values and rechecks generation, candidate configuration,
child liveness, manifest binding, connection and expiry. It cannot pass
this result to a later command. A replay or a Ready retry after rotation
still requires the separate completion check. Any explicit pause at
the resolved report invalidates the observation, including a pause that
is released as soon as the test thread is notified.

The linearization point for the authority check remains the final fresh
observation. A thread can be descheduled after it. This gives no guarantee
of a new remote observation at the instant the completion queue advances.
Only the actual Gateway claim uses the separate publication fence with
fresh checks on both sides of its evidence validation. No backlog slot,
guard or earlier completion grants a send right.

An active Plan or Healthy request compares the entire selected cut before
and after comparing all active WAL bytes. During this one uninterrupted
read, the worker also captures the expected generation and cut, WAL and
cut file identities, sizes, links and modification and change times.
After the final witness, manifest and witness checks, it verifies both
descriptors and both paths against their original state. An identity
change invalidates the observation even when the bytes match. This
removes a third consecutive read of the cut within the same observation.
No timestamp can establish byte equality. The added custody checks can
only veto a successful comparison. Archived plans, mutations, explicit
evidence, cold checks, rotations, scheduled full scans and G2W1 through
G2W4 retain their existing read policies. A transient fault that would
appear only during an omitted redundant read is outside the guarantee.

Test-only counters partition the existing quorum transport clock into
head observation (including after a commit), intent preparation, commit
and other transactions. The timing includes client processing and
waiting, without identifying server CPU or disk time. The diagnostic
`--soak --compare-endpoints` option uses four fresh namespaces on one
cluster in leader, follower, follower, leader order. It rejects changes
in member identity, leader or term. The regular soak still connects to
the original first member. See the [measurements](../verification/2026-12-16-completion/README.md).

## Migration and rollback

Use fresh paths under exclusive custody. Persist a blocking marker and
parent before the new source can be opened. Partial publication must not
yield a receipt. Leave incomplete paths quarantined. No conversion,
deletion or in-place replacement of existing stores is authorized.
An old binary cannot resume packed storage. Before any append a new
genesis can be discarded by its owner. After an append, pin a capable
reader and preserve all cuts and identities until an independently verified
migration is available. Never roll back to an older cut.
