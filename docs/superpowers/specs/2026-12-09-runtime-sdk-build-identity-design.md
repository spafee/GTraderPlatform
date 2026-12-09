# Runtime SDK Build Identity and Compatibility Boundary

## Intent

Make each installed Runtime SDK artifact distinguishable from another build
that uses the same preview package version. Let an external consumer inspect
source provenance, build toolchain and target platform after the package is
relocated. State the C++ API and ABI compatibility boundary precisely.

## Chosen design

- Install `GTraderRuntimeBuildIdentity.txt` beside the CMake package config.
- Export its relocated absolute path as `GTraderRuntime_BUILD_IDENTITY` from
  `GTraderRuntimeConfig.cmake`.
- Use a versioned, line-oriented UTF-8 key/value format with schema name,
  project version, full Git revision or `unknown`, tracked working-tree dirty
  state or `unknown`, compiler ID/version, target system/processor and build
  configuration. Include the current exact-version compatibility and C++ ABI
  stability policy in the manifest.
- Generate the manifest during CMake configure. Do not add a runtime C++ API or
  alter the installed library ABI.
- Preserve CPack's SHA-256 sidecar as the identity of the concrete archive
  bytes. Source revision identifies provenance; archive checksum identifies
  the exact package artifact.
- Extend the installed relocated consumer test to require the manifest, check
  its schema/version/build fields and reject an incompatible exact version.
- Document that the package is a C++20 static-library preview: CMake package
  version matching is exact, consumers should rebuild with compatible compiler
  and standard-library settings, and no general C++ binary ABI stability is
  promised. Keep `GTRADER_PLUGIN_ABI_V1` explicitly separate from the C++ API.

## Constraints

- A source archive without Git metadata may report `source_revision=unknown`
  and `source_dirty=unknown`; the CPack SHA-256 still distinguishes its bytes.
- The manifest contains no secrets, host paths, username, timestamp or market
  data.
- The external check must resolve the manifest from the relocated package,
  not the build tree.
- Do not claim live trading or independent financial-system acceptance.
