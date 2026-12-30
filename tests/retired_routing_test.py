"""Fail CI if a retired sender, storage worker or build switch returns."""
import os
from pathlib import Path
import re
import tempfile

ROOT = Path(__file__).resolve().parents[1]
RETIRED = re.compile(
    r"gro2_?(wal|process_?store|sealed_?store|route_?outbox|quorum_?head|parallel|persistent_?soak)"
    r"|durable_?grc1_?route_?outbox|grc2_?route_?outbox|async_?partition_?storage_?owner"
    r"|durable_?route_?outbox|crossing_?hold_?handoff|crossing_?pair_?evidence"
    r"|(?:fill|enqueue|claim)_?crossing|gro1_?(wal|outbox|route|worker)"
    r"|gro[12]_?(sender|send|worker|outbox)|grc2_?commit_?gate|async_?grc1_?outbox",
    re.I,
)


WIRE = re.compile(
    r"legacy_archive|gro[12]|CrossingRoute(?:Owner|Witness|Kind|Registry)"
    r"|crossing_route_owner_v1\.hpp|causal_?settlement|grc2_?settlement_?route"
    r"|durable_?settlement_?inbox|oms_archive_v1", re.I)
OMS_PROTOCOL = re.compile(
    r"ExternalRoute(?:Kind|Choice)V1|reserve_crossing_external|external_route_choice"
    r"|crossing_external_choices", re.I)
OMS_READERS = {
    "applications/oms/src/durable_reservation_ledger.cpp",
    "tests/oms_durable_test.cpp",
    "tests/crossing_external_residual_test.cpp",
}
FIXTURES = {
    "tests/gro2_frame_v1_test.cpp",
    "tests/crossing_route_owner_v1_test.cpp",
    "tests/settlement_inbox_v1_test.cpp",
}


# Allow only the historical parser, its private adapter and fixture targets.
# Match whole commands, including the consumer, across line breaks. An
# extra link with the same final line must not inherit the exception.
ARCHIVE_COMMANDS = (
    "target_include_directories(gtrader_oms_durable PRIVATE applications/legacy_archive/oms/include)",
    "target_include_directories(gtrader_oms_durable_test PRIVATE applications/legacy_archive/oms/include)",
    "target_include_directories(gtrader_crossing_external_residual_test PRIVATE "
    "applications/legacy_archive/oms/include)",
    "add_executable(gtrader_settlement_inbox_v1_test tests/settlement_inbox_v1_test.cpp "
    "applications/legacy_archive/src/durable_settlement_inbox_v1.cpp)",
    "add_library(gtrader_legacy_archive STATIC applications/legacy_archive/src/gro2_frame_v1.cpp "
    "applications/legacy_archive/src/crossing_route_owner_v1.cpp)",
    "target_link_libraries(gtrader_legacy_archive PUBLIC GTraderRuntime::runtime)",
    "target_include_directories(gtrader_legacy_archive PUBLIC applications/legacy_archive/include)",
    "target_compile_options(gtrader_legacy_archive PRIVATE -Wall -Wextra -Wpedantic -Werror)",
    "target_link_libraries(gtrader_settlement_inbox_v1_test PRIVATE "
    "gtrader_settlement_handoff gtrader_execution_projection_sim gtrader_legacy_archive)",
    "target_link_libraries(gtrader_crossing_route_owner_v1_test PRIVATE gtrader_legacy_archive)",
    "add_executable(gtrader_archive_frame_v1_test tests/gro2_frame_v1_test.cpp)",
    "target_link_libraries(gtrader_archive_frame_v1_test PRIVATE gtrader_legacy_archive)",
)


def strip_archive_commands(source):
    for command in ARCHIVE_COMMANDS:
        pattern = r"(?m)^[ \t]*" + r"\s+".join(map(re.escape, command.split())) + r"[ \t]*$"
        source = re.sub(pattern, lambda m: "\n" * m[0].count("\n"), source, count=1)
    return source


CPP_SUFFIXES = (".h", ".hpp", ".hh", ".ipp", ".inl", ".inc", ".c", ".cc", ".cpp", ".cxx")
SOURCE_SUFFIXES = CPP_SUFFIXES + (".py", ".cmake", ".in", ".sh", ".yml", ".yaml")
MANAGEMENT_SUFFIXES = SOURCE_SUFFIXES + (".go", ".sql", ".proto", ".ts", ".tsx", ".js",
                                         ".mjs", ".vue", ".html", ".json")


def management_sources(root):
    # A local client build must check the same inputs as a clean CI checkout.
    generated = {"node_modules", "dist", "playwright-report", "test-results"}
    for folder, dirs, names in os.walk(root / "management"):
        base = Path(folder)
        if base == root / "management/web":
            dirs[:] = [d for d in dirs if d not in generated]
        for name in names:
            path = base / name
            if (path.suffix in MANAGEMENT_SUFFIXES or
                    name in ("CMakeLists.txt", "Dockerfile", "go.mod", "go.work", "Makefile")):
                yield path


def check(root):
    files = [root / "CMakeLists.txt", root / "tools/memory_delivery_v1.txt"]
    for tree in ("applications", "runtime", "tools", ".github/workflows", "examples"):
        files.extend(path for path in (root / tree).rglob("*")
                     if path.suffix in SOURCE_SUFFIXES
                     or path.name == "CMakeLists.txt")
    files.extend(management_sources(root))
    # Include C++ tests so a new fixture cannot silently import an old sender.
    files.extend(path for path in (root / "tests").rglob("*")
                 if path.suffix in CPP_SUFFIXES)
    violations = []
    for path in files:
        rel = path.relative_to(root).as_posix()
        # The OMS decoder can reach production journal replay. Keep it isolated
        # from test-only frame, ownership and settlement adapters as well.
        oms_archive = rel.startswith("applications/legacy_archive/oms/")
        archive = (rel.startswith("applications/legacy_archive/") and not oms_archive) or rel in FIXTURES
        source = path.read_text()
        if rel == "management/web/package-lock.json":
            # Opaque integrity payloads are not package names or dependencies.
            source = re.sub(r'("integrity"\s*:\s*")[^"]*"', r'\1"', source)
        if rel == "CMakeLists.txt":
            source = strip_archive_commands(source)
        for i, line in enumerate([path.name, *source.splitlines()]):
            # No sender or commit gate, even inside historical code.
            if RETIRED.search(line):
                violations.append(f"{rel}:{i}: {line.strip()}")
            if rel in OMS_READERS and line == "#include <gtrader/legacy_archive/oms_archive_v1.hpp>":
                continue
            if oms_archive:
                if i == 0 and line == "oms_archive_v1.hpp":
                    continue
                # OMJ1 stores numeric kinds. No frame or sender is needed.
                line = re.sub(r"\bGro[12]\b", "", line)
            protocol_leak = not oms_archive and rel not in OMS_READERS and OMS_PROTOCOL.search(line)
            if not archive and (WIRE.search(line) or protocol_leak):
                violations.append(f"{rel}:{i}: historical dependency: {line.strip()}")
    if violations:
        raise SystemExit("Retired routing dependency:\n" + "\n".join(violations))


def check_rejections():
    cases = {
        "CMakeLists.txt": "target_link_libraries(gtrader_memory_business_sim PRIVATE\n"
                          "  gtrader_legacy_archive)",
        ".github/workflows/deploy.yaml": "run: build gro2_frame",
        "tools/old.sh": "build gro1_worker",
        "applications/trading_api/src/compat.inc": "using Sender=Gro1Sender;",
        "applications/trading_api/ctp_methods.py": "emit('DurableRouteOutboxV1')",
        "applications/oms/old.inl": "using T=CrossingRouteOwnerV1;",
        "applications/oms/include/gtrader/oms/reservation_ledger.hpp": "enum Kind { Gro1 };",
        "applications/oms/include/old.hpp": "enum class ExternalRouteKindV1 {};",
        "applications/oms/src/durable_reservation_ledger.cpp":
            "#include <gtrader/legacy_archive/gro2_frame_v1.hpp>",
        "applications/settlement_handoff/src/durable_settlement_inbox_v1.cpp": "Gro2FrameV1",
        "applications/crossing_recovery/active.hpp": "class CausalSettlementEvidenceBatchV1;",
        "applications/legacy_archive/oms/unsafe.hpp": "class CrossingRouteOwnerV1;",
        "applications/legacy_archive/old.cpp": "class Gro2Sender;",
        "tests/bad.cpp": "#include <gtrader/legacy_archive/oms_archive_v1.hpp>",
        "runtime/bad.c": "GRO2",
        "examples/CMakeLists.txt": "add_subdirectory(legacy_archive/src)",
        "management/platform/CMakeLists.txt": "target_link_libraries(manager_inspect PRIVATE gtrader_legacy_archive)",
        "management/platform/source.cpp": "class Gro2Sender;",
        "management/server/cmd/bridge/main.go": "var old DurableRouteOutboxV1",
        "management/server/go.mod": "require example.invalid/gro1_sender v1.0.0",
        "management/server/report.sql": "SELECT * FROM gro2_wal",
        "management/web/src/TradingPage.vue": "import Gro2Worker from './old'",
        "management/web/src/bridge.ts": "export type Route = CrossingRouteOwnerV1",
        "management/web/package.json": '{"scripts":{"build":"gro1_worker"}}',
        "management/web/package-lock.json": '{"packages":{"node_modules/gro2_sender":{}}}',
        "management/contracts/service.proto": "message Gro2Frame {}",
        "management/deploy/Dockerfile": "COPY gro2_sender /app/",
        "management/deploy/compose.yaml": "image: gro2_sender",
    }
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "tools").mkdir()
        (root / "tools/memory_delivery_v1.txt").touch()
        # Generated bundles and installed packages are absent on a clean checkout.
        (root / "CMakeLists.txt").touch()
        for name in ("web/node_modules/dep/index.js", "web/dist/app.js", "web/test-results/run.json"):
            path = root / "management" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("Gro2Worker")
        (root / "management/web/package-lock.json").write_text('{"integrity":"sha512-gRo2"}')
        check(root)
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
