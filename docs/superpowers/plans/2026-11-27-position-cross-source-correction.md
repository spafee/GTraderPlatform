# Cross-source Position correction projection plan

**Goal:** Rebuild a complete offline Position lot projection when a correction in a successor ingress epoch targets an execution retained in an older source.

**Boundary:** The manifest must still require both registered WALs. This slice does not retire sources, certify cash or PnL, or publish a durable Position checkpoint.

**Design:** Keep the original trade in its registered source and the raw correction in its own registered source. Use the GTR2 binding to locate the original source, validate the raw GTW6 classification, exact GTC2 record, durable GTR2 reconciliation and OMS result, then apply the corrected effective lots to the original trade contribution. Keep all source identities and watermarks in the snapshot token. Reject missing, duplicated, changed, or unreconciled evidence.

**Tests:** A two-source old/new epoch Reverse scenario must first fail under the current projection. After implementation it must project the old trade to zero, retain independent new-source fills, and survive restart. Reject missing old source, wrong target identity, missing GTR2 or GTC2, pending classification, and replaced files. Run full macOS Debug/Release CTest, review, exact-head four-matrix CI and post-merge main CI.

**Implementation:** Extend the manifest-backed V2 rebuild with a target-source lookup and a checked cross-source projection path. Reuse the existing single-correction chain and OMS verification; do not clone a second correction ledger or weaken same-source checks. Keep token semantics explicit until GPC2 adds full durable lineage.
