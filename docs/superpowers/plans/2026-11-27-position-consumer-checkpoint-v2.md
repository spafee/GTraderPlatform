# Durable Position consumer checkpoint V2 plan

**Goal:** Persist an offline Position lot projection together with exact manifest, registry, source WAL, OMS, GTC2 and GTR2 evidence cuts. Recovery must not certify a projection whose required evidence changed or disappeared.

**Boundary:** This is a local consumer checkpoint. It does not permit source retirement, omit retained history, acknowledge a producer, certify cash/PnL, or claim an atomic cross-host cut. GPC1 remains readable through its existing API.

**Design:** Use a new append-only GPC2 frame with length, version, CRC and commit marker. Its payload binds a consumer ID and projection version, a deterministic sorted list of projection lots, the exact manifest-backed V2 token, and device/inode/size/CRC cuts for the manifest, registry, OMS, every required source WAL, and each correction GTC2/GTR2 pair. Capture computes the payload twice around fsync publication and confirms identical evidence; verify recomputes it after restart. A failed or uncertain fsync cannot return a new confirmed checkpoint. A torn final frame recovers the previous complete frame; a changed complete frame fails closed.

**Tests:** Two retained sources including a successor-epoch correction; capture/restart/verify with unchanged quantities; reject missing/replaced/tampered original WAL, GTC2, GTR2, OMS, registry or manifest, pending correction, and an added source outside the checkpoint cut. Inject fsync uncertainty and torn tail. Run macOS Debug/Release full CTest, read-only review, exact-head four-matrix CI, and post-merge CI.

**Implementation:** Add `DurablePositionConsumerCheckpointV2` as a separate class and target under `applications/position_projection`. Reuse manifest-backed `PositionDeltaProjectionV2` for business truth and expose its sorted lot deltas through a read-only accessor. Do not infer completeness from GPC1 token alone.
