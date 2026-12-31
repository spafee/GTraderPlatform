# GTraderRuntime SDK

GTraderRuntime 0.1.0 is a source and static-library preview of the C++20
Trading Runtime for Linux and macOS. The SDK can be built using just this
directory. It depends on the C++ standard library and the system thread
library. Authenticated TCP additionally uses CommonCrypto and Security.framework
on macOS or OpenSSL Crypto and `getrandom` on Linux.

On Linux x86-64, CMake uses the system libdeflate shared library for IEEE
CRC32 when its CMake package is available (Ubuntu `libdeflate-dev`). A
consumer of that installed SDK also needs the package. Set
`-DCMAKE_DISABLE_FIND_PACKAGE_libdeflate=ON` when building the SDK to use
the portable implementation. Both backends use the same journal bytes,
streaming state and per-frame and full-file checks.

The installed package includes `GTraderRuntimeBuildIdentity.txt`, exposed as
`GTraderRuntime_BUILD_IDENTITY`. It records the source revision and tracked
dirty state when Git metadata is available, compiler and target identity, build
configuration, and the compatibility policy. Source archives without Git
metadata report the corresponding source fields as `unknown`.

The CMake package accepts only the exact package version requested. This does
not promise C++ binary ABI stability: consumers should rebuild with a compatible
compiler and standard library for each SDK build. `GTRADER_PLUGIN_ABI_V1` is a
separate, explicitly versioned C plugin interface and does not establish ABI
stability for the C++ API or static library. The CPack SHA-256 sidecar identifies
the exact archive bytes independently of the source revision.

The installed API provides `EventEnvelopeV1`, `BoundedSpscQueueV1`, `FixedIndexV1`,
`InMemoryPartitionExecutorV1`, `InMemoryPartitionEventLoopV1`,
`HotPathIoScopeV1`, `SingleProducerAdmissionV1`, Journal File I/O and
framed replay, durable byte commit evidence, and the Runtime message framing
and stream port. `journal_commit_bytes_v1` reports `Durable` only after a full
write and successful file sync; any attempted write or sync failure returns
`Unknown` so the caller recovers before retrying an external effect. Calls
inside `HotPathIoScopeV1` are rejected before storage I/O. The caller still
owns writer serialization, path identity, frame validation, directory sync
and business ACK. The runtime leaves event meanings and business state to its
caller. POSIX retirement fencing and the simulated epoch
fence are internal to the platform build.

For an open descriptor, `journal_compare_range_v1` compares independent
expected bytes with the requested file range. It fills caller-owned scratch
space with positional reads, retries interruptions and continues short reads.
The two spans must be disjoint. A marked hot path, invalid range, incomplete
read or I/O error returns `Unavailable`. On `Different`, `matched_bytes` is the
relative offset of the first difference. On `Unavailable` it covers only
fully compared blocks. Empty input is a no-op on an allowed descriptor.
Only `Equal` covers the entire requested range. Optional timing covers only
comparisons and is reported only for `Equal`. The operation leaves the file
cursor unchanged. The caller must check file size, identity, consistency over
time and the authority of the expected bytes before publishing any result.

`verified_file_cut_v1` provides a stable regular-file identity and CRC32 cut
for checkpoint and manifest consumers. It rejects a final-component symlink,
follows parent-directory symlinks for compatibility with existing consumers,
checks that the pathname still names the opened inode, and compares file
identity, size, modification time and change time before and after reading.
Callers may request a prefix CRC while the full file remains subject to the
stability check, or require an expected device/inode/file-size tuple. This
evidence does not replace domain-specific checkpoint formats, writer
serialization, directory synchronization or recovery policy.

For cuts of at least 64 KiB the verifier requests one temporary 64 KiB heap
buffer per active scan. Smaller cuts and allocation failures use the existing
8 KiB stack buffer. No bytes persist between scans. Each call rereads the
entire requested range and computes the same IEEE CRC-32 in file order.

## Build and install

Use CMake 3.20 or later and a compiler with C++20 support. From this directory,
use a dedicated installation prefix for each configuration.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix /absolute/path/to/gtrader-runtime
```

## Create a release archive

```sh
cpack --config build/CPackConfig.cmake -C Release -B dist
```

The TGZ contains the SDK installation tree. CPack places its SHA-256 checksum
alongside the archive. Unpack it and use the extracted directory as the
package prefix.

## Consume the SDK

### Bounded in-memory operations

`FixedIndexV1<N>` maps a complete key of N unsigned 64-bit words to a slot.
Allocate it before starting the owner. A single owner can find and insert in
O(log n) worst-case time without allocating. A duplicate or full index rejects
insertion and preserves existing entries. A move transfers the nodes and
leaves an empty, zero-capacity source. Copying may allocate.
After an independent first key, a run with identical leading words and consecutive final words
supports direct lookup. Later irregular keys use an independent AVL tree.
For interleaved streams, `FixedIndexV1<N, true>` infers a positive stride
from the final words of the second and third keys. The leading words may
vary. Lookup uses the stride to select a candidate and compares all N words,
including any width and source information. The first deviation ends the
direct range permanently. No additional slots or storage are required.
The owner may call `warm_next()` when idle to touch the next reserved node
without inserting a key. Neither this hint nor reservation pins physical pages.

The bound consumer can inspect published queue entries with `peek(offset)`.
Zero refers to the current front. Unpublished reservations stay hidden.
Looking ahead leaves the head unchanged. Reacquire pointers after taking or
discarding an item. Neither an index entry nor a queue view proves delivery
or durable storage. Earlier 0.1.0 SDKs may lack these headers or methods.
Build the sample with `-DGTRADER_TEST_MEMORY_API=ON` to require both.

A consumer can link the installed target using its package prefix via
`-DCMAKE_PREFIX_PATH=/absolute/path/to/gtrader-runtime`.

```cmake
find_package(GTraderRuntime 0.1.0 EXACT CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE GTraderRuntime::runtime)
```

The SDK also exposes the same target when included with `add_subdirectory`.
Embedded builds skip SDK testing and installation by default. Parent projects
can opt in with `GTRADER_RUNTIME_BUILD_TESTS` and `GTRADER_RUNTIME_INSTALL`.
Build the application and the package for compatible architectures and with
compatible compiler and C++ standard-library settings. Rebuild consumers when
changing SDK versions. The preview version check requires an exact version
when the caller specifies one.

See [the sample consumer](tests/consumer/main.cpp) for a queue delivering an
event to a partition event loop. A CTest case installs the SDK, moves the
installation prefix, then builds and runs that consumer using the moved
package. A second test verifies the archive checksum, unpacks the SDK and
runs the same consumer against the extracted files. Both tests reject an
incompatible version and a missing package. They also check that exported
targets omit the source path. Both compare the relocated include tree with
the public headers in `runtime/include` by relative path and file content.
Missing, modified, linked or extra files, including private fencing headers,
fail verification before the sample consumer builds.
Platform CI builds and runs Strategy and execution owner tests against the
installed SDK on Linux and macOS in Debug and Release.

`TradingApplicationHostV1` manages one owner scheduler. `TradingApplicationHostGroupV1`
runs separate Hosts on fixed owner threads in one process. A controller
registers owner callbacks, starts the group and calls stop and finish.
Owner configuration registers application loops. A producer calls
`owner_accepting_submissions(index)` to observe completed group startup
and admission for its endpoint. While the group runs,
the controller can query `owner_has_faulted_partition(index)` to see whether an
owner has observed a partition fault. Healthy partitions continue to run.
Applications consume completions on their owner threads and confirm
producer quiescence before cleanup. The controller can stop and join a
single owner through `request_owner_stop(index)` and `finish_owner(index)`
while peers keep running. The terminal `owner_result(index)` is available
after that owner's join. The controller can restart that index with fresh
callbacks for the same partitions. Producers for a restarted owner use
`owner_submission_ticket(index)` from the controller and check
`owner_accepting_submissions(ticket)` before using their new endpoints.

The queue is volatile. Keep its producer and consumer bound to their
respective threads and stop both before destroying it. The partition owner
calls the event loop, whose completion and transition callbacks must be
nonblocking. Business-authoritative plugin rollout, persistent replay,
cross-host fencing and ABI stability remain outside the 0.1.0 SDK contract.

`plugin_abi_v1.h` is a preview, process-native C descriptor for a plugin
capability, byte bounds and one synchronous evaluation function. The C++
validator checks the exact version, table layout, capability and minimum
host-required bounds. This header alone does not load or isolate a module,
approve an artifact, or grant any business authority. Query and evaluation
must run in a supervised helper; domain owners still validate payloads and
decide what a result can authorize.
The installed `gtrader_plugin_helper_v1` exercises dynamic query ownership,
capability negotiation, bounded input/output and one evaluation in a child
process. It hashes the opened module before loading and after evaluation,
checking the caller's expected SHA-256 and the path's file identity. It is
not wired to a business owner: the expected digest still needs an independent
durable approval and rollout binding. The relocatable CMake package exposes
its path as `GTraderRuntime_PLUGIN_HELPER_V1`. If the system SHA-256 backend is
unavailable or disabled, evaluation fails closed.
`PluginProcessV1` supplies bounded host supervision: it rejects owner hot-path
calls, starts the helper with an empty
environment and closed inherited descriptors, bounds the read/wait phase by
a monotonic deadline, and terminates an unsuccessful child. The POSIX spawn
call itself is outside that deadline. It forwards the expected digest but
does not authenticate its approval. Current business adapters use it only for
offline comparison and advisory evaluation.
The helper process is not an OS sandbox: native modules retain the host user's
file and network permissions. Only operator-trusted modules should be loaded.
`DurablePluginApprovalV1` provides an offline GPA2 approval chain. Strategy and
MarketReference adapters can load Shadow, CanaryVetoOnly or Rollback for
offline evaluation; neither adapter activates PromotionCandidate or grants
business authority. The chain does not close the helper path replacement
window.
`ApprovedPluginSessionV1` activates an explicit GPA2 chain for an offline
worker. It checks scope, capability, schemas and configuration at load,
selects source sequences by cohort, and rechecks the exact chain before and
after evaluation. A new approval generation requires a controlled restart;
an already running session does not discover later rollback files on its own.
The returned bytes are a candidate payload, not a business decision.

`StreamMessagePortV1` adopts a connected Unix or TCP descriptor and makes it
nonblocking. A worker owns the port, buffers one message in each direction
and polls it outside the trading owner tick. Send completion confirms local
socket acceptance. The application supplies peer authentication and its own
business acknowledgement. The raw TCP port is for explicit offline fixtures.

`authenticate_tcp_client_v1` and `authenticate_tcp_server_v1` consume a
connected IPv4 or IPv6 TCP descriptor and require the same configured
tenant, partition, producer, kind, epoch and 32-byte source key. They perform
a bounded three-frame challenge/response on a worker before returning a
session. `AuthenticatedTcpSenderV1` and `AuthenticatedTcpReceiverV1` bind
each application frame to that session with an ordinal and HMAC-SHA-256.
The receiver rejects a wrong source, altered MAC or replay before exposing
the original borrowed message. The key is provisioned by the caller; this
SDK does not dial, listen, distribute keys or encrypt traffic. Local send
completion is not a business acknowledgement or cross-host fencing proof.
If the crypto backend is disabled, authentication fails closed.

`InProcessMessageBusV1` publishes the same message frame to fixed subscriptions
by tenant and message kind. Each subscription has one bound consumer and a
configured number of slots. If one matching subscription is full, the producer
can retry the whole publication after consumers free space. Consumers hold a
borrowed view until they discard the message.

`MessageBusSubscriptionV2` adds optional exact partition and producer selectors;
zero in either field means wildcard. V1 subscriptions retain their existing
layout and wildcard behavior. These selectors filter delivery but do not
authorize a business fact. `SourceBoundUnixReceiverV1` owns an AF_UNIX
connection and checks its peer UID/GID and configured envelope source before
returning a borrowed frame. A wrong source closes the connection. Shared
UID/GID processes can impersonate one another's source IDs, so independent
local authorities need distinct OS identities. The opt-in authenticated TCP
gate binds one configured source to a shared key; raw TCP remains unbound.
The sender must keep the connection open through receiver adoption; a peer
that disconnects before credentials can be verified is rejected.

### Offline owner replay

`owner_replay_v1.hpp` records one tenant, partition and generation. Assign a
scenario revision to the exact code, initial state, seed, configuration and
reference data. The caller is responsible for verifying those inputs and for
supplying an isolated simulation without external send capabilities.

Construct the recorder on the owner before starting the loop. Capture the
business clock once per delivery. Record the actual input and post-transition
observation inside the owner callback, including repeated deliveries. A single
archive consumer binds and takes records independently. A failed publication
invalidates the suffix beginning at first_loss. Check all return values.
After stopping the owner, retain its cut separately and drain before checking
coverage. The queue is volatile. A cut computed from the received row count
cannot detect a missing tail. No on-disk format or durability is implied.

OwnerReplayV1 validates an owned copy against the independent cut before
dispatch. Owner ordinals govern equal timestamps. Producer sequences cannot
order different producers. The first delivery per EventIdentityV1 calls
apply(event,input,clock). Repeats require duplicate(event,input,clock) and
verify the new time and observation without posting the fill twice. A missing
duplicate handler stops at that ordinal. The source timestamp must remain
unchanged on redelivery. A producer sequence identifies a single event
within this partition and generation. When supplied, input.matches_source
checks the source fields before dispatch. Use only value-owned inputs and
observations with no pointers or borrowed storage. Domain input
equality must cover all logical payload fields. compare(expected) returns
an empty string_view on success or a field name with static lifetime.
The expected output is never dispatched as an input. Use one fresh domain
per replay and do not retain a clock past its player. advance uses elapsed
time from the start of playback excluding pauses. Zero pauses, step advances
one delivery, warm_to replays the prefix from the initial state. Reconstruct
both objects to seek backwards.

The test exercises both orders of simultaneously ready completion ports,
a delayed reader, concurrent draining and a first differing reservation.
The probe measures publication with a stopped reader including clock overhead,
without archive writing, strategy work or network calls.

```sh
c++ -std=c++20 -O3 -pthread -Iinclude tests/owner_record_cost_v1.cpp -o /tmp/owner-cost
/tmp/owner-cost
```

The recorder alone cannot establish upstream completeness. The additional
checks below require explicit inputs from the application.

BusinessClockV1::steady() samples the local monotonic clock in nanoseconds.
Replay tests use the same interface with recorded times and no wall-clock
sleeps. replay_timer_v1 exercises a configuration change, two competing
completion ports and a deadline near the maximum timestamp.

ReplayJoinV1 accepts an independently selected set of owner streams and an
explicit sequence of join turns. Every turn names a delivery by full event
identity, generation and local ordinal. A causal edge must point to an earlier
delivery within the interval. All partitions belong to one tenant. The default is one generation per
partition. For multiple generations supply an independent fourth span of
ReplayHandoffV1 values. Each link pins both complete scopes, the prior cut
and the first successor turn. A missing link, unfinished predecessor or
reused event identity or source slot across generations rejects the plan. A missing parent, changed causal edge,
foreign tenant, repeated turn or incomplete input prevents dispatch. Owner
clocks remain local. The caller must preserve the original join turns and
source coverage. A matching terminal state alone cannot prove their order.

### Exact replay from a closed archive

Include `replay_source_v1.hpp` and open a `ReplaySourceV1` with the
independently retained seal. The source keeps the verified records, cut
and recorded manifest together. Supply a separate manifest resolved from
the actual simulation inputs when constructing the player.

```cpp
auto source = ReplaySourceV1<Input, Observation>::load(path, seal, codec);
if (!source) return false;
OwnerReplayV1<Input, Observation> player(requested, *source);
while (player.step(isolated)) {}
return player.complete();
```

An experimental recording is readable for inspection. Exact playback
rejects either experiment flag or any manifest difference at ordinal 1
before dispatch. Construct a `ReplaySnapshotSessionV1<Input, Observation, Domain>`
with `(requested, initial, *source)` for the same check before domain
construction. This session only resumes snapshots
issued from a verified source. Both sessions still require the application
to verify initial state, code, configuration, references and seed against
the stated revisions, and to isolate external effects.

For exact cross-partition replay, pass three spans to `ReplayJoinV1`.
Supply the requested manifests, verified sources in the same partition
order and the independently recorded join turns. Each source must match
its own requested manifest. An experiment or a mismatch in any partition
rejects the whole join before the first callback. The player copies the
validated rows and checks causal deliveries even when two partitions
share the same event number and timestamp.

For fault injection, explicitly copy `source->records()` and use the
low-level cut and row constructors. These constructors and the vector
returned by `load_owner_archive_v1` do not carry archive provenance.
Their success alone cannot certify an exact reproduction.

### Owner archive and snapshots

Call archive_owner_v1 on one background thread with a fresh path. The
worker binds the consumer, encodes up to 64 records per commit and polls
the queue independently. The owner publishes a final stop flag with release
ordering after the last delivery. Join before freeing the recorder or the
I/O context. A full ring latches loss. A write or sync failure is Unknown.
Leave incomplete files unclaimed. Use a new path for a new session.

The nine-argument overload ending in `ArchiveBatchV1` retains its original
function pointer type and uses `ArchiveIdleV1::Immediate`. To opt in to idle
coalescing for a burst writer, pass `ArchiveIdleV1::Coalesce` as the tenth
argument. Rebuild consumers against the matching SDK headers and library.

For failure diagnostics, pass an `ArchiveDiagnosticV1` by reference as
the final argument to `archive_owner_v1` (after the I/O hooks),
`load_owner_archive_v1` or `ReplaySourceV1::load`. Inspect the writer's
result after joining its thread. Ordinals start at one and ranges include
both ends.

- `confirmed_through` counts the prefix covered by successful batch syncs.
  The final logical checks can still reject that prefix. Readers leave
  the counter at zero.
- `uncertain` bounds a batch with unknown commit outcome. For example,
  a failed second sync after a 64-record batch can leave records 65–128
  uncertain. Subsequent queued records fall outside that range.
- `first` identifies a field and ordinal only when the relevant check
  can localize a violation. `missing` identifies an absent or incomplete
  suffix using the final cut or independently retained seal. A corrupt
  or shifted prefix prevents inferring missing ordinals from length.
  A file identity mismatch or a checksum mismatch alone cannot identify
  a row.

Diagnostics never authorize partial playback or create a seal.

The ordinal reader validates at most 64 frames per batch and retains
absolute ordinals across a separately sealed suffix. The application must
bind the original seal, checkpoint ordinal and suffix file identity to an
independently retained checkpoint receipt before passing a nonzero starting
offset. A compact suffix supports read-only recovery. Keep the original
archive for full audits.

GOA1 uses big-endian versioned journal frames with the original envelope,
ordinal, source and owner times, ReplayManifestV1 and 1 to 256 domain words.
Each codec declares domain, schema and width, implements encode and decode,
and covers all input and observation fields. Both values own their data.
A stable cut and a successful cold structural read are required for a seal.
Keep that receipt independently and present it to load_owner_archive_v1.
The receipt binds the file identity, size, CRC, manifest and owner cut.
This is a local corruption and completeness check for a closed run. The
application must supply trustworthy versioned inputs and retain the seal.
Directory durability, an independent replica and restart after loss of the
original file are outside this interface. Continuous capture uses a bounded
queue and batch. The general loader indexes all rows for arbitrary redelivery. Codecs
declaring ordinal_envelope=true require event ID and producer sequence to
match the one-based ordinal. These logs use scan_ordinal_archive_v1 for
bounded final verification. Its staging callback may only mutate a private
candidate. Discard that candidate on any error, including a final file
identity or checksum mismatch. Domain state needs its own resource budget.

ReplaySnapshotSessionV1 owns a fresh domain from the supplied initial state.
Capture a snapshot only after a successful step. On a new session, pass the
expected ordinal and snapshot to resume_after. It checks manifest, initial
state, every prefix record and restored observation before running the next
delivery. Include outstanding timers, random state and all other hidden
continuation data in Domain::State. A snapshot retains the typed prefix in
memory and does not serialize domain internals.

### Worker lifecycle and archive observations

Use ServiceThreadV1 once per worker. A coordinator can join a finite task
or request cooperative stop before joining. The callback owns draining.
ServiceAlarmV1 counts rising edges separately from samples on a monotonic
clock. ArchiveExposureV1::observe takes a cut, a cursor and a queue count
from the same recorder. Sample progress before queue depth. Treat uncertain
rows as unresolved even if their bytes survive. Only an independently pinned
seal can support exact replay. See the platform ADR 0046 for fault cases.

### Incremental checkpoint scheduling

`CheckpointServiceV1` accepts increasing complete boundaries from a single owner.
The background consumer waits for the durable cursor and may coalesce requests.
Supply a progress callback returning an optional cursor and a persistence callback
for (previous, next]. Keep both alive through cold drain. A missing cursor or failed
write latches failure. Images stay private until the application proves coverage
against an independent seal. Progress cannot confer trading authority.
