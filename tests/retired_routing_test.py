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


def check():
    files = [ROOT / "CMakeLists.txt", ROOT / "tools/memory_delivery_v1.txt"]
    for tree in ("applications", "runtime", "tools", ".github/workflows", "examples"):
        files.extend(path for path in (ROOT / tree).rglob("*")
                     if path.suffix in (".hpp", ".cpp", ".py", ".cmake", ".yml")
                     or path.name == "CMakeLists.txt")
    violations = []
    for path in files:
        for index, line in enumerate([path.name, *path.read_text().splitlines()]):
            if RETIRED.search(line):
                violations.append(f"{path.relative_to(ROOT)}:{index}: {line.strip()}")
    if violations:
        raise SystemExit("Retired routing dependency:\n" + "\n".join(violations))


if __name__ == "__main__":
    check()
