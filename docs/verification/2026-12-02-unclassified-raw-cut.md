# Unclassified Ingress raw cut

This offline slice adds `validated_unclassified_raw_cut()` for a trailing GTW V7 report. It returns the stream, WAL device/inode, event identity, sequence, exact byte length, whole-prefix CRC and V7 frame CRC. The method rereads the currently named WAL under its writer descriptor or a nonblocking read lock. It checks the complete file length, exact V7 bytes and stable file identity before returning evidence. A same-content pathname replacement or in-place byte change returns unavailable.

The cut is evidence for explicit reconciliation, not economic authorization or a complete source checkpoint. The Journal remains unhealthy on a recovered bare V7; it exposes no Fact Ledger or classified prefix cut. A future reconciliation protocol must bind a verified GRO2 Unknown plan and manifest/registry authority to this cut before appending a durable classification marker. This slice does not promote V7 or certify Risk, Position, or Settlement completeness.

Local macOS Debug targeted `execution_ingress_journal_v1` passed 1/1 after the final source change. The test checks live and restarted V7 evidence, same-content WAL replacement, and in-place mutation. Cross-platform CI and broader integration remain pending on the PR.
