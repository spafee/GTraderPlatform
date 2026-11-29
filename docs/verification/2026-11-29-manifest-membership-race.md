# GTM2/GTM3 publication membership race, 2026-11-29

Issue #4 requires a complete source set at a durable manifest cut. Before
this change, `DurableSourceManifestV1::publish` copied the registry object's
source vector and rechecked only registry path identity after writing the
first-generation GTM2. An append to the same GTS1 inode during GTM2 fsync
could therefore leave a
newly registered source absent from a manifest returned as successfully
published. The later `matches()` call would reject that manifest, but the
publication result itself was incorrect.

`source_manifest_fsync_fault` now injects a real `register_source()` during
GTM2 fsync. Against the previous implementation the test failed with
`published=1`, one successful injected registration and two registry
members. After the fix, publication returns unavailable; the incomplete
GTM2 file remains for explicit recovery/inspection and cannot match the
current registry. A second injection during successor GTM3 fsync registers
a fourth source after the generation-2 input cut; `publish_next` returns
unavailable, and the recovered GTM3 cannot match the current registry.
No file is deleted or rewritten.

The publisher now holds the existing local cooperative retirement fence
across its preflight and write, obtains a durable GTS1 byte cut before
encoding, and requires an **Exact** cut match after GTM3 file and parent
sync. `publish_next` holds the same fence across predecessor validation,
publication and its final lineage check. A racing or uncertain registry
change fails closed; a later retry needs a new GTM3 path after reconciling
the source set. This is local process/cooperative writer protection plus
same-inode byte verification, not cross-host Fencing or a venue protocol.
Failure to initialize the existing local fence raises an exception; callers
must treat that as unavailable and must not expose a manifest result.

The original local baseline was macOS Debug/Release CTest 68/68 each.
The GTM2 injection was observed red before the implementation and green
afterward. The GTM3 successor regression passes Debug/Release targeted
tests. Full post-change CTest and exact-head CI are recorded in the PR and
Issue #4 checkpoint after they run. Multi-retired-source materialized
baselines and cross-host ownership epochs remain open.
