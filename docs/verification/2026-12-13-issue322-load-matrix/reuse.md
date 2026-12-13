# Issue 322 storage reuse evidence

The source links below pin main at [070536c4](https://github.com/spafee/GTraderPlatform/tree/070536c41f7abc2e438d8b1d92434fa0556332fa).
The last verified joint main build for these two changes is
[b16f2a5e](https://github.com/spafee/GTraderPlatform/actions/runs/49098597029).
The later rotation timing merge requires its own CI result.

| Shared implementation | Application call sites | Independent domains | Joint evidence |
| --- | --- | --- | --- |
| [Journal commit](https://github.com/spafee/GTraderPlatform/blob/070536c41f7abc2e438d8b1d92434fa0556332fa/runtime/src/journal_commit_v1.cpp) | [EMS GRO2](https://github.com/spafee/GTraderPlatform/blob/070536c41f7abc2e438d8b1d92434fa0556332fa/applications/ems/src/gro2_wal_v1.cpp#L2076) and [Execution Ingress](https://github.com/spafee/GTraderPlatform/blob/070536c41f7abc2e438d8b1d92434fa0556332fa/applications/execution_ingress/src/ingress_journal.cpp#L2324) | 2 | [grc2_commit_gate_v1](https://github.com/spafee/GTraderPlatform/blob/070536c41f7abc2e438d8b1d92434fa0556332fa/tests/grc2_commit_gate_v1_test.cpp#L242) appends Ready and Unknown and later checks [durable correction ACK and recovery refusal](https://github.com/spafee/GTraderPlatform/blob/070536c41f7abc2e438d8b1d92434fa0556332fa/tests/grc2_commit_gate_v1_test.cpp#L638). |
| [Verified file cut](https://github.com/spafee/GTraderPlatform/blob/070536c41f7abc2e438d8b1d92434fa0556332fa/runtime/src/verified_file_cut_v1.cpp) | [Risk](https://github.com/spafee/GTraderPlatform/blob/070536c41f7abc2e438d8b1d92434fa0556332fa/applications/risk/src/durable_risk_consumer_checkpoint_v1.cpp#L83) and [Position](https://github.com/spafee/GTraderPlatform/blob/070536c41f7abc2e438d8b1d92434fa0556332fa/applications/position_projection/src/durable_position_checkpoint_v2.cpp#L91) | 2 | [verified_file_cut_cross_domain_contract_v1](https://github.com/spafee/GTraderPlatform/blob/070536c41f7abc2e438d8b1d92434fa0556332fa/tests/risk_consumer_checkpoint_test.cpp#L97) compares device, inode, length and CRC32 from both domain checkpoints against the same Runtime API. |

[PR 325](https://github.com/spafee/GTraderPlatform/pull/325/files) replaced the two append paths' write and sync logic.
[PR 331](https://github.com/spafee/GTraderPlatform/pull/331/files) replaced duplicate checkpoint file reads and CRC calculations.
The [Runtime commit tests](https://github.com/spafee/GTraderPlatform/blob/070536c41f7abc2e438d8b1d92434fa0556332fa/runtime/tests/journal_commit_v1_test.cpp#L75)
exercise failed sync and partial writes independently of the joint scenario. A joint fault at every
boundary in both domains has not been demonstrated.

A file cut covers file identity and content. Domain checkpoint meaning, manifest
trust, segment rotation and replay still require separate evidence. The eligible
domain count is unknown, so no reuse percentage is reported. Two Execution
partitions count as one business domain.
