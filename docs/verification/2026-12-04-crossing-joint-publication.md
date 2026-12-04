# Offline Crossing joint publication, 2026-12-04

## Contract

`JointEconomicHandoffV1` is the completeness gate for the offline Crossing
flow. It requires a healthy Risk ledger and OMS, a matching source manifest
and registry, strict classification of every registered source, no pending
external trade or cancel reconciliation, a consistent Risk/OMS snapshot, and
Settlement's verified Position V2 checkpoint. Risk's shared scan verifies the
GTB V3 pair and GIR1 route before excluding the two internal facts.

The gate captures the Risk, OMS, registry and source cuts before and after
Position capture and Settlement read. `read` recomputes the proof after restart.
A Position checkpoint written while the proof changes is not a complete
Crossing publication; callers must use the gate's returned handoff. No extra
quantity ledger or new durable WAL is created.

## Deterministic failure injection

The integrated `crossing_external_residual_v1` regression checks that pending
raw internal facts prevent joint capture. It then checks the exact four-fact
handoff after Risk/OMS/Position/Settlement recovery. During Position checkpoint
fsync, it replaces the GIR1 path with a copy on a new inode: the gate rejects
the capture despite a possible durable Position checkpoint. Restoring the
original route allows `read` to verify the same checkpoint. Replacement after
a successful checkpoint likewise makes `read` unavailable until restoration.

## Limits

This is offline simulation only. All Crossing consumers must route through the
joint gate to obtain a complete publication; standalone Position and Settlement
APIs keep their existing contracts. GRO2 still has a separate GRC1 OMS state
and needs an explicit single-owner adapter. The pair directory supports V3
records only. Independent physical macOS/Linux host validation is deferred by
the operator.

## Local verification

The isolated `issue5-joint-publication-20261204` worktree passed full serial
macOS CTest after a clean configure and build: Debug 158/158 (237.66 s),
Release 158/158 (160.88 s). The targeted Debug joint regression also passed
with the checkpoint-sync route replacement injection.
