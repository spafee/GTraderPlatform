# Reuse GRO2 Rotation Verification

The rotation recovery path already verifies its predecessor seal and
opens the empty successor. Keep the predecessor cut-store lease and the
verified successor through manifest publication so recovery can reuse them.

- [x] Count reads of an archived segment during staged rotation recovery
  and reproduce the duplicated full-history scan.
- [x] Reuse the verified writer through the shared manifest append, with
  complete content and custody checks before and after publication.
- [x] Verify torn writes, history corruption, logical offsets, restart,
  correction revocation and the next Ready or Unknown.
- [ ] Compare the rotation timing pilot with its original fixture and run
  both local configurations and both hosted matrices.
