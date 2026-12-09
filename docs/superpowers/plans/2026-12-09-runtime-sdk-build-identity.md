# Runtime SDK Build Identity Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make installed Runtime packages report their source/build identity and clearly state exact-version/API/ABI compatibility limits, with a relocated external-consumer check.

**Architecture:** Generate a deterministic line-oriented manifest at CMake configure time, install it beside the package config, expose only its installed path as a CMake variable, and verify it through the existing moved-prefix consumer test. Keep archive checksum verification as an independent byte-integrity check.

**Tech Stack:** CMake 3.20, C++20 SDK package, CTest, CPack TGZ with SHA-256.

**Spec:** `docs/superpowers/specs/2026-12-09-runtime-sdk-build-identity-design.md`.

### Task 1: Consumer regression for installed identity

**Files:**
- Modify: `runtime/tests/consumer/CMakeLists.txt`
- Modify: `runtime/tests/verify_installed_consumer.cmake`

- [ ] Assert `GTraderRuntime_BUILD_IDENTITY` resolves inside the relocated package and the file contains schema, exact version, revision, dirty state, toolchain, target, and compatibility fields.
- [ ] Run `trading_runtime_installed_consumer` to confirm the check fails because the package has no identity manifest yet.

### Task 2: Generate and install build identity

**Files:**
- Modify: `runtime/CMakeLists.txt`
- Modify: `runtime/cmake/GTraderRuntimeConfig.cmake.in`
- Add: `runtime/cmake/GTraderRuntimeBuildIdentity.txt.in`

- [ ] Derive full Git revision and tracked dirty state when Git metadata is available; use explicit `unknown` values otherwise.
- [ ] Configure the manifest with version/toolchain/target/configuration and compatibility fields; avoid timestamps, usernames and absolute paths.
- [ ] Install it beside the package config and export its path from the relocatable CMake config.
- [ ] Build/install/relocate and confirm the consumer regression passes.

### Task 3: Compatibility documentation and archive verification

**Files:**
- Modify: `runtime/README.md`
- Modify: `runtime/tests/verify_installed_consumer.cmake`

- [ ] Explain exact package versioning, C++20/static-library preview status, compatible compiler/stdlib rebuild expectations, lack of general C++ ABI stability, and separation from the versioned plugin C ABI.
- [ ] Verify the TGZ sidecar SHA-256, extracted manifest, relocated consumer, and rejection of `0.1.1` by the `0.1.0` exact-version package.

### Task 4: Final verification and evidence

**Files:**
- Add: `docs/verification/2026-12-09-runtime-sdk-build-identity/README.md`

- [ ] Run standalone Runtime Debug and Release suites including installed consumer and release archive tests.
- [ ] Run root Host Group Debug/Release tests and exact-head Linux/macOS CI after stacked PR creation.
- [ ] Record exact commits, checksums, build identity content, test counts and compatibility limits.
