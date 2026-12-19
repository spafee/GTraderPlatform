"""Rebuild the 2026-12-19 scope from pinned Git objects, without checking out PRs."""
import argparse
from collections import Counter
from functools import lru_cache
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[3]
REFS = {
    "main": "950494323cd5025e6ae96f78baa1f613ba1b937b",
    "335": "369efac03aa622bf0a5e90f22a6a07003f119ba0",
    "338": "0a71321f644479b57f486a18f8c6ee51c9f80f36",
    "356": "d28892341bcc047368bedb1cb77effc4b35d50b8",
    "364": "59b07b92d2b3cf07285b26673451e68a9ed27523",
    "370": "60c0cbf700d5ebb53170583a13cac0856d434da7",
    "371": "eed14e5f27980249264d09bd3524d2f2864772da",
    "372": "b429d5d0615187e867b6a3bec9d83ff5ddd8450b",
    "374": "291818f91bee4c39f40b3d40652002597a528914",
    "373": "b605bd622bad8678b87524b9bf1fa764f82eb77c",
    "375": "b763ce088f050ecb2fe63c291918665cc289673e",
    "376": "a86594d399b593c926dfe65119785d9ba7d47e41",
    "377": "9472618655b7cbc26eed88fa49e7c5c56dff2224",
    "378": "801d911c8b1ac4465a70323cf97be20cb14c8cb5",
    "379": "9efc59abd99ce18f21f97205b922e312d18e806a",
    "380": "0ea0c8a97b902b5a8082cce7c98f7865d2fa27fe",
    "381": "b05214c25761db119ff8948a15143b8b15f8c6e8",
    "382": "1817bca98217b520752c6f0a14255fb4a16c691f",
    "383": "903efdefe197bd8917e7a10dceea56016ed5111a",
    "384": "22ff88bfbc080ac52555964b8faeb5f41782a0b8",
    "385": "dfbb9abe74e01cd0d2454dfd08dec0dc1dc2eca4",
}
MANIFEST = "tools/memory_delivery_v1.txt"
PAIRS = """main/335 335/356 356/364 356/370 364/370 370/374 364/374 364/383 383/382
main/338 main/371 main/372 371/372 371/374 374/373 373/382 374/375 375/376
376/377 377/378 378/379 379/380 380/381 374/381 381/382 374/382 main/382 382/384 381/384 381/385 385/384 364/382""".split()


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).rstrip("\n")


@lru_cache(maxsize=None)
def tree(sha):
    result = {}
    for item in git("ls-tree", "-rz", sha).split("\0"):
        if item:
            entry, path = item.split("\t", 1)
            result[path] = entry
    return result


def scope(sha):
    paths = git("show", sha + ":" + MANIFEST).splitlines()
    if len(set(paths)) != len(paths) or not set(paths) <= tree(sha).keys():
        raise ValueError("invalid delivery manifest " + sha)
    return set(paths)


def changed(left, right):
    return {p for p in left.keys() | right.keys() if left.get(p) != right.get(p)}


def compare(a, b, records):
    x, y = REFS[a], REFS[b]
    base = git("merge-base", "--all", x, y)
    if len(base.splitlines()) != 1:
        raise ValueError("ambiguous merge base")
    left, right, common = tree(x), tree(y), tree(base)
    first, second = changed(common, left), changed(common, right)
    paths = changed(left, right)
    status = Counter("A" if p not in left else "D" if p not in right else "M" for p in paths)
    commits = "/".join(git("rev-list", "--left-right", "--count", x + "..." + y).split())
    print(f"{a}/{b:3} {base[:8]} {commits:>6} {len(paths):4} "
          f"{status['A']:3}/{status['M']:3}/{status['D']:3} "
          f"{sum(not p.startswith('docs/') for p in paths):3} "
          f"{len(first - second):3}/{len(first & second):3}/{len(second - first):3}")
    both = first & second
    for path in sorted(first | second):
        side = "both" if path in both else "left" if path in first else "right"
        records.append((a, b, side, path, common.get(path, "-"), left.get(path, "-"), right.get(path, "-")))
    if MANIFEST in left and MANIFEST in right:
        prev, curr = scope(x), scope(y)
        print(f"    manifest {len(prev)} -> {len(curr)}, unchanged {len((prev & curr) - paths)}")
        if (a, b) == ("370", "374"):
            for path in sorted(prev | curr):
                flag = "+" if path not in prev else "-" if path not in curr else "*" if path in paths else "="
                records.append((a, b, "manifest" + flag, path, common.get(path, "-"), left.get(path, "-"), right.get(path, "-")))
                if flag != "=":
                    print("    ", flag, path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--files", type=Path, help="new TSV file for complete per-path object IDs")
    args = parser.parse_args()
    records = []
    print("PRs     mergeBase  L/R  diff     A/M/D     !doc   L/both/R")
    for pair in PAIRS:
        compare(*pair.split("/"), records)
    if args.files:
        with args.files.open("x", encoding="utf-8") as fp:
            print("left", "right", "side", "path", "base_entry", "left_entry", "right_entry", sep="\t", file=fp)
            for row in records:
                print(*row, sep="\t", file=fp)


if __name__ == "__main__":
    main()
