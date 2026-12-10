# LPQ1 migration staging inventory follow-up

This record covers the migration staging-entry regression in Draft PR #298.
It is offline/simulated verification and does not complete Issue #5.

## Change

Code commit `b2b25385dd698d1ef779d0c3a75245ea6e550900` extracts the staging
inventory assertions from the larger legacy-pair restart scenario into the
named `verify_legacy_migration_staging_entries_fail_closed` helper in
`tests/execution_flow_test.cpp`. It covers an abandoned regular staging file,
a symlink inserted after enumeration, a pre-existing symlink, a FIFO, and
return to `Ready` after each unusable entry is removed. Production behavior is
unchanged by this test-only commit.

## Local verification

On AppleClang 21 / macOS, Debug and Release configurations both built
`gtrader_execution_flow_test` and `gtrader_legacy_pair_quarantine_v1_test`.
In each configuration, these CTest cases passed:

```text
legacy_pair_quarantine_v1
simulated_execution_flow_v1
2/2 passed
```

Build directories were `/tmp/gtrader-issue5-lpq-20261208-debug` and
`/tmp/gtrader-issue5-lpq-20261208-release`.

## Hosted verification

At the exact code commit above, both runs completed successfully in all four
Ubuntu 24.04/macOS 15 Debug/Release configurations:

- [Push CI 47925550300](https://github.com/spafee/GTraderPlatform/actions/runs/47925550300)
- [PR CI 47925562265](https://github.com/spafee/GTraderPlatform/actions/runs/47925562265)

The PR remains Draft and has no formal GitHub Review. Broader historical
migration acceptance, main integration, and independent-host validation remain
open. No live trading or production behavior was exercised.
