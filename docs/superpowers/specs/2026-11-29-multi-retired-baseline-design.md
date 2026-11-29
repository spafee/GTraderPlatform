# Cumulative materialized baseline for multiple retired sources

## Intent and authority

Issue #4 still needs an offline Risk and Position read after two or more
source retirements without opening any retired Ingress WAL. The existing
GHA1 archive covers all registered sources, but GTRT1/GTM4/GTM5,
`RetiredLineageProofV1`, GHB1, GRCP2 and GPC3 certify one retired source.
The current consumers also require `active_sources.size()+1` to equal the
registry size. Removing that count check alone would accept a missing source
without proving its terminal cut.

The retained WAL remains mandatory for explicit full-origin rebuilding and
for publishing a new cumulative baseline. This design does not authorize
physical deletion, live source termination, cross-host ownership or trading.
Any absent, stale, replaced, inconsistent or unclassified evidence returns
unavailable before Risk admission, route claim or quantity display.

## Versioned evidence chain

Keep the one-retirement formats readable. Every cumulative publication first
creates a fresh, full GHA1/GHB1 pair with the existing origin rebuild. The
new GHB2 frame is a compact cumulative endorsement, not a second copy of
GHB1's neutral Risk/Position payload. A value-only
`HistoricalBaselineReferenceV2` binds the latest GHA1, latest GHB1 and GHB2
by exact path/version/file cut. GHB2 binds:

- Its own immutable file identity, length and CRC, a separately durable seal,
  the latest GHA1/GHB1 cuts, and the GTS1/GTM3 membership cut at publication.
- The preceding GHB1 or GHB2 by path, version and exact file cut. A GHB1
  predecessor establishes the first retired source; a GHB2 predecessor
  carries the established cumulative set. Predecessors are never edited.
- An operation tag. `Extend` adds exactly one distinct retired source and
  binds that source's new GTRT1/GTM4/GTM5 proof paths and exact cuts.
  `Refresh` preserves the retired set and adds no new retired source; it
  publishes a new full GHA1/GHB1 after a correction or changed consumer cut
  and binds the GTM5 cut used by that new GHB1.
  When the manifest generation changed, Refresh first publishes a fresh GTM5
  anchor for the latest retirement's unchanged GTM4 at the new manifest.
  Any other retired-set change is invalid. A GTM4 is evidence for its one
  newly retired source; it does not overwrite previously established roles.
- A canonical, sorted cumulative set of retired source stream identities,
  registered path/device/inode, terminal sequence, archive prefix cut and the
  retirement proof that established each role. No caller-supplied list can
  grant a retired role. Count is bounded by the registry's 256-source limit.
- The latest GHB1's neutral Risk liabilities, Position lots, identities and
  OMS/GRK/checkpoint cuts by exact GHB1 file cut, without re-encoding them.

The lower `execution_flow` verifier uses two phases. First it decodes and
validates every immutable predecessor frame, GHB1 seal, GTM4/GTM5/GTRT1
lineage and exact file cuts, deriving the cumulative role set without opening
an Ingress WAL. It does not call historical V1 dynamic recovery on an old
archive: that routine opens sources which were active then but retired later,
and old archive timestamps may predate their terminal append. Second, after
the whole role set is derived, it verifies the latest GHA1 and GHB1 against
the complete current roster. It checks every retired WAL using only `lstat`
identity, size and latest archived timestamps, and every active WAL by opening
and verifying its archived prefix and post-archive suffix. The publisher's
sealed GHB2 attests that the old archives and all source prefixes were fully
verified when each link was published; recovery checks their immutable
file cuts and the latest archive's terminal evidence, not stale dynamic
active-source checks from older links. A generalized GHB1 decoder must accept
this validated cumulative source context; the existing V1 recovery API keeps
its one-retired-source behavior.

For each retired stream, the latest archive's classified sequence and byte
cut must equal its terminal evidence. A later archived correction of an older
execution requires `Refresh` and a newly derived GHB1 payload; an old
baseline cannot become current by advancing checkpoints alone. Reject cycles,
duplicate retired streams, missing ancestors, changed source identity,
decreasing or changed terminal cuts, and any claimed membership not present
in the latest publication registry cut. Bound recursion and frame size.
Parse failures are unavailable.

## Publication

Under the local cooperative publication fence, verify the predecessor
baseline and all old retirements. `Extend` also validates one new
GTRT1/GTM4/GTM5 proof; `Refresh` keeps the old role set. During publication,
opening retained old WALs is permitted. Capture a fresh GHA1 archive over
every registered source through a single stable classified cut. Independently
rebuild Risk/OMS and Position from origin, publish a new complete GHB1 and
compare its neutral payload. Publish GHB2 only at a new path with no-follow
exclusive creation, prepared write/fsync, parent fsync, durable seal/fsync
and post-seal exact rechecks of
registry, manifest, source prefixes, checkpoints and consumer journals.
Failure can leave an immutable incomplete file; retry uses a new path.

## Recovery and consumer gates

Recovery reopens GHB2 and its predecessor chain by exact cuts. A retired
Ingress WAL is checked by `lstat` identity, size and captured timestamps
without opening its descriptor; each active source is opened, prefix-checked
against latest GHA1 and scanned after its archived watermark. The latest
GHA1 contains all archived facts, so Risk and Position derive the full state
once and apply each active suffix once. Neither consumer treats stored totals
as proof without replaying verified facts and OMS/GRK command bindings.

At publication, GHB2 binds an exact registry/manifest membership cut. On a
later read, additive descendant GTM3 generations and GTS1 registrations are
allowed, as in V1, only when the prior membership remains an exact prefix and
every newly registered source has an opened, classified active journal. Such
new sources start suffix replay from sequence zero. An unchanged GHB2 is not
permission to ignore a new source.

GRCP3 and GPC4 successor checkpoints bind the same GHB2 cut, exact active
source set/watermarks and their prior checkpoint cuts. The combined current
read holds one local publication fence and rechecks both consumers, GHB2,
manifest, registry, active WAL prefixes and journal cuts before returning.
All retired sources appear as `RetiredHistory`; all others must have a
verified active journal. Missing one side of the checkpoint pair returns
unavailable. The V1 recovery path stays explicit for one retired source.

## Acceptance

1. Two consecutive retirements, then an active append: restart Risk and
   Position without opening either retired WAL and compare full lots,
   identities, risk liabilities and combined source roles to full-origin
   reconstruction. Repeat after a third retirement.
2. Reject omitted/duplicated retired sources, changed terminal sequence,
   swapped or replaced GHB1/GHB2/GHA1/GTM4/GTM5, altered old WAL metadata,
   changed active prefix, unclassified active raw events, and one-sided
   consumer checkpoint advance. No unavailable result is represented as zero.
3. Add a new registered active source after GHB2 publication; accept its
   complete classified suffix from zero only after both consumer checkpoints
   advance, and reject missing, raw-pending or skewed source evidence.
4. Inject a late correction to an execution on the first retired source:
   old fast reads and admission fail immediately before classification and
   during partial reconciliation. Only a fresh archive, GHB2 and paired
   checkpoints restore the read; no fact is counted twice.
5. Inject prepared/seal/fsync failures and process restart; verify retained
   WALs are never modified or deleted by the baseline path.
6. Local macOS Debug/Release tests, accurate-head Ubuntu/macOS
   Debug/Release CI, independent review, authorized merge and post-merge
   main CI. The evidence remains simulation/offline only.
