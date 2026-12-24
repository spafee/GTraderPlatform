#!/usr/bin/env python3
"""Run and sample the offline persistent GRO2 worker soak fixture."""

import argparse
from bisect import bisect_left
import ctypes
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import selectors
import subprocess
import sys
import time


MAX_SOAK_PAIRS = 20_000
QUORUM_FORMATS = ("packed-varied-quorum", "packed-varied-quorum-tip",
                  "packed-varied-quorum-readers", "packed-varied-reserved", "packed-varied-tiered")
HISTORY_FORMATS = ("frames", "packed", "packed-varied", "packed-varied-witness",
                   "packed-varied-process", *QUORUM_FORMATS)
TIERED_KEYS = ("gro2_tiered_checks", "gro2_audit_runs", "gro2_audit_payload_bytes")
PROCESS_KEYS = ("gro2_process_requests", "gro2_process_ipc_bytes",
                "gro2_process_read_bytes", "gro2_process_cpu_ns")
WITNESS_KEYS = ("gro2_witness_checks", "gro2_witness_bytes_read", "gro2_witness_syncs")
# G2Z1 limits the decoded genesis to 32 MiB, with two 404-byte frames per pair.
MAX_PACKED_HISTORY_PAIRS = (32 * 1024 * 1024) // (2 * 404)


def run_metadata(command: list[str]) -> str:
    try:
        return subprocess.run(command, check=True, capture_output=True,
                              text=True, timeout=10).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return "unavailable"


def git_diff_sha256() -> str:
    digest = hashlib.sha256()
    result = subprocess.run(["git", "diff", "--binary", "HEAD", "--",
                             "CMakeLists.txt", "applications", "runtime", "tests", "tools"],
                            capture_output=True, check=False)
    digest.update(result.stdout)
    untracked = subprocess.run(["git", "ls-files", "--others", "--exclude-standard", "-z"],
                               capture_output=True, check=False)
    for name in sorted(filter(None, untracked.stdout.decode().split("\0"))):
        if not (name == "CMakeLists.txt" or name.startswith(
                ("applications/", "runtime/", "tests/", "tools/"))):
            continue
        if "__pycache__" in Path(name).parts or name.endswith(".pyc"):
            continue
        path = Path(name)
        digest.update(name.encode())
        digest.update(path.read_bytes())
    return digest.hexdigest()


def rss_bytes(pid: int) -> int | None:
    if platform.system() == "Darwin":
        command = ["ps", "-o", "rss=", "-p", str(pid)]
    elif platform.system() == "Linux":
        status = Path(f"/proc/{pid}/status")
        if not status.exists():
            return None
        for line in status.read_text().splitlines():
            if line.startswith("VmRSS:"):
                return int(line.split()[1]) * 1024
        return None
    else:
        return None
    result = subprocess.run(command, capture_output=True, text=True, check=False)
    try:
        return int(result.stdout.strip()) * 1024 if result.returncode == 0 else None
    except ValueError:
        return None


def parse_linux_process_io(contents: str) -> tuple[int, int] | None:
    counters: dict[str, int] = {}
    for line in contents.splitlines():
        key, separator, value = line.partition(":")
        if separator and key in ("read_bytes", "write_bytes"):
            try:
                counters[key] = int(value.strip())
            except ValueError:
                return None
    if "read_bytes" not in counters or "write_bytes" not in counters:
        return None
    return counters["read_bytes"], counters["write_bytes"]


def process_disk_io_bytes(pid: int) -> tuple[int, int] | None:
    if platform.system() == "Linux":
        status = Path(f"/proc/{pid}/io")
        try:
            return parse_linux_process_io(status.read_text())
        except OSError:
            return None
    if platform.system() != "Darwin":
        return None

    class RusageInfoV2(ctypes.Structure):
        _fields_ = [("ri_uuid", ctypes.c_uint8 * 16)] + [
            (name, ctypes.c_uint64) for name in (
                "ri_user_time", "ri_system_time", "ri_pkg_idle_wkups",
                "ri_interrupt_wkups", "ri_pageins", "ri_wired_size",
                "ri_resident_size", "ri_phys_footprint", "ri_proc_start_abstime",
                "ri_proc_exit_abstime", "ri_child_user_time", "ri_child_system_time",
                "ri_child_pkg_idle_wkups", "ri_child_interrupt_wkups",
                "ri_child_pageins", "ri_child_elapsed_abstime",
                "ri_diskio_bytesread", "ri_diskio_byteswritten")]

    try:
        libproc = ctypes.CDLL("/usr/lib/libproc.dylib", use_errno=True)
        proc_pid_rusage = libproc.proc_pid_rusage
        proc_pid_rusage.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_void_p]
        proc_pid_rusage.restype = ctypes.c_int
        usage = RusageInfoV2()
        if proc_pid_rusage(pid, 2, ctypes.byref(usage)) != 0:
            return None
        return int(usage.ri_diskio_bytesread), int(usage.ri_diskio_byteswritten)
    except (AttributeError, OSError):
        return None


LAYER_KEYS = ("gro2_archive_compare_bytes", "gro2_archive_compare_ns",
              "gro2_archive_validation_ns", "gro2_archive_hash_ns",
              "gro2_cut_store_verify_ns", "ready_queue_ns", "claim_queue_ns",
              "ready_owner_submit_ns", "claim_owner_submit_ns",
              "ready_fsync_ns", "claim_fsync_ns")


MANIFEST_PHASES = ("manifest_precheck_ns", "manifest_encode_write_ns",
                   "manifest_fsync_ns", "manifest_postcheck_ns")


def read_slopes(samples: list[dict], frames: int) -> dict:
    """Measure byte deltas without mixing rotation work into steady pairs."""
    if type(frames) is not int or frames < 1:
        raise RuntimeError("invalid segment width")
    width = frames // 2
    reads, cuts, other, archives = [], [], [], []
    rotation_pairs = rotation_reads = rotation_archives = 0
    previous_generation = 0
    for i, row in enumerate(samples):
        generation = (2*i+1)//frames
        total = row["gro2_bytes_read"]
        cut = row["gro2_cut_store_bytes_read"]
        archive = row["gro2_archive_bytes_read"]
        if (row["completed_pairs"] != i+1 or row["rotations_finished"] != generation or
                any(type(n) is not int or n < 0 for n in (total, cut, archive)) or cut > total):
            raise RuntimeError(f"invalid read accounting at pair {i+1}")
        rotating = generation != previous_generation
        if rotating:
            rotation_pairs += 1
            rotation_reads += total
            rotation_archives += archive
        # Two frames per pair. Odd widths alternate alignment and can split
        # a pair, so there is no matching slot in the preceding generation.
        if frames % 2 == 0 and i % width:
            if generation:
                archives.append(archive-samples[i-width]["gro2_archive_bytes_read"])
            if i % width > 1:
                previous = samples[i-1]
                reads.append(total-previous["gro2_bytes_read"])
                cuts.append(cut-previous["gro2_cut_store_bytes_read"])
                other.append(reads[-1]-cuts[-1])
        previous_generation = generation

    def bounds(values):
        return dict(count=len(values), minimum=min(values, default=None),
                    maximum=max(values, default=None))

    return dict(archive_per_generation=bounds(archives), read_per_pair=bounds(reads),
                cut_per_pair=bounds(cuts), non_cut_per_pair=bounds(other),
                rotation_pairs=rotation_pairs, rotation_read_bytes=rotation_reads,
                rotation_archive_bytes=rotation_archives, aligned=frames % 2 == 0)


ROTATION_PHASES = tuple("gro2_rotate_" + phase + "_ns" for phase in
                        ("seal", "release", "recover", "stage", "commit", "bind", "confirm"))


def manifest_summary(samples: list[dict]) -> dict:
    previous = 0
    rotating = []
    worker_rotations = []
    # Historical traces omit the entire group. Never accept a partial trace.
    timed = any(key in row for row in samples for key in ROTATION_PHASES)
    for sample in samples:
        commits = sample.get("manifest_commits")
        rotations = sample["rotations_finished"]
        if type(commits) is not int or commits < 0 or commits != rotations - previous:
            raise RuntimeError("manifest commits mismatch completed rotations")
        previous = rotations
        if timed:
            service = sample.get("gro2_process_service_ns")
            if type(service) is not int or service < 0:
                raise RuntimeError("invalid storage service duration")
            phases = {key: sample.get(key) for key in ROTATION_PHASES}
            if any(type(ns) is not int or ns < 0 or bool(ns) != bool(service and commits)
                   for ns in phases.values()):
                raise RuntimeError("invalid storage rotation phase")
            measured = sum(phases.values())
            if measured > service:
                raise RuntimeError("rotation phases exceed storage service duration")
            if measured:
                worker_rotations.append({"rotations_finished": rotations, "commits": commits,
                                         "measured_ns": measured, **phases})
        for field in MANIFEST_PHASES:
            value = sample.get(field)
            if type(value) is not int or value < 0 or (not commits and value):
                raise RuntimeError(f"invalid manifest phase: {field}")
        if commits:
            rotating.append(sample)
    result = {"commits": previous, "rotating_pairs": len(rotating),
              "scope": "per rotating pair; checks include nested archive and cut verification"}
    if timed:
        result["worker_rotations"] = worker_rotations
    for field in MANIFEST_PHASES:
        values = [s[field] for s in rotating]
        result[field] = {"total": sum(values), **{
            name: nearest_rank(values, q) if values else None
            for name, q in (("p50", .5), ("p99", .99), ("p99_9", .999))}}
    return result


def positive_uint64(value: str) -> int:
    if not value.isascii() or not value.isdecimal() or not 1 <= int(value) < 2**64:
        raise argparse.ArgumentTypeError("expected a positive decimal uint64")
    return int(value)


def quorum_arguments(history_format: str, port: int | None, cluster_id: int | None) -> list[str]:
    if history_format not in QUORUM_FORMATS:
        if port is not None or cluster_id is not None:
            raise ValueError("quorum options require a quorum history format")
        return []
    if type(port) is not int or not 1 <= port <= 65535:
        raise ValueError(f"{history_format} requires --quorum-port in 1..65535")
    if type(cluster_id) is not int or not 1 <= cluster_id < 2**64:
        raise ValueError(f"{history_format} requires a positive uint64 --quorum-cluster-id")
    return [str(port), str(cluster_id)]


def validate_quorum_metrics(sample: dict, enabled: bool) -> None:
    transactions = sample.get("gro2_quorum_transactions", 0)
    if type(transactions) is not int or transactions < 0 or (transactions > 0) != enabled:
        raise RuntimeError("missing or unexpected GRO2 quorum transactions")


def validate_process_metrics(sample: dict, enabled: bool) -> None:
    # Historical in-process binaries emit none of these counters. A partial
    # set, a missing remote measurement or a mixed backend is never valid.
    if not enabled and not any(key in sample for key in PROCESS_KEYS):
        return
    values = [sample.get(key) for key in PROCESS_KEYS]
    if not enabled:
        if any(type(n) is not int or n != 0 for n in values):
            raise RuntimeError("unexpected GRO2 process activity")
        return
    pread, archive = sample.get("gro2_bytes_read"), sample.get("gro2_archive_bytes_read")
    syncs = (sample.get("ready_fsync_ns"), sample.get("claim_fsync_ns"))
    if any(type(n) is not int or n <= 0 for n in (*values, pread, archive, *syncs)):
        raise RuntimeError("missing or invalid GRO2 process metrics")
    if sample["gro2_process_read_bytes"] != pread + archive:
        raise RuntimeError("GRO2 process read attribution mismatch")


def storage_profile(samples: list[dict], history_format: str) -> dict:
    """GRO2 boundaries traversed by a Ready/Claim pair, including rotation."""
    if not samples or history_format not in HISTORY_FORMATS:
        raise RuntimeError("missing or unsupported GRO2 workload")
    quorum = history_format in QUORUM_FORMATS
    process = quorum or history_format == "packed-varied-process"

    def counts(key, enabled):
        values = [row.get(key) for row in samples]
        if not enabled and not any(key in row for row in samples):
            return None  # Older binaries did not measure this boundary.
        if any(type(n) is not int or n < 0 or (n > 0) != enabled for n in values):
            raise RuntimeError(f"inconsistent GRO2 activity for {key}")
        return {"mean": sum(values) / len(values), "max": max(values),
                "p50": median(values), "p99": nearest_rank(values, .99)}

    steps = ["worker"]
    if process:
        steps.append("storage_process")
    if quorum:
        steps.append("quorum")
    return {
        "steps": steps,
        "ipc_per_pair": counts("gro2_process_requests", process),
        "quorum_per_pair": counts("gro2_quorum_transactions", quorum),
        # Fixture layout. A witness and the quorum head are not additional
        # complete, independently recoverable copies of the active payload.
        "active_wal_payload_copies": 1,
        "packed_archive_copies": 2 if history_format != "frames" else None,
        "independent_host_recovery_verified": False,
    }


def dependency_summary(samples: list[dict]) -> dict:
    keys = ("gro2_plan_misses", "gro2_token_misses", "gro2_active_ready_reads",
            "gro2_historical_ready_reads")
    size = "gro2_plan_value_bytes"
    # Earlier binaries had no logical counters. Do not report those as zeros.
    if not any(key in row for row in samples for key in (*keys, size)):
        return {}
    for row in samples:
        if (any(type(row.get(key)) is not int or row[key] < 0 for key in (*keys, size))
                or not row[size] or row[size] != samples[0][size]
                or row["gro2_token_misses"] > row["gro2_plan_misses"]):
            raise RuntimeError("incomplete or inconsistent GRO2 plan observations")
    return {
        size: samples[0][size],
        **{key + "_total": sum(row[key] for row in samples) for key in keys},
        "gro2_dependency_scope": (
            "Successful Ready materializations relative to the active segment and negative "
            "index lookups, including retries and ingress checks. Not unique plans or I/O. "
            "Value size excludes map keys, links, token indexes and allocator overhead."),
    }


def quorum_phase_summary(samples: list[dict], enabled: bool) -> dict | None:
    """Split the existing transport clock. Percentiles are per pair, not per RPC."""
    phases = ("observe", "prepare", "commit", "other")
    keys = tuple(f"gro2_{p}_{k}" for p in phases for k in ("calls", "ns"))
    if not any(key in row for row in samples for key in keys):
        return None  # Legacy binaries have only the aggregate transport time.
    for row in samples:
        if any(type(row.get(k)) is not int or row[k] < 0 for k in keys):
            raise RuntimeError("incomplete GRO2 quorum phase measurements")
        calls = sum(row[f"gro2_{p}_calls"] for p in phases)
        ns = sum(row[f"gro2_{p}_ns"] for p in phases)
        if (calls != row.get("gro2_quorum_transactions") or ns != row.get("gro2_quorum_ns")
                or (calls > 0) != enabled
                or any(bool(row[f"gro2_{p}_calls"]) != bool(row[f"gro2_{p}_ns"])
                       for p in phases)):
            raise RuntimeError("inconsistent GRO2 quorum phase totals")
    if not enabled:
        return None
    result = {}
    for p in phases:
        calls = sum(row[f"gro2_{p}_calls"] for row in samples)
        times = [row[f"gro2_{p}_ns"] for row in samples]
        result[p] = dict(calls=calls, total_ns=sum(times),
                         mean_ns_per_call=sum(times)/calls if calls else None,
                         p50_ns_per_pair=median(times),
                         p99_ns_per_pair=nearest_rank(times, .99),
                         p999_ns_per_pair=nearest_rank(times, .999))
    return result


def process_timing_summary(samples: list[dict], process: bool, quorum: bool) -> dict:
    keys = ("gro2_process_roundtrip_ns", "gro2_process_service_ns", "gro2_quorum_ns")
    totals = dict.fromkeys(keys, 0)
    for sample in samples:
        # Older in-process fixtures omitted all three wall clocks.
        if not process and not any(key in sample for key in keys):
            continue
        for key in keys:
            value = sample.get(key)
            if type(value) is not int or value < 0:
                raise RuntimeError(f"missing or invalid GRO2 process timing: {key}")
            totals[key] += value
        trip, service, transport = (sample[key] for key in keys)
        if (trip < service or service < transport or (trip > 0) != process or
                (service > 0) != process or (transport > 0) != quorum):
            raise RuntimeError("inconsistent GRO2 process timing or backend")
    return {
        **{key + "_total": value for key, value in totals.items()},
        "gro2_process_residual_ns_total": (
            totals["gro2_process_roundtrip_ns"] - totals["gro2_process_service_ns"]),
        "gro2_process_timing_scope": (
            "Wall time summed over all requests in measured pairs. Client send through "
            "reply includes child service, which includes quorum transport. Do not add "
            "nested times. Roundtrip minus service includes IPC, scheduling and packet handling."
            if process else None),
    }


def validate_witness(sample: dict, enabled: bool, rotations: int, *, reserved: bool = False) -> None:
    # Older non-witness fixtures have no witness counters. Reject partial sets.
    if not enabled and not any(key in sample for key in WITNESS_KEYS):
        return
    values = [sample.get(key) for key in WITNESS_KEYS]
    if any(type(value) is not int or value < 0 for value in values):
        raise RuntimeError("missing or invalid GRO2 witness metrics")
    checks, read, syncs = values
    if not enabled:
        if any(values):
            raise RuntimeError("unexpected GRO2 witness activity")
        return
    total = sample.get("gro2_bytes_read")
    if (not checks or read < (264 if reserved else 232) * checks or type(total) is not int or read > total or
            syncs != (4 if reserved else 2) + rotations):
        raise RuntimeError("GRO2 witness verification or sync mismatch")


def validate_history_layers(sample: dict, minimum_bytes: int = 1, *,
                            parallel_history: bool = False) -> None:
    for key in LAYER_KEYS:
        value = sample.get(key)
        if type(value) is not int or value < 0:
            raise RuntimeError(f"missing or invalid history timing: {key}")
    elapsed = sample["gro2_archive_compare_ns"]
    compared = sample["gro2_archive_compare_bytes"]
    if bool(compared) != bool(elapsed) or (
            not sample["gro2_archive_hash_ns"] and compared < minimum_bytes):
        raise RuntimeError("incomplete archive comparison evidence")
    # Comparison sums per-lane intervals, including descheduling. Hashing
    # runs separately. Only the two explicit parallel formats lend the
    # replica to all four lanes of Gro2HistoryReaderV1.
    available = sample["gro2_archive_validation_ns"] - sample["gro2_archive_hash_ns"]
    if elapsed > (4 if parallel_history else 1) * available:
        raise RuntimeError("archive comparison or hashing exceeds available time")


def validate_archive_reads(sample: dict, physical: int, *, packed: bool,
                           tiered: bool, rotations: int, parallel_history: bool = False) -> None:
    # Earlier non-tiered fixtures omitted all three counters.
    if tiered or any(key in sample for key in TIERED_KEYS):
        counters = [sample.get(key) for key in TIERED_KEYS]
        if any(type(n) is not int or n < 0 for n in counters):
            raise RuntimeError("invalid or partial GRO2 tiered counters")
        checks, runs, payload = counters
        if not tiered and any(counters):
            raise RuntimeError("tiered checks on a full-verification writer")
        if tiered and (not checks or bool(runs) != bool(payload) or payload < 2 * physical * runs):
            raise RuntimeError("missing tiered checks or incomplete cold audit")
    if not physical:
        return  # No explicit history was seeded.
    full = True
    if tiered:
        historical = sample.get("gro2_historical_ready_reads")
        if type(historical) is not int or historical < 0:
            raise RuntimeError("missing or invalid GRO2 historical dependency count")
        full = bool(rotations or historical)
    validate_history_layers(sample, physical if full else 0, parallel_history=parallel_history)
    compared = sample["gro2_archive_compare_bytes"]
    if not full and (compared or sample["gro2_archive_hash_ns"]):
        raise RuntimeError("unexpected archive payload scan during an active-only operation")
    if (compared % physical or compared > sample["gro2_archive_bytes_read"] or
            compared > sample["gro2_bytes_read"] or (full and packed and not compared)):
        raise RuntimeError("incomplete GRO2 prefix reads")


def claim_fence_summary(rows: list[dict]) -> dict | None:
    """Only the single-writer fixture can attribute a process total to one pair."""
    field = "claim_fence_acquire_ns"
    if not any(field in row for row in rows):
        return None
    times = []
    for row in rows:
        elapsed, service = row.get(field), row.get("claim_service_ns")
        if (type(elapsed) is not int or type(service) is not int or
                not 0 <= elapsed <= service):
            raise ValueError("inconsistent Claim publication fence metrics")
        times.append(elapsed)
    peak = max(times)
    return {"samples": len(times), "acquire_total_ns": sum(times),
            "acquire_p50_ns": nearest_rank(times, .5),
            "acquire_p99_ns": nearest_rank(times, .99),
            "acquire_max_ns": peak, "first_peak_pair": times.index(peak) + 1}


def serial_clock_summary(rows: list[dict], rate: int) -> dict | None:
    """Split each planned-to-completion interval in the sequential test driver."""
    keys = ("scheduled_ns", "started_ns", "completed_ns")
    # Earlier drivers emitted queue/service only. The three gap fields
    # distinguish the complete seven-phase protocol from those streams.
    gaps = ("before_ready", "ready_to_claim", "after_claim")
    detailed = any(name + "_ns" in row for row in rows for name in gaps)
    phases = {name: [] for name in (*gaps, "ready_queue", "ready_service",
                                    "claim_queue", "claim_service")} if detailed else {}
    if not detailed and not any(key in row for row in rows for key in keys):
        return None  # Old binaries have only millisecond completion times.
    if type(rate) is not int or rate <= 0:
        raise ValueError("rate must be a positive integer")
    previous = 0
    parts = {name: [] for name in
             ("previous_work", "dispatch_gap", "processing", "schedule_to_finish")}
    for i, row in enumerate(rows):
        if not all(type(row.get(k)) is int for k in (*keys, "completed_pairs", "elapsed_ms")):
            raise RuntimeError("incomplete or invalid serial driver clock")
        due, start, finish = (row[k] for k in keys)
        if (row["completed_pairs"] != i + 1 or due != i * 1_000_000_000 // rate or
                start < max(previous, due) or finish < start or
                finish // 1_000_000 != row["elapsed_ms"]):
            raise RuntimeError(f"inconsistent serial driver clock at pair {i+1}")
        if detailed:
            spans = [row.get(name + "_ns") for name in phases]
            if any(type(n) is not int or n < 0 for n in spans) or sum(spans) != finish - start:
                raise RuntimeError(f"inconsistent processing phases at pair {i+1}")
            for values, span in zip(phases.values(), spans):
                values.append(span)
        parts["previous_work"].append(max(0, previous - due))
        # Includes observer/driver work and late wake-ups, not just the OS scheduler.
        parts["dispatch_gap"].append(start - max(previous, due))
        parts["processing"].append(finish - start)
        parts["schedule_to_finish"].append(finish - due)
        previous = finish

    def statistics(series):
        return {name: dict(total_ns=sum(values), max_ns=max(values),
                           p50_ns=nearest_rank(values, 0.5), p99_ns=nearest_rank(values, 0.99))
                for name, values in series.items()}

    result = statistics(parts)
    result["already_due"] = sum(delay > 0 for delay in parts["previous_work"])
    if detailed:
        result["processing_phases"] = statistics(phases)
    return result


def reserved_performance(rows: list[dict]) -> dict:
    """ADR 0031 observed costs for a complete maximum-history G2W6 long run."""
    if len(rows) != 6000 or not serial_clock_summary(rows, 20):
        raise RuntimeError("missing G2W6 long run or serial clock")
    span = 2048  # Two frames per pair, 4096 frames per generation.
    fields = ("gro2_process_read_bytes", "gro2_archive_bytes_read")
    for i, row in enumerate(rows):
        gen, slot = divmod(i, span)
        rotate = int(gen > 0 and slot == 0)
        expected = dict(active_segment_frames=4096, packed_history_bytes=3987010,
                        gro2_frame_bytes=404, rotations_started=gen, rotations_finished=gen,
                        manifest_commits=rotate, gro2_tiered_checks=0, unresolved=0,
                        gro2_archive_compare_bytes=(42 if rotate else 17)*3987010)
        if slot:
            expected.update(gro2_process_requests=16, gro2_quorum_transactions=20)
        if (any(type(row.get(k)) is not int or row[k] != v for k, v in expected.items())
                or any(type(row.get(k)) is not int or row[k] <= 0
                       for k in (*fields, "gro2_bytes_read"))
                or row[fields[0]] != row[fields[1]] + row["gro2_bytes_read"]
                or row["completed_ns"] <= row["started_ns"]):
            raise RuntimeError(f"inconsistent G2W6 coverage at pair {i+1}")

    # Match equal active offsets, excluding genesis and both rotation pairs.
    # Keep the process total and archive component separate so one cannot
    # mask growth in the other. Three generations cannot prove asymptotics.
    growth = {}
    for field in fields:
        bands = []
        for start in (span, 2*span):
            deltas = [rows[i][field] - rows[i-span][field]
                      for i in range(start+1, min(len(rows), start+span))]
            bands.append(dict(samples=len(deltas), minimum=min(deltas), maximum=max(deltas)))
        extrema = [b[k] for b in bands for k in ("minimum", "maximum")]
        finding = ("constant_positive_step" if min(extrema) == max(extrema) > 0 else
                   "no_increase_observed" if max(extrema) <= 0 else "inconclusive")
        growth[field] = dict(finding=finding, adjacent_generation_deltas=bands)

    # Use the entire second rotating pair, not just its seven worker phases.
    second = rows[2*span]
    duration = second["completed_ns"] - second["started_ns"]
    failures = [field for field in fields if growth[field]["finding"] != "no_increase_observed"]
    if duration >= 50_000_000:
        failures.append("second_rotation_pair_ns")
    return dict(second_rotation_pair=second["completed_pairs"], second_rotation_pair_ns=duration,
                read_growth=growth, failures=failures,
                scope="Observed G2W6 pairs only. Does not certify bounded reads or independent storage.")


def reserved_pacing(rows: list[dict]) -> dict:
    # At exactly 20 offers/s, a rolling shortfall measures a change in
    # outstanding work. It cannot estimate saturated service capacity.
    interval = 50_000_000
    delays = [r["completed_ns"] - r["scheduled_ns"] for r in rows]
    window = completion_windows([r["elapsed_ms"] for r in rows], 300)
    start = window["rolling_min_1s_start_ms"] * 1_000_000

    def pending(edge):
        return sum(r["scheduled_ns"] < edge <= r["completed_ns"] for r in rows)

    return dict(response_over_50ms=sum(d > interval for d in delays),
                  processing_over_50ms=sum(r["completed_ns"] - r["started_ns"] > interval for r in rows),
                  worst_start_ms=start // 1_000_000, worst_completed=window["rolling_min_1s"],
                  pending_before=pending(start), pending_after=pending(start + 1_000_000_000))


def standard_reserved_geometry(history_format, history_pairs, frames, rate):
    return (history_format == "packed-varied-reserved" and history_pairs == MAX_PACKED_HISTORY_PAIRS
            and frames == 4096 and rate == 20)


def offer_window_counts(elapsed_ms: list[int], duration: int) -> list[int]:
    """Count completions in consecutive 10s intervals clipped to [0, duration)."""
    counts = [0] * ((duration + 9) // 10)
    previous = 0
    for elapsed in elapsed_ms:
        if type(elapsed) is not int or elapsed < previous:
            raise RuntimeError("invalid or decreasing completion timestamp")
        previous = elapsed
        # The fixture truncates milliseconds. A sample at the endpoint may be late.
        if elapsed < duration * 1000:
            counts[elapsed // 10000] += 1
    return counts


def _rolling_deficit(stamps: list[int], duration: int, target: int,
                     expected_min: int, expected_start: int) -> dict:
    """Independently count overlapping windows. Summed gaps are not lost orders."""
    if type(target) is not int or target <= 0:
        raise ValueError("rolling target must be a positive integer")
    total = (duration - 1) * 1000 + 1
    edges = {0: 0, total: 0}
    for stamp in stamps:
        if stamp >= duration * 1000:
            break
        # A completion x belongs to [t,t+1000) exactly for x-999 <= t <= x.
        enter, leave = max(0, stamp - 999), min(total, stamp + 1)
        edges[enter] = edges.get(enter, 0) + 1
        edges[leave] = edges.get(leave, 0) - 1
    starts = sorted(edges)
    active = 0
    minimum, worst = len(stamps) + 1, 0
    histogram = {}
    for start, end in zip(starts, starts[1:]):
        active += edges[start]
        if active < minimum:
            minimum, worst = active, start
        gap = max(0, target - active)
        histogram[gap] = histogram.get(gap, 0) + end - start
    if (minimum, worst) != (expected_min, expected_start):
        raise RuntimeError("inconsistent rolling minimum or earliest window")

    def completion(index):
        if 0 <= index < len(stamps):
            return dict(pair=index + 1, elapsed_ms=stamps[index])
        return None

    left = bisect_left(stamps, worst)
    right = left + minimum
    return dict(target_pps=target, total_windows=total,
                windows_below_target=total - histogram.get(0, 0),
                missing_pair_windows=sum(g * n for g, n in histogram.items()),
                windows_by_deficit={str(g): n for g, n in histogram.items()},
                worst_window=dict(
                    start_ms=worst, end_exclusive_ms=worst + 1000, completed_pairs=minimum,
                    missing_pairs=max(0, target - minimum), before=completion(left - 1),
                    first=completion(left) if minimum else None,
                    last=completion(right - 1) if minimum else None, after=completion(right)))


def completion_windows(elapsed_ms: list[int], duration: int, target_pps: int | None = None) -> dict:
    """Measure only full one-second windows inside the scheduled trial."""
    if type(duration) is not int or duration <= 0:
        raise ValueError("duration must be positive whole seconds")
    counts = offer_window_counts(elapsed_ms, duration)  # validates sorted integer timestamps
    seconds = [0] * duration
    stop = duration * 1000
    rolling_min = bisect_left(elapsed_ms, 1000)
    worst_start = 0
    for stamp in elapsed_ms:
        if stamp >= stop:
            break
        seconds[stamp // 1000] += 1
        # The count can only drop when the left edge passes a completion.
        # Check t=0 above and every such edge, including ties and empty windows.
        start = stamp + 1
        if start + 1000 <= stop:
            n = bisect_left(elapsed_ms, start + 1000) - bisect_left(elapsed_ms, start)
            if n < rolling_min:
                rolling_min, worst_start = n, start
    report = {
        "completed_in_offer_window": sum(counts),
        "completed_per_10s_in_offer_window": counts,
        "fixed_min_1s": min(seconds),
        "rolling_min_1s": rolling_min,
        "rolling_min_1s_start_ms": worst_start,
        "offer_window_scope": "Full [t,t+1000) ms windows at fixed 1s and rolling 1ms "
                              "steps. Consecutive 10s counts clip at the deadline. Excludes drain.",
    }
    if target_pps is not None:
        report["rolling_deficit"] = _rolling_deficit(
            elapsed_ms, duration, target_pps, rolling_min, worst_start)
    return report


def run_trial(binary: Path, output: Path, duration: int, rate: int,
              interval: float, storage_cap: int, revision: str,
              build_type: str, active_segment_frames: int | None = None,
              history_pairs: int | None = None,
              archive_segment_frames: int | None = None,
              history_format: str = "frames", quorum_port: int | None = None,
              quorum_cluster_id: int | None = None, *,
              rolling_target: int | None = None) -> dict[str, object]:
    if history_format not in HISTORY_FORMATS:
        raise ValueError("invalid history format")
    packed = history_format != "frames"
    quorum_args = quorum_arguments(history_format, quorum_port, quorum_cluster_id)
    quorum = history_format in QUORUM_FORMATS
    tiered = history_format == "packed-varied-tiered"
    process_backend = quorum or history_format == "packed-varied-process"
    witness = process_backend or history_format == "packed-varied-witness"
    varied = witness or history_format == "packed-varied"
    if packed and (not history_pairs or not 1 <= history_pairs <= MAX_PACKED_HISTORY_PAIRS or
                   archive_segment_frames is not None):
        raise ValueError("packed genesis requires history and fixes its own archive geometry")
    expected_pairs = duration * rate
    if not (1 <= duration <= 3600 and 1 <= rate <= 100 and expected_pairs <= MAX_SOAK_PAIRS):
        raise ValueError("trial exceeds the fixture duration, rate or pair limits")
    frames = 1 if active_segment_frames is None else active_segment_frames
    command = [str(binary), "owner-loop-soak", str(duration), str(rate)]
    archive_frames = 1 if history_pairs is None else (archive_segment_frames or 128)
    if active_segment_frames is not None or history_pairs is not None:
        command.append(str(frames))
    if history_pairs is not None:
        command.append(str(history_pairs))
        if packed:
            archive_frames = history_pairs * 2
            command.append(history_format)
            command.extend(quorum_args)
        elif archive_segment_frames is not None:
            command.append(str(archive_segment_frames))
    proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, bufsize=1)
    assert proc.stdout is not None and proc.stderr is not None
    process_io_start = process_disk_io_bytes(proc.pid)
    samples_path = output / f"persistent-soak-{duration}s-{rate}pps.jsonl"
    samples: list[dict[str, object]] = []
    latest_completed = 0
    steady_started = False
    # The offer window can end well before the serial worker drains.
    # Give explicit history trials up to two seconds per pair beyond it.
    timeout = duration + max(300, 2 * expected_pairs if history_pairs else 0)
    deadline = time.monotonic() + timeout
    next_rss = time.monotonic()
    with proc.stdout, proc.stderr, samples_path.open("w", encoding="utf-8") as raw:
        def record_fixture_output(line: str) -> None:
            nonlocal steady_started, latest_completed
            record = json.loads(line)
            if record.get("type") == "steady_start":
                steady_started = True
                record["steady_window"] = True
            elif record.get("type") == "sample":
                record["steady_window"] = True
                latest_completed = int(record["completed_pairs"])
                if int(record["fixture_bytes"]) > storage_cap:
                    proc.kill()
                    raise RuntimeError("fixture storage cap exceeded")
            raw.write(json.dumps(record, sort_keys=True) + "\n")
            raw.flush()
            samples.append(record)

        with selectors.DefaultSelector() as selector:
            selector.register(proc.stdout, selectors.EVENT_READ)
            while proc.poll() is None:
                now = time.monotonic()
                if now >= deadline:
                    proc.kill()
                    proc.wait()
                    raise TimeoutError(f"soak timed out after {timeout}s")
                for key, _ in selector.select(min(0.2, max(0.01, next_rss-now))):
                    line = key.fileobj.readline()
                    if line:
                        record_fixture_output(line)
                now = time.monotonic()
                if now >= next_rss and proc.poll() is None:
                    process_io = process_disk_io_bytes(proc.pid)
                    record = {
                        "type": "rss_sample",
                        "utc": datetime.now(timezone.utc).isoformat(),
                        "rss_bytes": rss_bytes(proc.pid),
                        "process_diskio_bytes_read": process_io[0] if process_io else None,
                        "process_diskio_bytes_written": process_io[1] if process_io else None,
                        "completed_pairs": latest_completed,
                        "steady_window": steady_started,
                    }
                    raw.write(json.dumps(record, sort_keys=True) + "\n")
                    raw.flush()
                    samples.append(record)
                    next_rss = now + interval
        # A finished child can still have samples in the pipe or reader buffer.
        for line in proc.stdout:
            record_fixture_output(line)
        stderr = proc.stderr.read()
        if proc.wait() != 0:
            # Keep the original samples and failure together. Do not count
            # the diagnostic as a completion or generate a passing report.
            prefixes = ("persistent owner batch failure ", "persistent owner fault ")
            diagnostic = next((line for line in reversed(stderr.splitlines())
                               if line.startswith(prefixes)), None)
            failure = {"type": "fixture_failure", "exit_code": proc.returncode,
                       "completed_pairs": latest_completed, "expected_pairs": expected_pairs,
                       "owner_diagnostic": diagnostic}
            raw.write(json.dumps(failure, sort_keys=True) + "\n")
            raise RuntimeError(f"fixture exited {proc.returncode}: {stderr[-4000:]}")
    completed = [int(s["completed_pairs"]) for s in samples
                 if s.get("type") == "sample"]
    if not steady_started or completed != list(range(1, expected_pairs + 1)):
        raise RuntimeError(f"incomplete run: {len(completed)} samples, expected {expected_pairs}; {stderr[-1000:]}")
    rss = [int(s["rss_bytes"]) for s in samples
           if s.get("type") == "rss_sample" and s.get("steady_window")
           and s.get("rss_bytes") is not None]
    process_io_samples = [s for s in samples
                          if s.get("type") == "rss_sample" and
                          s.get("process_diskio_bytes_read") is not None and
                          s.get("process_diskio_bytes_written") is not None]
    process_io_last = (
        (int(process_io_samples[-1]["process_diskio_bytes_read"]),
         int(process_io_samples[-1]["process_diskio_bytes_written"]))
        if process_io_samples else None)
    queue_depths = [int(s["request_depth"])+int(s["completion_depth"])+int(s["unresolved"])
                    for s in samples if s.get("type") == "sample"]
    route_samples = [s for s in samples if s.get("type") == "sample"]
    def latency_quantile(key: str, quantile: float) -> int | None:
        values = [int(sample[key]) for sample in route_samples]
        return nearest_rank(values, quantile) if values else None
    encoded = route_samples[0].get("packed_history_bytes", 0)
    if type(encoded) is not int or (not 0 < encoded <= 32*1024*1024 if packed else encoded != 0):
        raise RuntimeError("unexpected packed history length")
    first_seed = 10_000 if expected_pairs <= 5000 else 1_000_000
    physical = encoded or (history_pairs or 0) * 808
    previous_rotations = 0
    for sample in route_samples:
        if (sample.get("first_seeded_route", 10_000) != first_seed or
                sample.get("packed_history_bytes", 0) != encoded or
                sample.get("varied_history", False) is not varied or
                sample["gro2_frame_bytes"] != 404):
            raise RuntimeError("inconsistent GRO2 archive format")
        pair = int(sample["completed_pairs"])
        expected_rotations = (2 * pair - 1) // frames
        if (int(sample.get("active_segment_frames", 1)) != frames or
                int(sample.get("archive_segment_frames", 1)) != archive_frames or
                int(sample["rotations_started"]) != expected_rotations or
                int(sample["rotations_finished"]) != expected_rotations):
            raise RuntimeError(f"GRO2 segment geometry mismatch at pair {pair}: {sample}")
        validate_process_metrics(sample, process_backend)
        validate_quorum_metrics(sample, quorum)
        rotations = expected_rotations - previous_rotations
        validate_witness(sample, witness, rotations, reserved=history_format == "packed-varied-reserved")
        validate_archive_reads(
            sample, physical, packed=packed, tiered=tiered, rotations=rotations,
            parallel_history=history_format in ("packed-varied-quorum-readers", "packed-varied-reserved"))
        previous_rotations = expected_rotations
        expected_route_bytes = 2 * int(sample["gro2_frame_bytes"])
        if history_pairs is not None and (
                int(sample["route_frame_bytes_appended"]) != pair * expected_route_bytes or
                int(sample["logical_route_offset_bytes"]) !=
                (history_pairs + pair) * expected_route_bytes):
            raise RuntimeError(f"unexpected retained history or append size at pair {pair}")
        if (int(sample["gro2_bytes_written"]) != expected_route_bytes or
                int(sample["gro2_durable_syncs"]) != 2 or
                int(sample["gro2_file_growth_bytes"]) != expected_route_bytes or
                int(sample["gro2_write_measurement_errors"]) != 0):
            raise RuntimeError(
                "GRO2 write attribution mismatch at pair "
                f"{sample['completed_pairs']}: {sample}")
    pair_service = [int(s["ready_service_ns"])+int(s["claim_service_ns"])
                    for s in route_samples]
    midpoint = len(pair_service)//2
    first_service = pair_service[:max(1, midpoint)]
    second_service = pair_service[midpoint:]
    windows = completion_windows([s["elapsed_ms"] for s in route_samples], duration,
                                 rate if rolling_target is None else rolling_target)
    scheduled_lag = [max(0, int(s["elapsed_ms"])-
                         int((int(s["completed_pairs"])-1)*1000/rate))
                     for s in route_samples]
    first_service_median = median(first_service) if first_service else None
    second_service_median = median(second_service) if second_service else None
    report = {
        "duration_seconds": duration,
        "last_completion_ms": int(route_samples[-1]["elapsed_ms"]),
        "serial_driver_clock": serial_clock_summary(route_samples, rate),
        "claim_publication_fence": claim_fence_summary(route_samples),
        "history_format": history_format,
        "storage_profile": storage_profile(route_samples, history_format),
        "gro2_tiered_enabled": tiered,
        **{key + "_total": sum(sample.get(key, 0) for sample in route_samples)
           for key in TIERED_KEYS},
        "gro2_tiered_scope": (
            "Foreground checks exclude periodic audits. Audit payload bytes cover both packed "
            "copies and sealed generations in completed scans. Report separately from request "
            "read bytes and archive comparison time." if tiered else None),
        "gro2_quorum_enabled": quorum,
        "gro2_quorum_phases": quorum_phase_summary(route_samples, quorum),
        "gro2_quorum_transactions_total": sum(
            sample.get("gro2_quorum_transactions", 0) for sample in route_samples),
        "gro2_quorum_endpoint": f"127.0.0.1:{quorum_port}" if quorum else None,
        "gro2_quorum_cluster_id": str(quorum_cluster_id) if quorum else None,
        "gro2_quorum_scope": (
            "Transactions from the storage child over measured pairs. Process CPU, RSS and "
            "disk I/O metrics exclude the external quorum service." if quorum else None),
        "gro2_process_enabled": process_backend,
        **process_timing_summary(route_samples, process_backend, quorum),
        **dependency_summary(route_samples),
        **{key + "_total": sum(sample.get(key, 0) for sample in route_samples)
           for key in PROCESS_KEYS},
        "gro2_process_scope": (
            "Storage child requests, IPC bytes and CPU ns summed over measured pairs. "
            "Process read bytes equal GRO2 pread plus archive bytes. Frame writes, syncs "
            "and fsync wall times include the storage child. Do not add remote reads twice."
            if process_backend else "In-process GRO2 storage."),
        "gro2_witness_enabled": witness,
        **{key + "_total": sum(sample.get(key, 0) for sample in route_samples)
           for key in WITNESS_KEYS},
        "gro2_witness_scope": ("Local file outside the packed directory. Witness reads "
                               "are part of GRO2 pread bytes. Witness sync counts exclude "
                               "genesis, reopen and active WAL frame syncs."),
        "packed_bytes_per_copy": encoded or None,
        "completed_per_second": 1000*expected_pairs/max(1, int(route_samples[-1]["elapsed_ms"])),
        "first_seeded_route": first_seed,
        **windows,
        "peak_intercompletion_ms": max([int(route_samples[0]["elapsed_ms"])] + [
            b["elapsed_ms"] - a["elapsed_ms"] for a, b in zip(route_samples, route_samples[1:])]),
        "manifest_publication": manifest_summary(route_samples),
        "read_slopes": read_slopes(route_samples, frames),
        "layer_latency_ns": {
            key: {label: latency_quantile(key, q)
                  for label, q in (("p50", .5), ("p99", .99), ("p99_9", .999))}
            for key in LAYER_KEYS
            if key.endswith("_ns") and all(key in sample for sample in route_samples)
        },
        "archive_compare_bytes_total": sum(s["gro2_archive_compare_bytes"] for s in route_samples)
            if all("gro2_archive_compare_bytes" in s for s in route_samples) else None,
        "archive_hash_scope": "hash and compare included in summed file validation times",
        "offered_rate_pairs_per_second": rate,
        "expected_and_completed_pairs": expected_pairs,
        "active_segment_frames": frames,
        "archive_segment_frames": archive_frames,
        "initial_history_pairs": history_pairs if history_pairs is not None else 1,
        "rotations_finished": int(route_samples[-1]["rotations_finished"]),
        "rss_observed_peak_bytes": max(rss) if rss else None,
        "rss_steady_samples": len(rss),
        "rss_first_half_median_bytes": median(rss[:max(1, len(rss)//2)]) if rss else None,
        "rss_second_half_median_bytes": median(rss[len(rss)//2:]) if rss else None,
        "queue_depth_peak": max(queue_depths, default=0),
        "queue_depth_final": queue_depths[-1] if queue_depths else None,
        "route_service_pair_p50_ns": nearest_rank(pair_service, 0.50) if pair_service else None,
        "route_service_pair_p95_ns": nearest_rank(pair_service, 0.95) if pair_service else None,
        "route_service_pair_p99_ns": nearest_rank(pair_service, 0.99) if pair_service else None,
        "route_service_pair_p99_9_ns": nearest_rank(pair_service, 0.999) if pair_service else None,
        "ready_service_p50_ns": latency_quantile("ready_service_ns", 0.50),
        "ready_service_p99_ns": latency_quantile("ready_service_ns", 0.99),
        "ready_service_p99_9_ns": latency_quantile("ready_service_ns", 0.999),
        "claim_service_p50_ns": latency_quantile("claim_service_ns", 0.50),
        "claim_service_p99_ns": latency_quantile("claim_service_ns", 0.99),
        "claim_service_p99_9_ns": latency_quantile("claim_service_ns", 0.999),
        "ready_queue_p50_ns": latency_quantile("ready_queue_ns", 0.50),
        "ready_queue_p99_ns": latency_quantile("ready_queue_ns", 0.99),
        "claim_queue_p50_ns": latency_quantile("claim_queue_ns", 0.50),
        "claim_queue_p99_ns": latency_quantile("claim_queue_ns", 0.99),
        "ready_fsync_p50_ns": latency_quantile("ready_fsync_ns", 0.50),
        "ready_fsync_p99_ns": latency_quantile("ready_fsync_ns", 0.99),
        "claim_fsync_p50_ns": latency_quantile("claim_fsync_ns", 0.50),
        "claim_fsync_p99_ns": latency_quantile("claim_fsync_ns", 0.99),
        # The fixture resets GRO2 read counters before each pair.
        "gro2_pread_bytes_total": sum(int(s["gro2_bytes_read"]) for s in route_samples),
        "gro2_archive_bytes_total": sum(int(s["gro2_archive_bytes_read"]) for s in route_samples),
        "gro2_cut_store_bytes_total": sum(
            int(s["gro2_cut_store_bytes_read"]) for s in route_samples),
        "gro2_pread_calls_total": sum(int(s["gro2_pread_calls"]) for s in route_samples),
        "gro2_cut_store_bytes_scope": (
            "successfully verified retained cut-store content; subset of GRO2 pread bytes; "
            "excludes failed or partial reads and metadata calls"),
        "latency_quantile_method": "nearest-rank; p99.9 is the maximum for fewer than 1000 samples",
        "owner_network_latency_scope": (
            "not measured by this fixture; worker service, queue wait and fsync are separate"),
        "route_service_first_half_median_ns": first_service_median,
        "route_service_second_half_median_ns": second_service_median,
        "route_service_trend": (
            "inconclusive" if first_service_median is None or second_service_median is None else
            "growing" if second_service_median > first_service_median*1.10 else "not_growing"),
        "producer_schedule_lag_peak_ms": max(scheduled_lag, default=None),
        "producer_schedule_lag_final_ms": scheduled_lag[-1] if scheduled_lag else None,
        "fixture_bytes_peak": max((int(s["fixture_bytes"]) for s in samples
                                   if s.get("type") == "sample"), default=None),
        "fixture_bytes_final": next((int(s["fixture_bytes"]) for s in reversed(samples)
                                      if s.get("type") == "sample"), None),
        "gro2_frame_write_calls_total": sum(int(s["gro2_write_calls"])
            for s in route_samples),
        "gro2_frame_bytes_written_total": sum(int(s["gro2_bytes_written"])
            for s in route_samples),
        "gro2_successful_durable_syncs_total": sum(int(s["gro2_durable_syncs"])
            for s in route_samples),
        "gro2_synced_file_growth_bytes_total": sum(int(s["gro2_file_growth_bytes"])
            for s in route_samples),
        "gro2_write_measurement_errors_total": sum(
            int(s["gro2_write_measurement_errors"]) for s in route_samples),
        "gro2_write_attribution_scope": (
            "GRO2 active WAL frame write syscalls and fstat file-size growth "
            "observed after each successful frame fsync; excludes directory, "
            "manifest, metadata, filesystem and device-layer writes"),
        "process_diskio_counter_source": (
            "macOS proc_pid_rusage RUSAGE_INFO_V2" if platform.system() == "Darwin" else
            "Linux /proc/<pid>/io read_bytes/write_bytes" if platform.system() == "Linux" else
            "unavailable"),
        "process_diskio_bytes_read_observed_delta": (
            max(0, process_io_last[0]-process_io_start[0])
            if process_io_start and process_io_last else None),
        "process_diskio_bytes_written_observed_delta": (
            max(0, process_io_last[1]-process_io_start[1])
            if process_io_start and process_io_last else None),
        "process_diskio_counter_scope": (
            "Client-only disk I/O across the benchmark client's files. Excludes the separate "
            "GRO2 storage process. For GRO2 read and frame-write totals use fixture counters."
            if process_backend else
            "process-accounted disk I/O for the fixture child across its files; not limited "
            "to GRO2 and not a device-layer write-amplification measurement"),
        "process_rss_scope": ("Client-only RSS excluding the separate GRO2 storage process."
                              if process_backend else "Fixture process RSS."),
        "process_diskio_sample_count": len(process_io_samples),
        "raw_samples": str(samples_path),
        "stderr": stderr,
        "source_revision": revision,
        "dirty_diff_sha256": git_diff_sha256(),
        "working_tree_status": run_metadata(["git", "status", "--short"]),
        "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
        "os": platform.platform(),
        "compiler": run_metadata(["c++", "--version"]).splitlines()[0],
        "build_type": build_type,
        "sampling_interval_seconds": interval,
        "temporary_storage_cap_bytes": storage_cap,
        "process_rss_is_sampled_not_guaranteed_peak": True,
    }
    if duration == 300 and standard_reserved_geometry(history_format, history_pairs, frames, rate):
        report["reserved_performance"] = reserved_performance(route_samples)
        report["reserved_pacing"] = reserved_pacing(route_samples)
    return report


def median(values: list[int]) -> int:
    ordered = sorted(values)
    middle = len(ordered)//2
    if len(ordered) % 2:
        return ordered[middle]
    return (ordered[middle-1]+ordered[middle])//2


def nearest_rank(values: list[int], quantile: float) -> int:
    if not values or not 0 < quantile <= 1:
        raise ValueError("values and quantile in (0,1] required")
    ordered = sorted(values)
    index = max(0, int((len(ordered)*quantile)+0.999999999)-1)
    return ordered[index]


def tiered_diagnostics(seconds: int, paced_ns: list[int], busy_ns: list[int]) -> dict:
    """Compare complete matched G2W5 runs at 20/s and 100/s after capture.

    The caller verifies source, clock origin, rate, format and storage checks.
    This never replaces the lab's original offer-window verdict.
    """
    if type(seconds) is not int or seconds not in (30, 300):
        raise ValueError("expected a 30s or 300s paced trial")
    n = seconds * 20
    for times, interval in ((paced_ns, 50_000_000), (busy_ns, 10_000_000)):
        if len(times) != n or any(type(end) is not int or end <= i * interval or
                                  (i and end <= times[i-1]) for i, end in enumerate(times)):
            raise ValueError("incomplete or inconsistent tiered timings")

    minimum = None
    # Count every complete millisecond-stepped second from time zero to
    # the final completion, including the tail after input stops. A new
    # minimum can only start at zero or just after a completion leaves.
    if all(end > (i+1)*10_000_000 for i, end in enumerate(busy_ns[:-1])):
        ms = [end // 1_000_000 for end in busy_ns]
        minimum = min(bisect_left(ms, start+1000) - bisect_left(ms, start)
                      for start in [0] + [t+1 for t in ms if t+1001 <= ms[-1]])

    interval = 50_000_000
    response = [end - i*interval for i, end in enumerate(paced_ns)]
    p99 = nearest_rank(response, .99)
    # At the first missed next release, outstanding work starts accumulating.
    # A recovered interval ends at the first completion back within budget.
    episodes = recovered = 0
    start = None
    for i, delay in enumerate(response):
        if delay > interval:
            if start is None:
                start = (i+1)*interval
                episodes += 1
        elif start is not None:
            recovered = max(recovered, paced_ns[i] - start)
            start = None
    return dict(capacity_min_1s=minimum, capacity_met=None if minimum is None else minimum >= 20,
                response_p99_ns=p99, response_max_ns=max(response), p99_within_interval=p99 <= interval,
                over_interval=sum(t > interval for t in response), overdue_episodes=episodes,
                max_recovered_ns=recovered, open_overdue_since_ns=start,
                outstanding_at_deadline=n-bisect_left(paced_ns, n*interval))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--output-dir", required=True, type=Path)
    parser.add_argument("--durations", nargs=2, required=True, type=int,
                        metavar=("SHORT_SECONDS", "LONG_SECONDS"))
    parser.add_argument("--rate", required=True, type=int,
                        help="fixed offered route pairs per second")
    parser.add_argument("--require-on-time", action="store_true",
                        help="write both reports and fail if any pair finishes at or after "
                             "the end of its trial's offer window")
    parser.add_argument("--require-rolling-pps", type=int, metavar="MIN",
                        help="write both reports and fail if any full rolling second "
                             "(1 ms steps) has fewer than MIN completions")
    parser.add_argument("--history-pairs", type=int,
                        help=f"seed up to 32768 pairs for frames or {MAX_PACKED_HISTORY_PAIRS} "
                             "pairs for packed history")
    parser.add_argument("--archive-segment-frames", type=int)
    parser.add_argument("--history-format", choices=HISTORY_FORMATS, default="frames",
                        help="packed-varied varies 12 synthetic Ready fields, "
                             "packed-varied-witness also retains a separate local witness, "
                             "packed-varied-process runs that storage in a child process, "
                             "packed-varied-quorum also requires fresh quorum checks, "
                             "packed-varied-tiered uses a fresh G2W5 quorum namespace with periodic audits")
    parser.add_argument("--quorum-port", type=positive_uint64,
                        help="127.0.0.1 port (1..65535), required for both quorum modes")
    parser.add_argument("--quorum-cluster-id", type=positive_uint64,
                        help="positive decimal uint64, required for both quorum modes")
    parser.add_argument("--active-segment-frames", type=int,
                        help="active GRO2 segment capacity, 1 to 16384 (default 1)")
    parser.add_argument("--sample-interval", type=float, default=1.0)
    parser.add_argument("--storage-cap-bytes", type=int, default=512*1024*1024)
    parser.add_argument("--build-type", default="Debug")
    parser.add_argument("--revision", default=run_metadata(["git", "rev-parse", "HEAD"]))
    args = parser.parse_args()
    try:
        quorum_arguments(args.history_format, args.quorum_port, args.quorum_cluster_id)
    except ValueError as exc:
        parser.error(str(exc))
    if args.active_segment_frames is not None and not 1 <= args.active_segment_frames <= 16_384:
        parser.error("active segment frames must be in 1..16384")
    if args.archive_segment_frames is not None and (
            args.history_pairs is None or not 1 <= args.archive_segment_frames <= 16384):
        parser.error("archive frames require explicit history and must be in 1..16384")
    history_limit = 32_768 if args.history_format == "frames" else MAX_PACKED_HISTORY_PAIRS
    if args.history_pairs is not None and not 1 <= args.history_pairs <= history_limit:
        parser.error(f"history pairs must be in 1..{history_limit}")
    if args.history_format != "frames" and (
            not args.history_pairs or args.archive_segment_frames is not None):
        parser.error("packed history requires --history-pairs and no --archive-segment-frames")
    binary = args.binary.resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    if (len(args.durations) != 2 or args.durations[0] <= 0 or
            args.durations[1] <= args.durations[0] or args.rate <= 0 or
            args.rate > 100 or args.sample_interval <= 0 or
            args.storage_cap_bytes <= 0):
        parser.error("need increasing positive durations, rate in 1..100, and positive bounds")
    if args.durations[-1] > 3600 or args.durations[-1] * args.rate > MAX_SOAK_PAIRS:
        parser.error(f"each trial allows at most 3600 seconds and {MAX_SOAK_PAIRS} pairs")
    if args.require_rolling_pps is not None and not 1 <= args.require_rolling_pps <= args.rate:
        parser.error("rolling minimum must be between 1 and the offered rate")
    reports = [run_trial(binary, args.output_dir, duration, args.rate,
                         args.sample_interval, args.storage_cap_bytes,
                         args.revision, args.build_type, args.active_segment_frames, args.history_pairs,
                         args.archive_segment_frames, args.history_format,
                         args.quorum_port, args.quorum_cluster_id,
                         rolling_target=args.require_rolling_pps)
               for duration in args.durations]
    for report in reports:
        first, second = report["rss_first_half_median_bytes"], report["rss_second_half_median_bytes"]
        if first is None or second is None or report["duration_seconds"] < 300 or report["rss_steady_samples"] < 30:
            report["rss_trend"] = "inconclusive"
        else:
            tolerance = max(2*1024*1024, int(first*0.05))
            report["rss_trend"] = (
                "stable" if abs(second-first) <= tolerance else
                "growing" if second > first else "decreasing")
        report.pop("stderr", None)
    result = {
        "workload": "persistent recovered storage worker, one Ready/Claim pair per offer",
        "host": {"hostname": platform.node(), "logical_cpus": os.cpu_count()},
        "trials": reports,
        "require_on_time": args.require_on_time,
        "require_rolling_pps": args.require_rolling_pps,
        "comparison": {
            "same_offered_rate": reports[0]["offered_rate_pairs_per_second"] ==
                                 reports[1]["offered_rate_pairs_per_second"],
            "rss_long_vs_short": ("inconclusive" if
                min(reports[0]["duration_seconds"], reports[1]["duration_seconds"]) < 300 else
                "inconclusive" if reports[0]["rss_observed_peak_bytes"] is None or
                    reports[1]["rss_observed_peak_bytes"] is None else
                "higher" if reports[1]["rss_observed_peak_bytes"] >
                    reports[0]["rss_observed_peak_bytes"] else "not_higher"),
            "route_service_trend": [trial["route_service_trend"] for trial in reports],
        },
        "scope": "bounded offline simulation; does not imply 7x24-hour stability",
    }
    report_path = args.output_dir / "persistent-soak-report.json"
    report_path.write_text(json.dumps(result, indent=2, sort_keys=True) + "\n",
                           encoding="utf-8")
    print(report_path)
    missed = False
    if (args.require_on_time and args.require_rolling_pps == 20 and args.durations == [30, 300]
            and standard_reserved_geometry(args.history_format, args.history_pairs,
                                           args.active_segment_frames, args.rate)):
        # Keep architectural evidence separate from the existing pacing exit code.
        for field in reports[1]["reserved_performance"]["failures"]:
            print(f"G2W6 performance requirement not demonstrated: {field}", file=sys.stderr)
    for duration, report in zip(args.durations, reports):
        completed = report["completed_in_offer_window"]
        expected = duration * args.rate
        if args.require_on_time and completed != expected:
            print(f"{duration}s trial completed {completed}/{expected} pairs "
                  "inside the offer window", file=sys.stderr)
            missed = True
        if (args.require_rolling_pps is not None and
                report["rolling_min_1s"] < args.require_rolling_pps):
            print(f"{duration}s trial completed {report['rolling_min_1s']} pairs "
                  f"in the second starting at {report['rolling_min_1s_start_ms']} ms "
                  f"(minimum required {args.require_rolling_pps})", file=sys.stderr)
            missed = True
    return int(missed)


if __name__ == "__main__":
    raise SystemExit(main())
