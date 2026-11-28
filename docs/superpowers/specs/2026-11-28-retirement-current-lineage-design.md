# Current source view after a retained-history transition

## Purpose

ADR-0017 requires a later additive source generation to preserve an earlier
retirement cut while every currently registered source participates in both
Risk and Position completeness checks. GTM4 currently rejects a newly
registered source when recovering the old frame. This work extends the
offline reader to validate the old cut as history and the new generation as
the current complete source set. It does not delete or skip the old WAL.

## Authority and contract

- GTRT1 remains the historical terminal/consumer barrier. GTM4 remains the
  immutable `Active`/`RetiredHistory` classification for its original member
  set. Later registration never rewrites either frame. A bound GTM4 device,
  inode, length and CRC cut must be recovered from a later durable lineage
  anchor; path-only discovery is inspection and cannot reject an identical
  copy on a new inode.
- GTS1 prefix verification proves the original ordered registrations and
  device/inode identities remain intact. The old retired WAL, terminal,
  producer close, GTRT1 and GTM4 frame must remain exact. Old GTM4 OMS/Risk
  file cuts may be prefix cuts after valid append, but their recorded bytes
  and device/inode must still match. Historical proof alone never certifies a
  current consumer read.
- A later GTM3 additive generation is accepted only if its validated lineage
  includes the original GTM3 predecessor and its required source set equals
  the current registry, including the retained old source. Every new source is
  `Active`; the one historically retired stream is `RetiredHistory` only while
  both historical and current checks hold.
- The current read pins the local retirement publication fence, verifies the
  historical prefix and current GTM3 lineage, then captures a current
  `RetirementReadinessV1` cut using the latest manifest, all opened journals,
  current OMS/Risk and both current consumer checkpoints. It rebuilds
  Position from all sources (including old history), reads Risk for the
  requested scope, and rechecks the cut before returning. A missing or stale
  source/checkpoint, new registration, changed current file, invalid
  correction or predecessor substitution returns unavailable; no partial
  quantity is exposed.
- The result includes the old GTM4 file cut and current manifest cut, plus
  existing Risk and Position checkpoint cuts. It is a local, per-scope read,
  not a cross-host snapshot or a general OMS/Risk/Position balance equation.

GTM5 durably binds the retired GTM4 file cut and the current GTM3 generation
cut. After a process restart, the reader recovers GTM5 and reopens GTM4 with
its recorded file identity before serving the combined view. A caller that
already has a GTM5 file cut can also bind the GTM5 recovery to that cut;
first discovery of GTM5 by path alone cannot reject an identical replacement
of GTM5 itself on a new inode.

## Acceptance

1. Publish GTM3 generation N, GTRT1 and GTM4 for two sources. Register a
   third source, publish GTM3 N+2 through `publish_next`, recover the new
   generation, reopen Risk against it and capture new Risk/Position consumer
   checkpoints. The old retired source stays in the complete source list.
2. With a nonzero old fill and new active-source event, restart and read the
   combined Position/Risk cut from current sources. The old GTM4 frame and
   terminal remain unchanged. A late correction against old history requires
   new OMS and both consumer checkpoints before a complete read resumes.
3. Reject missing/replaced old WAL or GTM4/GTRT1, invalid prior GTM3, an
   unlineaged new manifest, missing new source, stale checkpoint, mutated
   saved OMS/Risk prefix and a registry membership change during read.
4. Run exact-head macOS/Linux Debug/Release CI and review before merge. Keep
   all effects simulated/offline; do not advance venue ACK or remove WAL.

## Limits

The GTS1 and publication fence are cooperative local mechanisms. The current
view still opens retained history for origin rebuild. No materialized
baseline, physical deletion, cross-host fencing or real venue terminal
attestation is claimed.
