"""Exercise the offline platform service over its terminal interface only."""
import contextlib
import json
from pathlib import Path
import signal
import subprocess
import sys
import tempfile


def check(condition, detail):
    if not condition:
        raise AssertionError(detail)


def timeout(*_):
    raise TimeoutError("TAP service did not answer")


class Client:
    def __init__(self, child):
        self.child = child

    def reply(self, op, ok):
        line = self.child.stdout.readline(4096)
        check(line.endswith("\n"), ("missing or oversized reply", op, line))
        row = json.loads(line)
        check(isinstance(row, dict) and row.get("ok") is ok, (op, row))
        if ok:
            check(row["op"] == op, row)
        else:
            check(isinstance(row.get("error"), str) and row["error"], row)
        return row

    def request(self, op, ok=True, **args):
        payload = json.dumps(dict(op=op, **args), ensure_ascii=False, separators=(",", ":"))
        print(payload, file=self.child.stdin, flush=True)
        return self.reply(op, ok)

    def preview(self, product, intent, native, side="buy"):
        row = self.request("preview", native is not None, product=product, side=side, intent=intent)
        if native is None:
            check(not row.get("token"), row)
            return None
        check(row["native"] == native and row["lots"] == 1, row)
        check(row["price"] == ("25.00" if side == "buy" else "24.50"), row)
        check(type(row["token"]) is int and row["token"] > 0, row)
        return row["token"]

    def submit(self, token, native=None):
        row = self.request("submit", native is not None, token=token)
        if native is not None:
            check(row["native"] == native, row)

    def save(self, mode):
        row = self.request("save", mode=mode)
        check(row["mode"] == mode, row)


@contextlib.contextmanager
def service(program, directory, mode, tenant="1", trader="Alice"):
    with subprocess.Popen([program, tenant, trader, directory], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, encoding="utf-8") as child:
        signal.alarm(30)
        try:
            client = Client(child)
            hello = client.reply("hello", mode is not None)
            check(hello["op"] == "hello", hello)
            if mode is not None:
                check((hello["tenant"], hello["trader"], hello["mode"]) == (tenant, trader, mode), hello)
            yield client
            child.stdin.close()
            check(child.wait(timeout=10) == 0 and not child.stdout.read(1), "unexpected service exit")
        finally:
            signal.alarm(0)
            if child.poll() is None:
                child.kill()


def verify(program, root):
    for tenant, trader in (("0", "Alice"), ("1x", "Alice"), ("1", " "), ("1", "A" * 81)):
        result = subprocess.run([program, tenant, trader, root], input="", capture_output=True,
                                encoding="utf-8", timeout=10)
        rejection = json.loads(result.stdout)
        check(result.returncode != 0 and rejection["op"] == "hello" and rejection["ok"] is False,
              rejection)
    with service(program, root, 0) as a:
        for raw in ("{", "[]", "{}", "null", "x" * 1500, '{"op":"save","mode":1,"mode":2}'):
            print(raw, file=a.child.stdin, flush=True)
            a.reply(None, False)
        a.request("bad-op", False)
        for mode in (-1, 3, 1.5, "1", None, True):
            a.request("save", False, mode=mode)
        for token in (-1, 0, "1", None, True):
            a.submit(token)
        a.request("save", False, mode=1, tenant="2", trader="Bob")
        a.preview("X", "auto", None)
        a.preview("N", "invalid", None)
        a.preview("C", "auto", None, "bid")
        previous = a.preview("C", "auto", "O")
        a.request("submit", False, token=previous, side="sell")
        a.submit(previous)
        previous = a.preview("C", "auto", "O")
        a.request("reload")
        a.submit(previous)
        previous = a.preview("C", "auto", "O")
        a.preview("T", "auto", "O", "sell")
        a.submit(previous)
        previous = a.preview("C", "auto", "O")
        a.save(1)
        a.submit(previous)
        a.preview("C", "O", None)
        a.preview("C", "N", "O", "sell")
        # One converted order holds the inventory against both directions.
        token = a.preview("C", "N", "C")
        a.submit(token, "C")
        a.submit(token)
        a.preview("C", "N", None, "sell")
        a.submit(a.preview("T", "N", "T"), "T")
        stale = a.preview("N", "N", "N")

    record, = (root / "modes").glob("*.mode")
    old = record.read_bytes()
    with service(program, root, 1) as a, service(program, root, 1) as b:
        a.submit(stale)
        a.save(2)
        b.request("save", False, mode=0)
        check(b.request("reload")["mode"] == 2, "stale writer did not reload")
        b.preview("N", "O", None)
        b.preview("N", "T", None)
        b.submit(b.preview("N", "C", "N"), "N")
        b.preview("C", "T", None)
        # Invalid or repeated requests must not have consumed any of the four short lots.
        for _ in range(4):
            token = b.preview("C", "C", "C")
            b.submit(token, "C")
            b.submit(token)
        b.preview("C", "C", None)

    # A corrupt record must not create new default-mode trading authority.
    saved = record.read_bytes()
    with service(program, root, 2) as a:
        for conflict in (old, saved.replace(b"open-close", b"net")):
            token = a.preview("T", "T", "T")
            record.write_bytes(conflict)
            a.request("reload", False)
            a.submit(token)
            a.preview("C", "N", None)
            a.request("save", False, mode=0)
            check(record.read_bytes() == conflict, "conflicting record overwritten")
            record.write_bytes(saved)
            check(a.request("reload")["mode"] == 2, "did not recover confirmed revision")

    record.write_bytes(b"broken\n")
    with service(program, root, None) as a:
        a.preview("C", "auto", None)
        a.request("save", False, mode=0)
        check(record.read_bytes() == b"broken\n", "bad preferences overwritten")
        record.write_bytes(saved)
        check(a.request("reload")["mode"] == 2, "reload after repair")
        a.preview("T", "T", "T")

    with service(program, root, 0, tenant="2") as b:
        b.save(1)
    with service(program, root, 0, trader="交易员乙") as c:
        c.save(1)
    with service(program, root, 2) as a:
        a.save(0)
    with service(program, root, 0) as a:
        a.preview("N", "auto", "N")
    with service(program, root, 1, trader="交易员乙") as c:
        c.preview("C", "N", "C")


if __name__ == "__main__":
    signal.signal(signal.SIGALRM, timeout)
    with tempfile.TemporaryDirectory(prefix="tap-terminal-") as tmp:
        verify(sys.argv[1], Path(tmp))
