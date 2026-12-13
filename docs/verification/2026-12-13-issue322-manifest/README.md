# GRO2 successor manifest publication

The Release binary at be088a76 recorded 180 Ready/Claim pairs across 12
offline trials. Each of three initial histories used 128-frame archives,
four-frame active generations and two repetitions. Each repetition ran
fresh one- and two-second schedules at ten offers/s. Reproduce with
`python3 tools/gro2_persistent_soak.py --binary BUILD/gtrader_grc2_route_outbox_v1_test --output-dir OUT --history-pairs H --active-segment-frames 4 --durations 1 2 --rate 10 --build-type Release`
for each H and a separate OUT per repetition. Use the matching fixture
and tool together. Older binaries lack the new mandatory counters.

The table sums nanoseconds across successful publications. Run
`python3 audit.py` here to check the raw data, counts and per-trial
nearest-rank percentiles. With only four or nine rotating pairs per
trial, P99 and P99.9 equal the maximum.

| Seed pairs | Commits | Precheck | Encode and write | Manifest fsync | Postcheck |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 256 | 26 | 32496292 | 344375 | 861250 | 32093208 |
| 4096 | 26 | 155020544 | 443457 | 1063625 | 154501750 |
| 32768 | 26 | 1204295791 | 872252 | 6091042 | 1203340625 |

At the largest history, encoding, seeking, writing and syncing the manifest
took about 6.96 ms combined across 26 commits. The two checks took 2.408 s.
Checks include nested WAL, archive and cut validation. Never add them to
those counters. These adjacent intervals measure commit_successor through
its final check. They exclude successor construction, failed attempts and
the final in-memory selection move. The general sampler aggregates by
rotating pair, including both commits if a pair rotates twice.

The short schedules characterize costs on this host. They do not establish
sustained capacity. The earlier full history/load/duration series remains
in the sibling load-matrix directory.
