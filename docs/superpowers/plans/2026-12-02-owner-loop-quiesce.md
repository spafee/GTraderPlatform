# Owner Event Loop quiesce implementation plan

1. Add a paused-in-flight producer test in the actual adapter fixture and observe the missing hook/old blocking behavior fail.
2. Add an optional test latch, replace admission retry with a single atomic in-flight increment, and make route retirement close admission and return promptly while work remains. Preserve existing worker and authority checks.
3. Run targeted Debug/Release and full CI-equivalent local CTest, trace parser, independent review, exact-head push/PR Ubuntu/macOS Debug/Release CI, then merge under the user's authorization and verify main CI. Record that full lifecycle/recovery scheduling is still open.
