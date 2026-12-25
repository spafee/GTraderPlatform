"""Fail CI if a retired sender, storage worker or build switch returns."""
from pathlib import Path
import re
import tempfile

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


# Allow only the historical parser, its private adapter and fixture targets.
# Match whole commands, including the consumer, across line breaks. An
# extra link with the same final line must not inherit the exception.
ARCHIVE_COMMANDS = (
    "add_library(gtrader_legacy_archive STATIC applications/legacy_archive/src/gro2_frame_v1.cpp "
    "applications/legacy_archive/src/crossing_route_owner_v1.cpp)",
    "target_link_libraries(gtrader_legacy_archive PUBLIC GTraderRuntime::runtime)",
    "target_include_directories(gtrader_legacy_archive PUBLIC applications/legacy_archive/include)",
    "target_compile_options(gtrader_legacy_archive PRIVATE -Wall -Wextra -Wpedantic -Werror)",
    "target_link_libraries(gtrader_settlement_handoff PUBLIC gtrader_position_projection "
    "gtrader_trading_sim PRIVATE gtrader_execution_projection_sim gtrader_legacy_archive)",
    "target_link_libraries(gtrader_crossing_route_owner_v1_test PRIVATE gtrader_legacy_archive)",
    "add_executable(gtrader_archive_frame_v1_test tests/gro2_frame_v1_test.cpp)",
    "target_link_libraries(gtrader_archive_frame_v1_test PRIVATE gtrader_legacy_archive)",
)


def strip_archive_commands(source):
    for command in ARCHIVE_COMMANDS:
        pattern = r"(?m)^[ \t]*" + r"\s+".join(map(re.escape, command.split())) + r"[ \t]*$"
        source = re.sub(pattern, lambda m: "\n" * m[0].count("\n"), source, count=1)
    # Exclusion from the non-test build must not add a dependency.
    return re.sub(r"(?m)^  set_target_properties\(gtrader_legacy_archive "
                  r"(?=(?:gtrader_\w+\s+)+PROPERTIES EXCLUDE_FROM_ALL TRUE\)$)",
                  "  set_target_properties(", source, count=1)


def check(root):
    files = [root / "CMakeLists.txt", root / "tools/memory_delivery_v1.txt"]
    for tree in ("applications", "runtime", "tools", ".github/workflows", "examples"):
        files.extend(path for path in (root / tree).rglob("*")
                     if path.suffix in (".h", ".hpp", ".hh", ".ipp", ".inl", ".inc", ".c", ".cc",
                                        ".cpp", ".cxx", ".py", ".cmake", ".in", ".sh", ".yml", ".yaml")
                     or path.name == "CMakeLists.txt")
    violations = []
    # Only the archived settlement parser can import historical wire types.
    # The OMS ledger keeps numeric tags to reject historical reservations.
    inbox = "applications/settlement_handoff/src/durable_settlement_inbox_v1.cpp"
    ledger = "applications/oms/include/gtrader/oms/reservation_ledger.hpp"
    for path in files:
        rel = path.relative_to(root).as_posix()
        if rel.startswith("applications/legacy_archive/") or rel == inbox:
            continue
        source = path.read_text()
        if rel == "CMakeLists.txt":
            source = strip_archive_commands(source)
        for i, line in enumerate([path.name, *source.splitlines()]):
            if WIRE.search(line) or (rel != ledger and TAG.search(line)):
                violations.append(f"{rel}:{i}: historical dependency: {line.strip()}")
    for path in files:
        for index, line in enumerate([path.name, *path.read_text().splitlines()]):
            if RETIRED.search(line):
                violations.append(f"{path.relative_to(root)}:{index}: {line.strip()}")
    if violations:
        raise SystemExit("Retired routing dependency:\n" + "\n".join(violations))


def check_rejections():
    cases = {
        "CMakeLists.txt": "target_link_libraries(gtrader_memory_business_sim PRIVATE\n"
                          "  gtrader_legacy_archive)",
        ".github/workflows/deploy.yaml": "run: build gro2_frame",
        "tools/old.sh": "build gro1_worker",
        "applications/oms/old.inl": "using T=CrossingRouteOwnerV1;",
        "runtime/bad.c": "GRO2",
        "examples/CMakeLists.txt": "add_subdirectory(legacy_archive/src)",
    }
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "tools").mkdir()
        (root / "tools/memory_delivery_v1.txt").touch()
        for name, line in cases.items():
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(line + "\n")
        try:
            check(root)
        except SystemExit as failure:
            missing = [name for name in cases if "\n" + name + ":" not in str(failure)]
            if not missing:
                return
            raise SystemExit(f"Retirement guard missed {missing}") from failure
        raise SystemExit("Retirement guard accepted all forbidden dependencies")


if __name__ == "__main__":
    check_rejections()
    check(ROOT)
