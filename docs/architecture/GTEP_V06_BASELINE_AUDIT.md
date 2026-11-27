# GTEP Runtime v0.6 historical baseline audit

**Status:** verified local archive only; NOT imported into `main` or this feature branch.  
**Date:** 2026-11-13  
**Source examined:** user-provided `gtep-runtime-poc-v0.6-20261109.zip`.  
**Environment:** Linux, GCC 14.2.0, CMake 3.31.6, Ninja, C++20.

## Confirmed build and test results

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
# 8/8 passed; 0 failed

cmake -S . -B build-ubsan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  '-DCMAKE_CXX_FLAGS=-fsanitize=undefined -fno-omit-frame-pointer' \
  '-DCMAKE_EXE_LINKER_FLAGS=-fsanitize=undefined' \
  '-DCMAKE_SHARED_LINKER_FLAGS=-fsanitize=undefined'
cmake --build build-ubsan -j4
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  ctest --test-dir build-ubsan --output-on-failure
# 8/8 passed; 0 failed
```

This **repeats** the prior historical 8-test suite in the archive; it does **not** prove integration with GTraderPlatform or complete trading execution. Release and UBSan tests ran as separate local builds, not on hosted GitHub Actions. ASan was not rerun in this audit.

| Archive version/module | File example | Tests | Scope |
|---|---|---|---|
| v0.1 runtime/plugin | `include/trading/runtime.hpp` | runtime, C-ABI plugin | local events, WAL primitives, plugin exercise |
| v0.2 end-to-end demo | `include/trading/plugin_pipeline.hpp` | recovery test | simulated pipeline |
| v0.3 durable outbox | `include/trading/outbox_v3.hpp` | fault matrix; plugin | scoped admission/outbox |
| v0.4 execution | `include/trading/execution_v4.hpp` | lifecycle | simulated OMS/execution flow |
| v0.5 ingress | `include/trading/ingress_v5.hpp` | ingress | raw report WAL, ordering, quarantine |
| v0.6 fact ledger | `include/trading/execution_facts_v6.hpp` | correction fact ledger | Trade/TradeCorrect/TradeCancel fact chain |

## Important boundaries

The archive uses `trading::v3`, `trading::v4`, `trading::v5`, `trading::v6` POC interfaces. The new repository uses `gtrader::runtime` and `gtrader::contracts`. Those interfaces are not yet ABI- or schema-compatible. **Avoid renaming the archive structs and claiming interoperability.**

There are separate logs/WALs and no proven atomic handoff across admission → outbox → OMS → raw ingress → fact ledger → projection. Existing v0.6 fact ledger stores full-copy state on updates and is not a production low-latency design. A passing test suite proves only its documented limited scenarios.

## Recommended migration sequence

1. Import archive verbatim under `legacy/gtep-v0.6/` in its own PR, excluding build directories/temp logs; preserve original README, tests and recorded evidence. Record source provenance and any licensing/redistribution restrictions.
2. Build the existing 8-test baseline under a nested CMake target, and run separately from the new contract/crossing tests.
3. Define an *explicit* adapter for `EventEnvelopeV1` and normalized execution facts, including account, venue, origin trade day, ExecID namespace, source raw log position, sequence and schema versions.
4. First integrated scenario: raw ingress → fact ledger → idempotent projection with crash-injection at every durable boundary. No fake atomicity and no actual venue connectivity.
5. Only after this is verifiable should the team connect OMS/EMS/Crossing to the same event ledger; ensure a validated crossing match cannot be confused with a mere proposal.

## Outstanding verification

No CI/PR build yet; repository branch crossing prototype still requires its own CMake/CTest validation. Do not claim full end-to-end integration, continuous uptime, failover safety, production risk certification or live trading permission.
