# Common plugin Runtime implementation plan

Scope: offline and simulated routes; use the isolated
`codex/plugin-runtime-contract-20261204` worktree. Keep the PR Draft until the
complete cross-domain evidence exists. Do not run live orders.

1. Establish the process-native C descriptor and exact capability/layout
   validation in the installed Runtime SDK. Compile the header as C and test
   mismatch cases on macOS and hosted Linux. This is implemented by `e4cfe27`.
2. Move the common helper lifecycle out of the Strategy quote wrapper into
   Runtime: trusted executable/module identity, digest verification, empty
   environment, inherited-descriptor closure, bounded input/output, deadline,
   child termination and uncertain-child suppression. Keep plugin code off
   owner ticks. Begin with failing helper crash/timeout/invalid reply tests.
3. Implement a generic helper that owns `dlopen`, verifies that the module
   owns `gtrader_plugin_query_v1`, negotiates the descriptor, checks capability
   and bounds, invokes it once and validates reply length and status. Test
   two independently compiled capabilities and deliberate mismatch.
4. Add a Strategy adapter that maps the existing quote input/output to the
   common ABI without changing QD1/GPR1/GPA1/GQP1 recovery bytes. Compare the
   existing fixture matrix against the old route. Preserve the legacy ABI for
   historical artifacts. This offline comparison adapter is implemented by
   `135c450`; staged rollout parity remains open.
5. Add an independent offline domain adapter with distinct schema and
   authority rules. Exercise the same Runtime helper, digest pin, failure
   isolation and restart/rollback sequence. A result alone must not authorize
   economic admission. The GRF1 advisory adapter is implemented by `4b8370c`;
   its durable staged activation and rollback remain open.
6. Implement a new durable approval family for the common ABI, with the exact
   capability, ABI, schemas, helper/module/configuration digests, cohort,
   effective sequence and immutable generation. Test approval publication,
   controlled restart, tamper/replacement rejection and future-only rollback.
   Keep GPR1/GPA1/GQP1 interpretation and historical replay unchanged. Add
   domain-owned promotion proof binding before any common ABI result can
   become authoritative. The pure transition model and selection rules are
   implemented in `PluginRolloutManifestV1`. GPA2 one-time publication and
   ordered recovery are implemented by `DurablePluginApprovalV1`; domain
   activation is available for an offline worker through
   `ApprovedPluginSessionV1`, and both adapters bind their own canonical
   scope/configuration digests. Domain lifecycle integration, effect-boundary
   proof and helper execution identity remain open.
7. Run full local Debug/Release and exact-head hosted Linux/macOS matrices.
   Review, then merge the PR and verify the merge commit's main CI. Independent
   physical-host validation is deferred at the user's direction.
