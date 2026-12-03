# Quorum simulated effect authority verification

Branch: `codex/quorum-effect-authority-20261204` (pre-merge evidence). Scope:
offline simulated effects only. This record is updated as gates complete.

## Source and local protocol evidence

- The typed in-memory transactional backend and strict etcd v3 gateway codec
  pass their targeted Debug tests. Cases include dual-term fencing before
  deduplication, immutable replay/conflict, lost grant response, malformed
  success/failure responses, fixed-revision paginated snapshot, truncated
  snapshot rejection, retained high-water rollback rejection, durable witness
  torn-tail rejection, genesis deletion/replacement rejection and witness
  failure after an uncertain effect commit.
- Full local macOS Debug and Release builds completed, and each configuration
  passed CTest 139/139. The final additional genesis deletion/replacement
  regression was rebuilt and run separately in both configurations after
  those full suites.
- The local real-etcd integration used v3.6.17 on three loopback members,
  cluster ID `11223416475070993864`, endpoints `127.0.0.1:32379`, `:32381`,
  `:32383`. It passed separate receiver and writer process restarts, separate
  actor witness files, both term rotations, operation replay, one-record
  snapshot pages and two-process CAS races in both grants.
- The interactive quorum-loss probe stopped two members after `READY` and
  observed `OUTAGE`, with no Applied result. After restarting the same two
  data directories and confirming all three endpoints healthy, the same
  operation ID reached `RESTORED` and the probe exited zero.
- A separate leader-stop experiment stopped the initial leader on `:32379`.
  Members `:32381` and `:32383` elected a leader and passed `endpoint health`;
  the full forked integration executable exited zero using those surviving
  endpoints. Restarting `:32379` with its original data directory restored
  three healthy endpoints.
- An independent read-only review found and rechecked fixes for historical
  Range headers incorrectly advancing the rollback witness and for uncertain
  initialization after a lost response. It found no remaining Critical or
  Important issue in the updated paths. Release test targets retain assertions
  via `-UNDEBUG` on supported GNU/Clang toolchains.

## Open gates and limits

- Hosted exact HEAD four-matrix CI, merge and post-merge main CI remain to be
  recorded.
- The host-local witness detects a retained high-water revision against a
  lower etcd response. It cannot detect rollback when the witness is absent
  or rolled back with the cluster. Operational reconciliation and a fresh
  namespace are required after a same-cluster snapshot restore.
- No external effect sink is transactional with etcd. The test exercised
  local forked processes, not two independent macOS/Linux hosts. Physical
  host exercise is deferred until the user reports them ready.
