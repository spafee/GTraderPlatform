"""Create offline test SSH wrappers. Authentication is supplied by SSH."""
import argparse
import os
from pathlib import Path
import re
import shlex


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("remote_directory")
    parser.add_argument("hosts", nargs=3, help="SSH destinations in placement order")
    args = parser.parse_args()
    if (not re.fullmatch(r"/[A-Za-z0-9_./-]+", args.remote_directory) or
            any(not re.fullmatch(r"[A-Za-z0-9_@.:-]+", h) or h.startswith("-")
                for h in args.hosts) or len(set(args.hosts)) != 3):
        parser.error("three distinct SSH destinations and an absolute remote path are required")
    args.directory.mkdir(parents=True, exist_ok=False)
    for index, host in enumerate(args.hosts):
        for kind in ("actor", "broker", "drop", "dual"):
            if kind == "actor":
                command = "./lib/ld-linux-x86-64.so.2 --library-path ./lib ./actor"
            else:
                mode = "broker" if kind == "dual" else kind
                command = ('"$(command -v python3 || command -v python)" -u remote.py ' + mode)
            # SSH keeps each actor and receiver on its own connection. Arguments
            # are quoted for the remote shell, including future test modes.
            body = f'''#!/usr/bin/env python3
import os
import shlex
import sys
remote = {("ulimit -c 0; cd " + shlex.quote(args.remote_directory) + " || exit 1; exec " + command)!r}
remote += " " + " ".join(shlex.quote(arg) for arg in sys.argv[1:])
os.execvp("ssh", ["ssh", "-T", "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=10",
                   "-o", "NumberOfPasswordPrompts=1", {host!r}, remote])
'''
            path = args.directory / f"{kind}{index}"
            path.write_text(body)
            os.chmod(path, 0o700)


if __name__ == "__main__":
    main()
