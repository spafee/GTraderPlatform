"""Fail CI if a retired sender, storage worker or build switch returns."""
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
RETIRED = re.compile(
    r"gro2_?(wal|process_?store|sealed_?store|route_?outbox|quorum_?head|parallel|persistent_?soak)"
    r"|durable_?grc1_?route_?outbox|grc2_?route_?outbox|async_?partition_?storage_?owner"
    r"|durable_?route_?outbox|crossing_?hold_?handoff|crossing_?pair_?evidence"
    r"|fill_crossing|enqueue_crossing|claim_crossing|gro1_?(wal|outbox|route|worker)",
    re.I,
)


WIRE = re.compile(r"legacy_archive[/\\]|gtrader_legacy_archive|CrossingRouteOwnerV1"
                  r"|gro[12]_?frame|causal_settlement_evidence", re.I)
TAG = re.compile(r"gro[12]", re.I)


def check():
    files = [ROOT / "CMakeLists.txt", ROOT / "tools/memory_delivery_v1.txt"]
    for tree in ("applications", "runtime", "tools", ".github/workflows", "examples"):
        files.extend(path for path in (ROOT / tree).rglob("*")
                     if path.suffix in (".h", ".hpp", ".ipp", ".cc", ".cpp", ".cxx", ".py", ".cmake", ".yml")
                     or path.name == "CMakeLists.txt")
    violations = []
    # Only the archived settlement parser can import historical wire types.
    # The OMS ledger keeps numeric tags to reject historical reservations.
    inbox = "applications/settlement_handoff/src/durable_settlement_inbox_v1.cpp"
    ledger = "applications/oms/include/gtrader/oms/reservation_ledger.hpp"
    for path in files:
        rel = path.relative_to(ROOT).as_posix()
        if (rel == "CMakeLists.txt" or rel.startswith((".github/", "applications/legacy_archive/"))
                or rel == inbox):
            continue
        for i, line in enumerate([path.name, *path.read_text().splitlines()]):
            if WIRE.search(line) or (rel != ledger and TAG.search(line)):
                violations.append(f"{rel}:{i}: historical dependency: {line.strip()}")
    for path in files:
        for index, line in enumerate([path.name, *path.read_text().splitlines()]):
            if RETIRED.search(line):
                violations.append(f"{path.relative_to(ROOT)}:{index}: {line.strip()}")
    if violations:
        raise SystemExit("Retired routing dependency:\n" + "\n".join(violations))


if __name__ == "__main__":
    check()
