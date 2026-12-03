# Historical OMJ1 scoped collision fixture

`omj1_scoped_internal_collision_v5.wal` is the 700-byte output of the unmodified
`DurableReservationLedger` writer at commit
`72bd7337d4ad020f8e5b535e28b2ecab6fb0b463` on macOS. SHA-256:
`14d1d0e7b5e9549224fe66eb442f667ee3c907c2bf6c67a3f88cc9c5a0a190fe`.

The seven 100-byte frames were produced, in order, by these public calls on a
new journal (all other calls returned `Ok`):

1. `add({1,101,1,10,7,99,10,Side::Buy})`
2. `add({1,102,1,20,7,99,10,Side::Sell})`
3. `reserve_pair(1,1,101,1,102,1,501,502,4)`
4. `apply_pair_fill(2,1,501,502,700,701,4)`
5. `add({1,103,1,30,7,99,10,Side::Buy})`
6. `reserve_external(3,1,103,1,503,4)`
7. `apply_external_fill_v2(4,1,7,4001,503,700,4)` returned
   `IdempotencyConflict` and was durably appended as version 5, type 14.

The old writer reopened this file successfully before it was committed as a
fixture. Its final frame begins `OMJ1`, length 100, version 5, type 14, status 9.
