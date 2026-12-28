# Quorum simulated effect authority (offline only)

`gtrader_manual_etcd_quorum_fence_v1` is an opt-in integration executable. It
uses three existing local etcd v3 endpoints and forks separate receiver and
writer processes. It creates a fresh namespace and local `GQW2` actor witness
files for each run, then verifies receiver promotion, writer rotation, stale
token rejection, immutable replay, fixed-revision paginated snapshots and CAS
races. It never submits a trading order.

## Local run

Build from the repository root with a C++20 compiler, CMake and libcurl
development files and the platform SHA-256 backend:

```sh
cmake -S . -B /tmp/gtrader-quorum-debug -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build /tmp/gtrader-quorum-debug --target \
  gtrader_simulated_quorum_fence_v1_test \
  gtrader_simulated_etcd_gateway_txn_v1_test \
  gtrader_manual_etcd_quorum_fence_v1 -j4
ctest --test-dir /tmp/gtrader-quorum-debug --output-on-failure \
  -R '^simulated_(quorum_fence|etcd_gateway_txn)_v1$'
```

Use a disposable, isolated three-member etcd v3.6.17 cluster on loopback.
Record its actual cluster ID from `etcdctl endpoint status -w json`; do not
reuse a production endpoint, credentials or data directory. Example client
endpoints are `http://127.0.0.1:32379`, `:32381` and `:32383`. The executable
accepts plaintext only for these explicit loopback addresses:

```sh
/tmp/gtrader-quorum-debug/gtrader_manual_etcd_quorum_fence_v1 \
  "$cluster_id" \
  http://127.0.0.1:32379 \
  http://127.0.0.1:32381 \
  http://127.0.0.1:32383
```

For the quorum-loss probe, add `--quorum-probe`. Wait for `READY`; stop two
members of **that disposable cluster**, then send one newline. The program
must print `OUTAGE`, never `Applied`. Restart those two members with their
original data directories, check all three endpoints healthy, then send a
second newline. `RESTORED` and exit status zero verify that the same operation
ID can be applied or reconciled after quorum recovery. The probe does not
decide whether the initial uncertain transaction committed; the immutable
operation key and Txn result settle that question.

The general network transport uses HTTPS with verified peers by default and
supports an explicit CA bundle, client certificate/key and etcd auth token.
`allow_insecure_loopback` exists solely for this local experiment. Do not
disable TLS for a remote host. The client never uses Watch or a cached state
as an effect commit decision.

## Actor recovery and rollback

One actor retains its own absolute `GQW2` witness path across restarts. Load
that file before constructing a recovered actor, and pass its append callback
to every state-changing operation. A missing or malformed witness, wrong
namespace/scope/cluster ID, lower etcd revision or changed genesis stops the
actor. Keep witness files and etcd data for audit until the experiment has
been reconciled. A new actor with no retained witness cannot independently
detect a same-cluster snapshot rollback. Such restore requires a new
namespace and explicit reconciliation before service resumes.

GFE1 v2 is a separate local authority. Its file is never a replica of this
etcd effect set. Moving an experiment between them requires stopping writes,
comparing every acknowledged effect and starting a new namespace/scope; no
automatic cutover or token reuse is implemented. Real external effects need
their own durable commit-boundary fencing and reconciliation. Independent
physical macOS/Linux host validation is deferred until those hosts are ready.

The vendored JSON header is nlohmann/json v3.12.0, from the official single
header release (SHA-256
`aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63`),
with its MIT license at `third_party/nlohmann/LICENSE.MIT`.
