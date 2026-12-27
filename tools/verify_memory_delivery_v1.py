#!/usr/bin/env python3
"""Build the offline memory simulation from its reviewed consumer files and SDK."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys

from check_owner_replay_v1 import check as check_replay


ROOT = Path(__file__).resolve().parents[1]
MANIFEST = ROOT / "tools/memory_delivery_v1.txt"
# One test per *_test.cpp or *_test.py, plus these variant and dependency checks.
EXTRA_TESTS = {
    "recovery_slot-crash", "recovery_slot-crash-unwritten", "recovery_slot-crash-twice",
    "counter_decimal_takeover_v1", "counter_dense_allocation_takeover_v1",
    "memory_pooled_scale_v1", "memory_bounded_scale_v1",
    "in_memory_execution_dependencies_v1", "memory_sidecar_dependencies_v1",
    "memory_business_dependencies_v1",
}


def stage(work: Path, with_replay: bool = False) -> set[str]:
    names = MANIFEST.read_text(encoding="utf-8").splitlines()
    if not names or names != sorted(set(names)):
        raise ValueError("expected a nonempty, sorted, unique source list")
    if with_replay:
        names.append("tests/memory_owner_replay_v1_test.cpp")
    source = work / "src"
    source.mkdir()
    receipt = []
    tests = EXTRA_TESTS.copy()
    for name in names:
        path = ROOT / name
        if (not name or Path(name).is_absolute() or ".." in Path(name).parts
                or Path(name).as_posix() != name or path.resolve(strict=True) != path
                or not path.is_file()):
            raise ValueError(f"expected a regular file inside the checkout: {name}")
        data = path.read_bytes()
        dest = source / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(data)
        receipt.append(f"{hashlib.sha256(data).hexdigest()}  {name}\n")
        if path.stem.endswith("_test") and path.suffix in {".cpp", ".py"}:
            tests.add(path.stem.removesuffix("_test"))
    record = "".join(receipt).encode()
    (work / "sources.sha256").write_bytes(record)
    print(f"Staged {len(names)} files, receipt SHA256 {hashlib.sha256(record).hexdigest()}", flush=True)
    return tests


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", required=True, type=Path, help="installed Runtime prefix")
    parser.add_argument("--work", required=True, type=Path, help="new directory outside the checkout")
    parser.add_argument("--config", choices=("Debug", "Release"), required=True)
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--with-replay", action="store_true",
                        help="require the matching replay SDK and run the joint consumer")
    args = parser.parse_args()
    sdk = args.sdk.resolve(strict=True)
    configs = list(sdk.glob("lib*/cmake/GTraderRuntime/GTraderRuntimeConfig.cmake"))
    if len(configs) != 1:
        parser.error("expected exactly one Runtime package under --sdk")
    package = configs[0].parent
    identity = (package / "GTraderRuntimeBuildIdentity.txt").read_text(encoding="utf-8")
    if f"build_configuration={args.config}" not in identity.splitlines():
        parser.error("installed Runtime configuration does not match --config")
    if args.with_replay:
        for name in ("async_archive_worker_v1.hpp", "owner_archive_v1.hpp", "owner_replay_v1.hpp", "replay_source_v1.hpp",
                     "replay_snapshot_v1.hpp", "replay_join_v1.hpp", "fixed_index_v1.hpp",
                     "bounded_spsc_queue_v1.hpp", "service_thread_v1.hpp", "checkpoint_service_v1.hpp"):
            rel = Path("include/gtrader/runtime") / name
            header = sdk / rel
            if (not header.is_file() or not header.resolve(strict=True).is_relative_to(sdk) or
                    header.read_bytes() != (ROOT / "runtime" / rel).read_bytes()):
                parser.error(f"missing or mismatched installed Runtime header: {name}")
    work = args.work.resolve()
    if work.is_relative_to(ROOT) or work.exists() or args.jobs < 1:
        parser.error("use a new external directory and a positive job count")
    work.mkdir(parents=True)
    tests = stage(work, args.with_replay)
    build = work / "build"
    subprocess.run([
        "cmake", "-S", work / "src", "-B", build, f"-DCMAKE_BUILD_TYPE={args.config}",
        "-DGTRADER_TEST_OWNER_REPLAY=" + ("ON" if args.with_replay else "OFF"),
        "-DGTRADER_MEMORY_SIM_ONLY=ON", "-DGTRADER_USE_INSTALLED_RUNTIME=ON",
        f"-DGTraderRuntime_DIR:PATH={package}", "-DCMAKE_DISABLE_FIND_PACKAGE_CURL=TRUE",
        "-DBUILD_TESTING=ON", f"-DPython3_EXECUTABLE={sys.executable}",
    ], check=True)
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8").splitlines()
    if f"GTraderRuntime_DIR:PATH={package}" not in cache:
        raise RuntimeError("CMake selected a different Runtime package")
    subprocess.run(["cmake", "--build", build, "--parallel", str(args.jobs)], check=True)
    ctest = ["ctest", "--test-dir", build]
    registered = json.loads(subprocess.check_output([*ctest, "--show-only=json-v1"]))["tests"]
    actual = {case["name"] for case in registered}
    disabled = [case["name"] for case in registered for prop in case["properties"]
                if prop["name"] == "DISABLED" and prop["value"]]
    if disabled:
        raise RuntimeError(f"disabled tests: {disabled}")
    if actual != tests or len(registered) != len(tests):
        raise RuntimeError(f"unexpected test inventory: missing {tests-actual}, extra {actual-tests}")
    if args.with_replay:
        check_replay(build)
    subprocess.run([*ctest, "--output-on-failure"], check=True)


if __name__ == "__main__":
    main()
