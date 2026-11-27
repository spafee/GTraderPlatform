# ADR-0013: Verify registered WAL identities when publishing a source manifest

Status: Proposed offline guard.

## Requirement

GTM2 is an immutable local required-source generation. Before this change, `publish()` compared the requested stream list with GTS1 records but did not inspect the WAL pathnames. A missing or replaced registered WAL could therefore receive a successfully published manifest, even though later projection would refuse that source set.

## Decision

After comparing required streams, check that every registered WAL pathname is a regular file with the GTS1 device and inode, and recheck the GTS1 pathname. Do this before creating the GTM2 file. Recheck the same WAL paths after the manifest file and parent directory have been synced, before reporting successful publication. If an after-sync check fails, report failure; the newly written manifest may remain as unacknowledged evidence and callers must not treat it as published. Later consumers still validate the manifest, registry and WALs when rebuilding.

The checks concern local file identity. They do not validate all WAL contents, establish a consistent cross-stream cut, prove external venue partition completeness, or fence another host. A path may change after the final check.

## Verification

Register a WAL, then replace its pathname with a byte-identical new inode and verify publication returns no manifest and creates no file. Remove the WAL and verify the same behavior. Keep the existing healthy two-source publication case, run full macOS Debug/Release CTest and exact-head Linux/macOS CI.
