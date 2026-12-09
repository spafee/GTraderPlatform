# Runtime SDK Build Identity Verification

## Scope

The installed Runtime package now exports a relocatable
`GTraderRuntime_BUILD_IDENTITY` path and installs a line-oriented build identity
manifest beside its CMake package files. The manifest distinguishes source
revision from the CPack checksum, records tracked dirty state when Git metadata
is available, and states exact package version compatibility and the lack of a
general C++ ABI guarantee.

## Evidence

- Regression first failed because the relocated package had no build identity.
- After implementation, `trading_runtime_installed_consumer` passed and verified
  the manifest resolves inside the relocated package, contains all required
  fields, compiles/runs a consumer, rejects version `0.1.1`, and rejects a
  missing package.
- Runtime standalone Debug CTest: 26/26 passed, including installed consumer
  and release archive checks.
- Runtime standalone Release CTest: 26/26 passed, including installed consumer
  and release archive checks.
- Archive SHA-256:
  `08607b0a4d0d6b0e1c70eac7eb7b5165b4e71f70e20327963fc03e9751638585`.
- Relocated Release manifest reported package `0.1.0`, source revision
  `d4ff9c34be168e20ce46e0c3c5adb4b7bd4df6dd`, tracked dirty state `true`,
  AppleClang `21.0.0.21000101`, Darwin arm64, Release, exact package version
  compatibility, and `cpp_abi_stability=NONE`.
- `git diff --check` passed.

The dirty value reflects the tracked SDK identity changes present when these
local packages were configured. A clean committed CI build will report its
own clean state. Linux/macOS exact-head CI and external review remain pending.
