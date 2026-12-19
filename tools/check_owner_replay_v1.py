"""Require one actual passing replay case, including in installed SDK builds."""
from pathlib import Path
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

TEST = "memory_owner_replay_v1"


def check(build: Path, name: str = TEST) -> None:
    with tempfile.TemporaryDirectory() as work:
        report = Path(work) / "replay.xml"
        subprocess.run(["ctest", "--test-dir", build, "-R", f"^{name}$", "--no-tests=error",
                        "--output-on-failure", "--output-junit", report], check=True)
        cases = ET.parse(report).findall(".//testcase")
        if (len(cases) != 1 or cases[0].get("name") != name or
                cases[0].get("status") != "run" or
                any(c.tag in {"skipped", "failure", "error"} for c in cases[0])):
            raise RuntimeError(f"expected one executed, passing {name}")


if __name__ == "__main__":
    directory = Path(sys.argv[1]).resolve(strict=True)
    check(directory)
    if sys.argv[2:] == ["--position"]:
        check(directory, "position_owner_replay_v1")
