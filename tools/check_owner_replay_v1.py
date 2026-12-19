"""Require one actual passing replay case, including in installed SDK builds."""
from pathlib import Path
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

TEST = "memory_owner_replay_v1"


def check(build: Path) -> None:
    with tempfile.TemporaryDirectory() as work:
        report = Path(work) / "replay.xml"
        subprocess.run(["ctest", "--test-dir", build, "-R", f"^{TEST}$", "--no-tests=error",
                        "--output-on-failure", "--output-junit", report], check=True)
        cases = ET.parse(report).findall(".//testcase")
        if (len(cases) != 1 or cases[0].get("name") != TEST or
                cases[0].get("status") != "run" or
                any(c.tag in {"skipped", "failure", "error"} for c in cases[0])):
            raise RuntimeError(f"expected one executed, passing {TEST}")


if __name__ == "__main__":
    check(Path(sys.argv[1]).resolve(strict=True))
