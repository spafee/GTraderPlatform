# Materialized retired-history baseline for local offline consumers

## Requirement and boundary

ADR-0017 permits skipping a retired Ingress WAL only after both consumers
recover a durable materialized baseline that binds the retired evidence and
proves the same economic state. The old WAL stays retained for explicit
full-origin rebuild. This is offline recovery, not physical deletion, a venue
terminal fact, live order authorization or a production retention policy.
An invalid baseline returns unavailable, never a partial or zero result.

## Dependency and durable artifacts

`source_retirement` depends on Risk and Position. Neither consumer may
depend on a baseline implementation owned by `source_retirement`.

1. `execution_flow` owns immutable **GHA1 covered-prefix fact archive**.
   It records the exact GTS1/GTM3 publication cut and each registered
   source's raw/classified prefix, without declaring any source retired.
   GHB1's verified lineage later binds one archived source to its exact
   retired terminal cut. GHA1's bounded, canonical fact set covers every
   registered source through its marks, including active-epoch corrections
   of retired executions. It
   copies all fields required for GRK, OMS and Position replay: scoped source
   and execution keys, raw
   sequence, trade and cancel fields, correction revisions and predecessor
   links, classifications and existing journal binding fields. Recovery
   checks uniqueness, order, revision continuity and ranges. Totals alone
   cannot validate replay or later duplicate identities.
2. `execution_flow` also owns the **GHB1 core codec and verifier**, using
   neutral records for source cuts, OMS/GRK cuts, Position lots and Risk
   liabilities. It must not import Risk, Position or source_retirement.
   `source_retirement` coordinates publication from concrete consumers,
   converts their snapshots into these neutral records and checks the
   recovered GHB1. GHB1 binds the exact retired source/terminal cut, GTM4
   historical prefix, current GTM5, GHA1,
   exact GRCP1/GPC2 publication cuts, OMS/GRK/correction cuts and covered
   source watermarks.
3. A value-only `HistoricalBaselineReferenceV1` in `execution_flow`
   carries GHA1/GHB1 paths, versions and expected self cuts. Risk, Position
   and source readers call the shared lower-level GHB1 verifier and then
   validate their own domain evidence. The caller-provided reference is
   never proof by itself; no protocol parser is duplicated in consumers.
   The verifier first recovers `RetiredLineageProofV1`, a lower-level pure
   evidence component that parses and verifies GTRT1, GTM4 and GTM5
   predecessor frames, source roles, retained terminal cut, GTS1/GTM3
   ancestry and additive current membership against GHA1 and current
   registrations. Extract their wire codec and semantic lineage checks
   from `source_retirement` into `execution_flow`; higher-level
   `source_retirement` wrappers retain Risk/Position publication checks.
   Risk and Position independently recover this proof through the shared
   verifier; neither trusts a caller assertion of a retired role.
4. Successor **GRCP2** and **GPC3** checkpoint records bind the exact GHB1
   self cut, prior checkpoint prefix and current active source cut. Existing
   GRCP1/GPC2 remain readable on the origin path; their verifiers currently
   recompute from old WAL and cannot serve as fast-path checkpoints.

There is no lineage cycle. Original GTM5/GRCP1/GPC2 exist first, GHA1/GHB1
bind them, then GRCP2/GPC3 bind GHB1. GTM5 does not bind GHB1. First GHB1
path discovery validates all predecessors. Persisted consumers demand its
exact self cut including device/inode. Replacement uses a new path and new
successor checkpoints; the old baseline is never edited.

## Publication and durability

Under the cooperative retirement fence, open every source and verify GTM4,
GTM5, OMS, GRK, correction evidence and both checkpoints. Reject unclassified
GTW6 and unmatched consumer entries. Build GHA1 from the retained Ingress
and each active Ingress through an exact cut, including corrections and
their GTC2/OMS/GRK evidence. Rebuild Risk/OMS and Position independently
from origin; compare their derived liabilities, lots and identities to
GHB1's proposed neutral records. GRCP1/GPC2 validate the *input cuts* of
those replays; GRCP1 does not itself store liabilities or execution sets.
Capture retired terminal and active watermarks before publishing GHB1.

GHA1 and GHB1 use bounded versioned frames, CRC, a separately durable seal,
no-follow exclusive creation, and file plus parent fsync. Any write/fsync
error returns no success. Restart accepts only a complete, valid seal;
torn first frames, corrupt frames and conflicting existing paths fail
closed. Recheck every mutable input and watermark after sealing and before
returning success. Consumers also revalidate active raw evidence at every
read/write gate because external producers can race the cooperative fence.
For each active stream included in GHA1, record path, device/inode, raw WAL
prefix byte length and CRC, classified sequence and classification prefix
cut. On every baseline restart/read/write gate, open the active WAL and
compare actual prefix bytes and classification facts to those cuts before
scanning the suffix. Missing, replaced or changed prefix rejects even if
its high-water sequence is unchanged. Appends may extend only that exact
prefix. GHA1 must also prove that each raw sequence watermark ends at the
record boundary named by its byte cut; a CRC and a numeric watermark checked
separately do not establish that correspondence.

## Consumer recovery and current reads

The origin path remains unchanged. The opt-in path checks old WAL identity
and captured metadata without opening an old Ingress descriptor or parsing
old records. Missing, replaced or changed old WAL makes fast recovery
unavailable until a separate retention contract exists. Open and fully scan
every active stream against the complete current additive GTM3/GTS1 set.

Risk replays complete GRK/OMS command/result journals. Bindings through the
GHA1 covered prefix are checked against verified archive facts; later
bindings use active Ingress suffixes.
Refactor the internal replay verifier to accept a verified fact and stream,
while public live `consume_fill` still requires Ingress. Constructor,
correction discovery, admission, route and checkpoint gates all require
baseline-aware source checks; changing only recovery is insufficient.

Position starts from verified GHB1 lots and execution identities, then
applies active facts strictly after baseline watermarks, rejecting duplicates
against the archive. Risk and Position verify GRCP2/GPC3 at one GHB1 and
active cut.
CurrentRetirementView and GTM5 require baseline-aware historical prefix
reads without an old `ExecutionIngressJournal` pointer. The exact retired
cut stays fixed. Later valid active appends and additive manifest generations
are allowed after full active scan and successor checkpoint advance; they
do not mutate GHB1. A combined read checks Risk, Position, manifest, source
watermarks and successor cuts at one fenced cut or returns unavailable.

## Late correction

Scan raw active GTW6 before and after classification. A raw correction
targeting an archived execution invalidates the GHB1 fast path immediately,
even before GTC2 exists. It remains unavailable through GTC2, OMS, GRK and
Position skew, and after their reconciliation: the old baseline describes
the previous state. Reopen retained history and every active prefix,
reconcile once, publish a new GHA1/GHB1 pair covering the correction and
all active sources through newly captured watermarks at new paths, then
advance GRCP2/GPC3. Suffix replay begins *after* those watermarks, so the
correction cannot be counted twice. An unchanged baseline cannot release
Risk capacity, admit, route or return a current quantity.

## Acceptance

1. Restart Risk and Position from GHB1 plus active sources with an
   instrumented prohibition on opening retired Ingress. Compare exact
   liabilities, lots and identities with origin rebuild; repeat after
   active append and checkpoint advance.
2. Reject missing/replaced/corrupt GHA1/GHB1, predecessor GTM4/GTM5,
   GRCP1/GPC2, OMS/GRK, active WAL, changed old WAL identity/metadata,
   duplicate identities, unclassified active raw events and cut skew.
   Return unavailable, never zero.
3. Inject a raw late correction of old history. Prove invalidation before
   classification, after GTC2 and during OMS/Risk/Position skew. Resume
   only with a new archive, baseline and successor checkpoints.
4. Inject write/fsync/seal faults, including survival and loss branches;
   verify no baseline path mutates or deletes old WAL.
5. Run local macOS Debug/Release CTest, exact-head four-matrix CI,
   independent review, authorized merge and post-merge main CI.

## Rollout

Implement archive, combined baseline, consumer paths and successor formats
in reviewable slices. A partial slice never claims old WAL may be skipped.
