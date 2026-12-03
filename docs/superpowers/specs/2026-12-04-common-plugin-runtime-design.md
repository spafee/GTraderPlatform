# Common plugin Runtime and staged upgrade design

Status: implementation design, offline and simulated routes only.

## Existing contract and gap

ADR-0020 provides a versioned C ABI for one Strategy quote signal, a fresh
helper process per evaluation, exact artifact checks, and a durable Strategy
rollout ledger. The host retains the economic decision. These are valuable
domain implementations, but the exported symbol, helper wire reply, artifact
validation, and staged policy are all tied to Strategy. A second domain cannot
reuse a Runtime plugin contract without copying that code and its failure
rules. The initial implementation now exports a common plugin ABI and process
runner, but no common durable rollout approval or promotion interface.

## Runtime boundary

Introduce a versioned C descriptor ABI with a fixed header: ABI major/minor,
table byte size, capability identifier, input/output byte bounds, and a
function pointer that evaluates one immutable input into caller-owned output.
The query symbol and descriptor validation are shared by the Runtime SDK.
No C++ object, allocator, exception, callback, or file descriptor crosses the
ABI. Unknown capabilities, shortened tables, unexpected output length, and
unknown status values fail closed. Domain adapters define their own payload
schemas and semantic validation; a generic loader must never interpret a
Strategy quote or an economic command.

The host invokes operator-trusted native code only in a fresh helper process with a
monotonic deadline, bounded response, closed inherited descriptors, and an
empty environment. Artifact identity is pinned to an operator-approved
SHA-256 digest and checked around loading and evaluation. A failed helper
produces Unavailable, never an affirmative candidate. Runtime exposes the
transport and lifecycle result; the domain owner decides whether an
Unavailable result means shadow comparison, canary veto, or admission stop.
This is crash and deadline isolation, not an OS sandbox. The module and its
dependencies retain the host user's file and network permissions; deployment
ownership and directory control are prerequisites for authoritative use.

## Compatibility and rollout

Keep `gtrader_quote_signal_query_v1` and existing GPR1/GPA1/GQP1 records
readable. Add a Strategy adapter to the common ABI and verify equivalent
signal results and failure behavior against the existing fixture matrix.
Do not reinterpret old ledger bytes as a new ABI. A new approval record must
bind capability, ABI version, helper and module digests, configuration, cohort,
and effective source sequence. Updates are immutable generations selected at
controlled restart. Shadow observes; canary can only veto; promotion requires
domain-owned durable proof at each effect boundary. Rollback affects future
sequences, while historical proofs remain verifiable.

Demonstrate Runtime reuse with a second offline domain adapter and its own
payload schema. Its tests must prove that a valid plugin for one capability
cannot be loaded for another, and that crash, timeout, digest mismatch, and
rollback cannot silently grant authority. Neither adapter may execute plugin
code in an owner hot path.

The first two adapters are deliberately non-authoritative. Strategy compares
the common ABI quote result with the existing quote ABI but keeps the old
GPR1/GPA1/GQP1 rollout route intact. MarketReference evaluates only a verified
current GRF1 cut for an operator review flag. It checks the cut before and
after helper evaluation and never publishes or replaces a reference. These
adapters prove the shared process and capability boundary; a future approval
format must bind the ABI and capability before either result can enter an
authoritative Canary or Promotion stage.
Both offline adapters now require module and helper digests and reject a
mismatch. Their helper check remains a pre-spawn path check with the race
described below.

## Approval version boundary

GPR1/GPA1 approvals and GQP1 promotion proofs name the legacy Strategy quote
ABI. Their bytes and interpretation stay fixed. The common ABI needs a new
versioned approval family; a GPR1 approval must never select a common ABI
module merely because its module digest happens to match. The new approval
must bind a domain-specific scope, capability, ABI major/minor, complete
input/output schema versions and bounds, module and helper SHA-256 digests,
configuration digest, cohort, effective source sequence, and monotonically
increasing generation. A host must verify both executable bytes and module
bytes before running a selected generation. A failed or missing verification
leaves the generation unavailable.

The current `PluginProcessV1::run_pinned` checks helper bytes before spawn,
but `posix_spawn` resolves its path later. That check alone does not close a
path replacement race. An authoritative approval route needs an immutable
deployment location or a platform-specific execute-by-verified-handle
mechanism with a demonstrated no-replacement test before activation.

The common Runtime now defines a `PluginRolloutManifestV1` transition model.
It binds capability, ABI and payload schemas, byte bounds, domain scope,
module/helper/configuration digests, cohort and effective source sequence.
The first generation is Shadow; later generations may move through
CanaryVetoOnly and PromotionCandidate, then Rollback. A new artifact cycle
starts only after Rollback. Runtime's PromotionCandidate is a selection label,
not permission to emit an economic effect; a domain proof remains required.
The model now has a distinct GPA2 fixed record and one-time write-protected file
publication. Recovery takes an explicit ordered list of approval paths at
controlled restart, validates each record and transition, and binds each
generation to the preceding file's SHA-256. A duplicate path, altered bytes,
changed permissions, broken predecessor digest or wrong domain scope fails
closed. This is a local offline approval chain only. Strategy and
MarketReference adapters consume it for bounded offline evaluation but reject
PromotionCandidate, and it does not close the helper path replacement window.
The file owner can still change permissions or replace a path, so approval
bytes must be reverified at use and deployment ownership must be constrained
before any authoritative stage.
`ApprovedPluginSessionV1` uses a caller-supplied GPA2 path list for offline
activation, verifies the selected helper and module digests at load, verifies
the current approval list before and after each evaluation, and
enforces its stage's source-sequence cohort. A later approval is selected only
by constructing a new session at controlled restart after the old worker has
quiesced. A stale session cannot discover a later rollback by itself; this is
another reason the session remains non-authoritative until domain lifecycle
integration is complete.
For PromotionCandidate, activation and each evaluation also require a
non-root process and root-owned, non-symlink helper, module and GPA2 approval
paths, with every ancestor free of group/world write permission and
inaccessible for writing by the process user. This blocks user-owned
deployment and approval paths at the activation and evaluation boundaries;
it does not supply a domain effect proof or protect against a privileged
operator replacing an artifact after the check.
The publisher creates GPA2 files with mode `0400`. An operator deployment
must install the exact verified bytes under the root-owned path and grant
the non-root runtime read access without write access, for example mode
`0444`. Hosted CI exercises this with a temporary root-owned helper, module
and three-generation GPA2 chain, then drops privileges for activation and
evaluation. Local non-privileged CTest does not exercise that positive path.
An approved evaluation can now return its exact GPA2 tip digest, selected
generation and source sequence alongside the payload. This is input to a
future Strategy-owned durable effect proof; the Runtime witness alone cannot
authorize a route, and the domain must re-read the approval at each effect
boundary.
The Strategy comparison adapter exposes that witness only for an approved
GPA2 session and only after its exact quote source and configuration match.
Legacy GPR1/GPA1/GQP1 and the current economic route do not consume it yet.
Strategy computes its scope digest from QuoteSource, venue and instrument,
and its configuration digest from the complete intent configuration.
MarketReference computes its scope digest from tenant, account, book, venue
and instrument, and its configuration digest also includes the review scale.
Each encoding has its own domain/version prefix. Both adapters require the
computed digests to match GPA2 before an offline session loads.

Publishing an approval is separate from activating it. Activation occurs only
at a controlled restart against an exact durable approval cut. Later
generations cannot rewrite earlier selections; rollback is a new generation
for future source sequences. The domain owner records the exact approval cut
and chosen generation in any promotion proof. Restart and replay reject a
proof whose approval cut, capability, ABI, schemas, helper or module digest
does not match. MarketReference may use the same approval lifecycle for
advisory evaluation, but its approval cannot confer Strategy or execution
authority. Until GQP2 and its effect-boundary proof check are implemented,
both common ABI adapters remain offline comparison/advisory paths.

## Strategy effect proof for common ABI promotion

Use a new `GQP2` Strategy journal and proof type. Preserve every GQP1 byte and
reader rule. A GQP2 header binds the exact QD1 file identity and header,
Strategy scope and complete configuration digest, common ABI capability and
schema, helper and module digests, and the selected GPA2 generation and tip
digest. Each committed outcome binds the QD1 index and frame CRC, quote
sequence and evaluation time, the plugin signal, and the exact derived intent
or no-signal result. GQP2 is appended and synced only after QD1 has a verified
durable record and the approved plugin evaluation witness matches that quote.
An uncertain GQP2 append leaves the candidate unavailable until recovery;
neither a helper reply nor a Runtime witness alone is a route proof.

The Strategy worker selects a GPA2 cut only at a controlled restart. It
quiesces its quote producer and owner loop, accounts for every accepted quote,
joins the durable worker, and recovers QD1 and GQP2 before enabling a new
generation. Shadow observes and CanaryVetoOnly only vetoes. On
PromotionCandidate, the worker derives a candidate from the verified QD1
record and approved common ABI signal, appends GQP2, and returns a typed
receipt only after its exact committed prefix has been reread. A rollback is
a later GPA2 generation for future source sequences. Existing GQP2 outcomes
remain historical evidence, but cannot authorize a new sequence after the
rollback boundary.
An accepted QD1 quote without a committed GQP2 outcome after a crash is
Unresolved. Recovery does not rerun native plugin code automatically: it
leaves that quote unavailable for a new route until an explicit recovery
operation can prove the same GPA2 cut and deterministic output. This prevents
an unrecorded helper result from being invented on restart.

Rollback publication must follow a quiesced GQP2 writer and a durable
`GQF2` rollback fence that binds the prior and rollback GPA2 tip digests to
the exact GQP2 device, inode, byte length and prefix SHA-256. The rollback
fence is installed at an operator-owned, read-only path under the same
deployment rule as GPA2. The rollback generation is not activated without
this fence. A GQP2 candidate committed
inside the fenced prefix and selected by the prior PromotionCandidate cut
may reach Ready or Claim after rollback; no GQP2 record outside that prefix
may do so. Historical inspection can still read later files but cannot
create an economic route from them.
Runtime can recover the full operator-owned GPA2 chain and return the exact
historical PromotionCandidate and current tip for a source sequence. This
selection witness does not check GQP2 or GQF2 and cannot authorize a route
by itself.

At each Ready and Claim economic admission boundary, the domain route rereads
the QD1 and GQP2 prefixes and the current GPA2 chain. It checks the exact
selected generation for the quote sequence, all header digests and ABI/schema
fields, frame CRCs, source/configuration scope, derived intent semantics, and
that the receipt names the same stable candidate. A later rollback may retain
historical proof only when the selected historical GPA2 prefix is still an
exact predecessor of the currently verified chain. A changed or unavailable
approval, QD1, GQP2, helper, or module fails closed. Common ABI results never
enter the legacy GQP1 gate by type conversion.
The GRC2/GRO2 economic route uses a new V6 persisted Ready/Claim binding.
Its fixed layout keeps the existing proof fingerprint slot, but V6 assigns it
to the GQP2 proof and cannot decode it as a GQP1 fingerprint. Ready and Claim
must reread the exact same QD1/GQP2 candidate pair and compare the persisted
V6 fingerprint, candidate identity and rollback fence if present. Older V5
records and their GQP1 interpretation remain unchanged.
V6 must have its own branch in the GRO2 codec, WAL recovery, GRC2 Ready and
Claim paths; field 47 must never flow through the V5 promoted proof type.
After rollback, every Ready and Claim revalidates the exact GQF2 fence, and
a missing or mismatched fence rejects the route.

Acceptance includes fault injection for lost GQP2 sync, truncated or replaced
journal paths, duplicated/conflicting quote sequences, changed GPA2 predecessor
bytes, restart with an unresolved accepted quote, rollback before Ready and
between Ready and Claim, and a wrong-capability plugin. The offline GRC2
route must repeat its exact pair check at Ready and Claim. Debug/Release CI on
hosted Linux/macOS and local macOS are required; physical independent hosts
remain deferred.

## Acceptance evidence

1. Standalone installed Runtime consumer loads two distinct capabilities on
   Linux and macOS; ABI mismatch and wrong-capability fixtures fail closed.
2. Strategy adapter matches its current offline fixture outcomes, including
   restart, shadow, canary veto, promotion proof, and rollback.
3. A second domain adapter exercises the same helper and artifact lifecycle
   without inheriting Strategy's payload or authority policy.
4. Exact-head Debug/Release CI passes on hosted Linux and macOS. Independent
   physical-host validation remains deferred until the operator supplies the
   hosts.
