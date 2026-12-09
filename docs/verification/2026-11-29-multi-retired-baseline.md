# Cumulative materialized retirement baseline, 2026-11-29

Status: PR #94 merged at `7f16cd6a7b050c9c3471394737038a7c02608d88`.
This offline implementation covers the branch through the manifest-rebase
Refresh follow-up. It does not establish cross-host or venue behavior.

## Evidence and behavior

- GHB1 and GTRT1/GTM4/GTM5 static inspectors parse sealed, immutable frames
  without opening an Ingress WAL. Their output is explicitly untrusted until
  the GHB2 chain and current registry/manifest are verified.
- GHB2 Extend chains two then three retired roles. Refresh retains the roles
  while binding a fresh GHA1/GHB1 economic snapshot after a correction to the
  first retired source. Publication rebuilds Risk/OMS/Position from origin
  under one local fence; a failed archive, GHB1 or GHB2 sync leaves no usable
  GHB2 seal, and a fresh path retry succeeds.
- Recovery verifies the latest archive, baseline, predecessor chain, retired
  source metadata and every active WAL prefix. The interposed `open` test
  forbids all retired WAL paths during GHB2, Risk, Position, checkpoint and
  combined reads and observes zero forbidden opens. Origin publication may
  open those WALs.
- Risk and Position agree with a full-origin replay after an active source
  append. GRCP3 and GPC4 bind the same GHB2 exact file cut plus manifest,
  registry, OMS/Risk and active source cuts. Both recover after restart. An
  active append invalidates prior cuts; advancing only one checkpoint leaves
  the combined read unavailable until the other advances.
- The combined read reports two or three `RetiredHistory` roles, preserves
  Risk reserved lots and Position lots/identities, and returns unavailable
  for a missing or duplicated active source, an unclassified raw correction,
  changed terminal or manifest lineage, changed retired WAL metadata, or an
  identical GHB2 copy at a different inode. A new registered source starts
  from sequence zero and must be present in both successor checkpoints.
- After a sixth source changes the manifest, Refresh publishes a new GTM5 at
  a caller-supplied fresh path before GHA1/GHB1/GHB2. The test checks that
  GHB1 binds its exact cut, recovers all three retired roles, and restarts
  paired GRCP3/GPC4 and the combined read without retired WAL opens. Omitting
  the new anchor path rejects publication before creating an archive.
- A late correction keeps the prior GHB2 and Position fast read unavailable
  after raw commit and after each correction journal, Risk pending, OMS
  reconciliation and Risk reconciliation write. The Position fast read also
  stays unavailable after classification, before checkpoint advance and
  Refresh. The later fresh GHB2 and paired checkpoints restore the read.

The real multi-generation fixture is in
`tests/cumulative_baseline_format_v2_test.cpp`. It extends the existing
origin-backed setup instead of duplicating that setup in a second test file.
The fixture asserts the individual partial reconciliation stages above. A
Risk cold recovery cannot be run concurrently with the origin Risk writer
because the Risk journal holds an exclusive lock; the verified GHB2 and
Position gates cover that writer phase, and Risk cold recovery is checked
after restart.

## Local commands and observed results

On macOS, from this worktree:

```sh
cmake --build /tmp/gtrader-multi-retired-debug -j4
ctest --test-dir /tmp/gtrader-multi-retired-debug --output-on-failure -j4
cmake --build /tmp/gtrader-multi-retired-release -j4
ctest --test-dir /tmp/gtrader-multi-retired-release --output-on-failure -j4
git diff --check
```

Debug CTest: **69/69 passed**. Release CTest: **69/69 passed**. The targeted
`cumulative_baseline_format_v2` test also passed in both configurations.
These are source/build/test results, not online venue or production evidence.
The independent reviewer found no confirmed fail-open path in the final
incremental diff. A rebase-specific checkpoint restart was not repeated;
the paired checkpoint restart is covered in the earlier cumulative path.

## Remaining boundaries

- The publication fence is local and cooperative. Cross-host ownership and
  Fencing, venue source termination, and physical retention/deletion policy
  remain open under Issue #4.
- No live Gateway, real order, capital instruction or production deployment
  was exercised.

Exact PR #94 head `c69d604a5cc1dd29ac5a29c9abe313259575aece` passed
Ubuntu/macOS Debug/Release CI in PR run `46244528381`; the four jobs all
executed Configure, Build and Test. The PR merged as
`7f16cd6a7b050c9c3471394737038a7c02608d88`; post-merge main run
`46249931570` passed all four configurations. Issue #4 was updated while
open in [comment #7254276109](https://github.com/spafee/GTraderPlatform/issues/4#issuecomment-7254276109)
and remains open for cross-host fencing, venue source termination and
physical retention policy.
