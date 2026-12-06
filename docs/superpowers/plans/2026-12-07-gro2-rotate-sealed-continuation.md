# GRO2 Continuation Rotation

**Goal** Seal a full active segment and recover a new writer under the
original lease, preserving canonical records and original logical offsets.

The retained cut store must confirm the full active image before sealing.
A durable seal reserves the retired name and binds the final cut and seal
identity. An independent chain contains the original retirement receipt
and each completed seal. Open uses that chain to verify every prior
activation, seal and frame before enabling the next writer. A complete
seal returned by a killed process can be recovered against the retained
full cut. An incomplete seal denies both admissions.
The next generation binds its predecessor seal, and sealing first
checks that the reserved names for the successor are available.

- [x] Cover successive bounded active generations, normal and interrupted sealing,
  and restart across the generation boundary.
- [x] Validate every sealed generation during startup and live checks.
  Preserve the original WAL identity when returning historical evidence.
- [x] Exercise storage and worker regressions.
- [ ] Verify the candidate with the independent SDK and hosted matrix.
