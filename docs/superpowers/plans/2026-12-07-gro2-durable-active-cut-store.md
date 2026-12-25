# Durable GRO2 Active Cut Store

> **历史记录，停止执行。** GRO1、GRO2 外发和专属验收已退役。下列步骤、命令及未勾选事项仅供追溯。参见[当前架构](../../architecture/CURRENT.md)和[交接 #337](https://github.com/spafee/GTraderPlatform/issues/337)。

**Goal** Recover the latest retained GRO2 cut after process loss and use it
through the existing simulated GRC2 Claim publication gate.

The caller chooses a pre-existing stable directory in independent custody.
Publication reserves a fresh file, syncs the initial cut and directory,
and returns a receipt containing the file identity and initial cut. A
process-bound exclusive owner reopens that file with the retained receipt.
Each fixed-size record binds the activation identity, active inode, logical
base, aligned offset and active-prefix digest. Successive records advance
by one frame. Each append syncs before it can acknowledge retention.
Once published, use the retained writer for all appends. Its failure latch
allows at most one complete unacknowledged frame ahead of the store.

Recovery validates the complete file and denies admission on an incomplete
tail. A complete final record can be verified and re-synced after process
loss. Protecting the store itself against loss or aligned rollback requires
independent custody of the store contents. This local implementation
supplies storage and validation for offline Claim.

- [x] Exercise a successful retention across SIGKILL, identical retry,
  mismatched identity and a torn final record.
- [x] Implement canonical persistence, bounded replay, and fail-closed
  retention under the exclusive process-bound lock.
- [x] Replace the simulated Claim fixture's raw cut file and verify
  recovery and publication order with the actual store.
