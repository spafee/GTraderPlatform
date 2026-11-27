# Simulated source retirement transition plan

**Goal:** Publish and recover a durable local retirement barrier for one closed simulated producer epoch. A successor manifest may mark the old WAL as retained history only after that barrier survives restart and both consumer checkpoints verify against the same source cut.

**Boundary:** The old GTS1 registration and WAL remain present and readable. No venue ACK, physical deletion, external producer finality, or live trading claim follows from this protocol. A successor epoch can still correct old executions; such a correction invalidates the old complete consumer cut until OMS, Risk and Position advance.

## Contract

1. Snapshot the full GTS1 membership and every registered WAL identity, byte cut, raw durable sequence and classified sequence. Require exact membership and watermarks during publication. The retiring source has no gap and both sequences equal the terminal sequence.
2. Require the GTT1 candidate to match the retiring WAL and the GTP1 producer close to match the candidate. Reopen these files on recovery. A later append through direct ingress must invalidate the barrier.
3. Capture Risk GRC1 and Position GPC2 checkpoint file identities and committed byte cuts after their existing `verify` methods succeed against the same predecessor manifest, registry, OMS and correction evidence. Recheck those methods and all captured cuts immediately before and after transition fsync.
4. Write a new immutable, versioned transition frame with length, CRC and commit marker. It binds predecessor GTM3, GTS1 cut, full WAL cuts, terminal evidence, OMS and both consumer checkpoint cuts. Fsync file and parent directory. An uncertain write returns unavailable; recovery may accept only the exact surviving valid frame and bound evidence.
5. Add a successor manifest format with explicit active and retired-history sets and a bound transition identity. Recovery validates predecessor lineage, retained WAL identity and terminal sequence. Origin rebuild still reads retained history; skipping it requires a later materialized baseline contract. A correction from a new active epoch reopens retained history and requires new durable consumer cuts.

## Implementation order

1. Add read-only durable cut accessors for GRC1, GPC2, GTT1 and GTP1 as needed; prove they fail closed for replacement or changed complete frames.
   Risk and Position must attest the same opened WAL set. Position's default
   rebuild acquires WAL locks itself, so add a caller-owned-source overload and
   validate every supplied stream against GTS1 before using it. Applied
   corrections also require a shared opened GTC2/GTR2 view before the full
   retirement frame can certify a corrected stream.
2. Implement the transition frame and recovery validation with two-source offline fixtures. Inject registration, WAL append, file replacement, checkpoint lag, pending correction and fsync uncertainty.
3. Implement active/retired manifest lineage and its source-opening API. Keep legacy GTM2/GTM3 additive APIs unchanged.
4. Test crash and restart after each durable step, successor active append/additive generation, and a late cross-source correction. Run full local Debug/Release CTest, read-only review, exact-head Ubuntu/macOS Debug/Release CI and post-merge main CI.

**Acceptance:** A recovered successor reports `RetiredHistory` only with the validated transition and retained historical WAL. A missing or stale prerequisite reports `Unavailable` with the offending source. All four CI jobs pass on the exact reviewed head and on the merged main commit.
