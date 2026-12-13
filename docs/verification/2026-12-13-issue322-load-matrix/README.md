# Issue 322 · Persistent GRO2 history and offered load

Build revision ceab205b3a3a5f676d5c528f53622879bd9c85d0 in Release.
Run from a clean source tree with an out-of-tree build and result directory.
Each invocation starts two fresh processes sequentially. The archive has
128 frames per segment and the active segment holds 64 frames.

```sh
cmake -S . -B /tmp/gro2-build -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/gro2-build --target gtrader_grc2_route_outbox_v1_test -j6
for h in 256 4096 32768; do
  for r in 1 20; do
    python3 tools/gro2_persistent_soak.py \
      --binary /tmp/gro2-build/gtrader_grc2_route_outbox_v1_test \
      --output-dir "/tmp/gro2-results/$h-$r" --history-pairs "$h" \
      --active-segment-frames 64 --durations 10 30 --rate "$r" --build-type Release
  done
done
python3 docs/verification/2026-12-13-issue322-load-matrix/summarize.py /tmp/gro2-results
```

The summary exits unsuccessfully for missing reports. Each trial includes
a WAL reopen and a check of all recovered IDs and Ready/Unknown offsets
between two full byte checks. The prior fixture repeated the entire byte
scan twice for each plan, including 32768 seeded pairs. Its partial results
are excluded from this matrix. Production journal reads are unchanged. The timer starts after setup. The first offer is immediate. Elapsed
time ends at the final completion, excluding subsequent recovery checks.
For short low-rate runs this can yield a measured rate above the target.
The final lag compares that completion to the last scheduled offer.

Service time sums Ready and Claim service per pair. Hash time is inside
archive verification. Quantiles use nearest rank. With 10 to 600 pairs,
P99.9 is the maximum in every trial. RSS samples can include the final
recovery checks. Queue depth is sampled after each completion. The serial
producer waits for the preceding pair, so accumulated lag does not measure
multi-producer queue occupancy. These short trials cannot establish long-term
RSS stability or production capacity.

## Reading the layer measurements

Run the summary script separately for each binary. The baseline has empty
Owner columns. The additional measurement build a69bda2774aad02ac3e4eaa63235d58c2de75480
records the elapsed time around each accepted Ready and Claim submission.
Publication can overlap the return from submission. Queue time begins at
publication. Neither interval measures a network round trip.

Archive validation covers file identity, locking, reads, the content callback
and the final path check inside each read_archive_file call. Its cumulative
time includes checks outside the two Worker service intervals. The hash
column counts segment SHA-256 inside that callback. Adding those columns
would double-count work. Cut verification and WAL sync have their own
measurement boundaries. None of these counters measures physical disk time.

For the 32768-pair baseline at 20 offers/s, the 200-pair run completed in
176.924 s with 157.469 s of cumulative archive validation including 67.409 s
of segment hashing. The 600-pair run took 430.239 s with 362.728 s of archive
validation including 164.966 s of hashing. The serial producer missed both
schedules. The workload has one run per cell and host scheduling varies.
These observations identify a cost to investigate. They do not justify
skipping integrity checks on sealed history.

## Baseline results

[All 12 trials](baseline.csv) contain 2520 completed pairs. At 20 offers/s
over a scheduled 30 s, throughput was 10.005, 6.109 and 1.395 pairs/s for
256, 4096 and 32768 initial pairs respectively. The final lag was 30.019,
68.264 and 400.289 seconds. No queue backlog was observed at completion
boundaries. Each trial reopened the WAL and checked all offsets.

Run the current summarize.py against the baseline directory. The reports
preserve the original temporary paths. The script locates the corresponding
raw samples next to each report. From this directory run
`shasum -a 256 -c baseline.sha256` to verify the archived files.

## Owner instrumented trials

[All 12 trials](owner.csv) from a69bda27 cover another 2520 pairs. Repeat
the commands above at that revision with a fresh results directory. Run
the current summary script on that directory, or verify the archived files
with `shasum -a 256 -c owner.sha256`. The measurements below use 600 pairs
scheduled over 30 seconds at 20 pairs/s.

| Initial pairs | Ready submit median ns | Claim submit median ns | Worker service median ms | Throughput pairs/s |
| ---: | ---: | ---: | ---: | ---: |
| 256 | 542 | 458 | 48.958 | 10.232 |
| 4096 | 708 | 709 | 89.696 | 6.259 |
| 32768 | 709 | 833 | 426.192 | 1.468 |

The largest trial accumulated 344.948 seconds inside archive checks,
including 159.775 seconds hashing. All three missed the target rate.
The two binaries ran sequentially. Host variation prevents attributing
differences between runs solely to the additional output fields.

## Host Group crash during rotation

Run `ctest -R trading_application_host_group_rotation_crash_v1 --output-on-failure`
from a configured test build. The offline fixture seeds 4096 terminal pairs
in 128-frame archives. One Ready fills the active one-frame segment. The
Execution worker stops at RotationSealFinished for the Claim of plan 86.
The Strategy peer advances from one persisted quote to 256 before the
parent observes the witness and sends SIGKILL. The successor is absent at
that point.

Recovery must select one sealed generation and an empty successor. The
source cut remains at one, four lots remain reserved, and no fill exists.
The test checks the first and last seeded Unknown and the pending Ready,
replays all 256 quotes and compares the original WAL and quote journal
bytes. This is a single rotation under concurrent Strategy load. The
separate gro2_loaded_rotation_crash_v1 exercises three full generations
and damage to generation zero. Neither case simulates a power failure.

## Full scan with bounded source reads

[Post-change matrix](bounded.csv) uses Release bec1f52097e0f30a2c329fa79a8f372ce0078d84.
Use the same commands with a fresh output directory and this revision.
Run `python3 summarize.py bounded` and `shasum -a 256 -c bounded.sha256`
from this directory. All 2520 pairs include nine layer measurements.
The 30-second schedule at 20 pairs/s produced these observations.

| Initial pairs | Actual pairs/s | Final lag (s) | Worker median (ms) |
| ---: | ---: | ---: | ---: |
| 256 | 10.251 | 28.583 | 48.514 |
| 4096 | 6.689 | 59.755 | 87.914 |
| 32768 | 1.583 | 349.183 | 410.221 |

The largest run spent 321.098 s in archive checks including 154.421 s in
segment hashing. No cell sustained 20 pairs/s over the 30-second schedule.
Depth at completion remained zero. This serial fixture does not measure
peak queue occupancy during service. The implementation limits the source
comparison buffer while preserving the full scan. The three series were
collected at different times and cannot isolate a causal speedup.
