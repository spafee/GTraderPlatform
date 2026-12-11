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

## Follow-up review fixes

Independent review found that empty manifest values passed the original key
presence check, and that a configure callback returning the `Pending` sentinel
was not exposed as a terminal owner result. The consumer now validates required
values and enum/identity formats and tests rejection of an empty compiler ID.
The Host regression first failed on the missing `owner_result`, then passed
after `Pending` was converted to terminal `StartFailed` in the failed owner
snapshot.

The earlier exact head `27593e3d40e3398a36e731a71df67c6f43120dea` passed two
push workflows (runs `48239114995` and `48239146742`), each with all four
Ubuntu/macOS Debug/Release jobs successful. After the review fixes, the local
platform Debug suite had two timing-sensitive failures and Release had one
while both configurations were running concurrently alongside each other and
CI. The three affected tests passed serially in both configurations.

The review-fixed exact head `9598cc3af4da8444e81ebfc805e00d5ede17712b` then
passed all four Ubuntu/macOS Debug/Release jobs in workflow
`48240963063`. The full CTest, standalone Runtime, installed consumer, and
owner/syscall trace steps all completed successfully.
