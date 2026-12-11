# GRC2 Claim on a Verified GRO2 Continuation

**Goal** Carry the retained active cut through the offline GRC2 Claim path.
The simulated queue can publish only after Unknown and its cut have both
been committed and the existing route, session and publication checks pass.

The serialized storage owner recovers against the independently held cut.
It retains the verified current cut before admitting a typed Outbox. After
each new frame it retains the synced cut before returning success. A failure
latches the writer unavailable for further use. A subsequent process may
recover complete extra frames conservatively and must retain its new cut
before admitting routes. The retention callback owns durable, monotonic
publication in independent custody.

- [x] Exercise a real simulated queue, Ready and Unknown retention failures,
  publication denial, and recovery from a synced fixture cut without a
  second publication.
- [x] Use the verified continuation in the existing offline GRC2 adapter,
  preserving typed proof, reservation and publication gates.
- [x] Verify legacy adapters and the installed Runtime SDK. Exact head
  `416e3d9656dcd2dddd717704ce5ebee9cf5cbb51` passed the local Debug/Release
  platform suites (196 each), the independent installed Runtime combination
  with Host PR #265, and push/PR Ubuntu 24.04 and macOS 15 Debug/Release
  matrices (4/4 each). Legacy recovery, wrong-session and GRC2 sampler cases
  passed. See [PR #274](https://github.com/spafee/GTraderPlatform/pull/274),
  [push CI](https://github.com/spafee/GTraderPlatform/actions/runs/47682141180)
  and [PR CI](https://github.com/spafee/GTraderPlatform/actions/runs/47682218229).
  Durable cut-store deployment and venue acceptance remain separate.
