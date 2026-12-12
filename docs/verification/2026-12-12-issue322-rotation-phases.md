# GRO2 retained route rotation phase probe (Issue #322)

The offline `route-retained-history` fixture now reports three disjoint
intervals within `claim_rotation`: `claim_rotation_seal` ends after the old
continuation is sealed, `claim_rotation_recover` ends after the successor
writer is recovered, and `claim_rotation_finalize` covers the remaining
selection and authority checks. Their sum equals `claim_rotation` for each
sample. All values are nanoseconds from a monotonic clock; the callback runs
on the storage worker and does not change the durable protocol.
The benchmark parser validates their exact sum and emits the retained-route
report as schema v5, keeping the new fields in raw samples and latency ranks.

Command (macOS AppleClang 21, Release, main `cf26149c` plus this change):

```sh
for i in 1 2 3; do ./gtrader_grc2_route_outbox_v1_test route-retained-history 256 128; done
```

| Run | History bytes | Archive segments | Claim rotation | Seal | Recover writer | Finalize | Claim service | RSS bytes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 207656 | 5 | 7496417 | 1124625 | 5993167 | 378625 | 14386583 | 9617408 |
| 2 | 207656 | 5 | 7725459 | 1173625 | 6160625 | 391209 | 14507584 | 9486336 |
| 3 | 207656 | 5 | 7872375 | 1267500 | 6223875 | 381000 | 14379042 | 9486336 |

This probe measures phase boundaries, not exclusive archive read, hash,
cut-store, manifest, or fsync time. Those operations can be nested inside
the seal and writer recovery intervals. The fixture has one producer and a
short history; these samples do not establish sustained throughput, tail
latency, crash-under-load integrity, or cross-platform performance. No
reliability or ACK behavior was changed. The next probe should split the
writer recovery interval at verified archive/cut-store/manifest operations
and retain fault-injection coverage.
