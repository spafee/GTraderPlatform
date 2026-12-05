# External Crossing residual after a verified legacy migration

Issue #5 requires a migrated internal pair and its external remaining
quantity to keep one durable OMS reservation and one economic result across
restart. The shared Risk discovery verifies an LPM1 disposition against the
original GTB, LPQ1, GIR1, OMS and Ingress evidence. The external adapter
requires that same evidence before creating a durable Ready or handing the
existing external hold to the simulated Gateway.

## Handoff format and recovery

Preserve the existing CHH1 version 1 encoding for GTB V3. A version 2
handoff adds the original legacy GTB version, the named LPM1 immutable
record cut and the named LPQ1 inventory prefix. The GRO2 Ready frame
already binds the handoff device, inode, byte length and CRC. This
witness covers the additional fields, so the Ready frame and state
machine keep their existing encoding. GRO1 can use its existing
handoff witness after it learns to capture and validate this version.

Choose the migration directory and LPQ1 path from Risk configuration.
Derive the LPM1 name from the original tenant and pair command. Open
the existing GTB and GIR1 and resolve the two sources from the verified
archived route. GTB V1 uses the same registered internal stream for
both legs. GTB V2 uses distinct streams, as does the existing V3
external adapter. The external source is independently registered and
distinct from both internal legs. Reverify all evidence before
persisting the handoff and before publishing a Gateway claim.

Retain the exact LPM1 cut and the LPQ1 prefix named by the handoff.
Additional, valid LPQ1 entries can extend that prefix. The historical
Ingress verifier rechecks those two cuts along with the existing
OMS, Risk, manifest and source cuts. An invalid cut after an Unknown
record leaves the route Unknown for reconciliation. Restart never
publishes the original hold to Gateway twice. Risk-aware reads also
require the existing risk token and OMS route choice.

## Verification

Run the existing V3 residual scenario and the equivalent V1 and V2
simulated migrations through reserve, Ready, Unknown, claim, external
partial fill, Position and Settlement. Displace or copy the original
LPQ1, LPM1, GTB, GIR1 or external source file and verify that report
admission and publication stay unavailable. Retain prior order results,
quantity conservation and the existing backpressure and Unknown
recovery tests. Follow local serial checks with the four hosted
configurations and post-merge main.
