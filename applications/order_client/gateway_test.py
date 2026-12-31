"""Exercise separate processes with fresh, ephemeral loopback listeners."""
from contextlib import contextmanager
from pathlib import Path
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

trade, market, desk, probe = sys.argv[1:]


@contextmanager
def gateway(exe, *args):
    server = subprocess.Popen([exe, "0", *args], stdout=subprocess.PIPE, text=True)
    try:
        status, port = server.stdout.readline().split()
        assert status == "READY"
        yield server, port
    finally:
        if server.poll() is None:
            server.terminate()
        server.wait(timeout=5)


def reject(port, data):
    with socket.create_connection(("127.0.0.1", int(port)), 3) as s:
        s.sendall(data)
        try:
            assert not s.recv(1)
        except ConnectionResetError:
            pass


def exercise(td, md, tmp):
    env = dict(os.environ, GTRADER_TRADE_PORT=td, GTRADER_MD_PORT=md,
               GTRADER_TEST_DIR=tmp, QT_QPA_PLATFORM="offscreen", QT_STYLE_OVERRIDE="Fusion")
    subprocess.run([probe, "leaveWorking"], env=env, check=True, timeout=20)
    with subprocess.Popen([probe, "recoverAndDisconnect"], env=env) as app:
        try:
            for marker in ["stop-md", "stop-td"]:
                deadline = time.monotonic() + 15
                while not (Path(tmp) / marker).exists():
                    if app.poll() is not None or time.monotonic() > deadline:
                        raise RuntimeError("missing " + marker)
                    time.sleep(.025)
                yield marker
            if app.wait(timeout=15):
                raise RuntimeError("client failed")
        finally:
            if app.poll() is None:
                app.kill()
    subprocess.run([probe, "noFallback"], env=env, check=True, timeout=20)


if __name__ == "__main__":
    with gateway(trade) as (_, td), gateway(market, td) as (_, md):
        for port, wrong_role in [(td, 3), (md, 1)]:
            reject(port, struct.pack("!I", 65537))
            reject(port, struct.pack("!IIIIbbII", 22, 0x47544631, wrong_role, 0, 1, 0, 0, 0))
        env = dict(os.environ, GTRADER_TRADE_PORT=td, GTRADER_MD_PORT=md,
                   QT_QPA_PLATFORM="offscreen", QT_STYLE_OVERRIDE="Fusion")
        subprocess.run([desk, "subscribeSwitchAndStop", "partialFillsAndRecovery",
                        "workingOnlyAndRejection"], env=env, check=True, timeout=60)
    with gateway(trade) as (_, td), gateway(market, td) as (_, md):
        env.update(GTRADER_TRADE_PORT=td, GTRADER_MD_PORT=md)
        subprocess.run([desk, "coreBookUsesSelectedSession"], env=env, check=True, timeout=35)
    with gateway(trade) as (t, td), gateway(market, td) as (m, md), tempfile.TemporaryDirectory() as tmp:
        for marker in exercise(td, md, tmp):
            server = m if marker == "stop-md" else t
            server.terminate()
            server.wait(timeout=5)
