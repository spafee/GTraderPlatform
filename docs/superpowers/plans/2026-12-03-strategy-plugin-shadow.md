# Strategy plugin shadow rollout implementation plan

The [rollout ADR](../../architecture/ADR-0020-STRATEGY-PLUGIN-ROLLOUT.md)
defines the ABI and the migration required for authoritative promotion.

1. Compile separate C modules for agreement, disagreement, incompatible
   table layout and failed evaluation. Verify that the C++ host calls a
   compatible module and rejects malformed responses.
2. Load the trusted module on the actual Strategy worker. Observe a
   deterministic sequence cohort after QD1 writes succeed. Verify the
   authoritative intent and restart replay against the unmodified built-in
   implementation.
3. Pass the targeted strategy and lifecycle tests on Linux and macOS in both
   configurations. Maintain promotion and rollback as a separate acceptance
   with durable artifact binding and cutoff evidence.
