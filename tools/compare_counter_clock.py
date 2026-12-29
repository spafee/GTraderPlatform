"""Compare BC and no-trade clock gaps from one counter-acceptance runner."""
from pathlib import Path
import sys


def workloads():
    for name in ("counter-results", "amend-results", "mixed-results", "depth-results", "joint-results"):
        yield name, 16 if name == "depth-results" else 5
    for repeat in (1, 2):
        for name in ("normal", "amend", "mixed", "contention"):
            yield f"{name}-{repeat}", 16 if name == "contention" else 5


def read_rows(lines, prefix, **filters):
    for line in lines:
        if not line.startswith(prefix + "="):
            continue
        fields = line.split()
        row = dict(field.split("=", 1) for field in fields)
        if len(row) != len(fields):
            raise ValueError(f"duplicate {prefix} field")
        if all(row.get(k) == v for k, v in filters.items()):
            yield row


def single(lines, prefix, **filters):
    rows = list(read_rows(lines, prefix, **filters))
    if len(rows) != 1:
        raise ValueError(f"expected one {prefix} {filters}, found {len(rows)}")
    return rows[0]


def owner(lines):
    rows = list(read_rows(lines, "allowed_cpus"))
    if not rows:
        return None  # No Linux affinity or only one CPU.
    row, = rows
    return int(row["owner_cpu"]) if row["placement"] == "1" else None


def histogram(text, size):
    bins = []
    for pair in text.split(","):
        over, n = map(int, pair.split("/"))
        if not 0 <= over <= n:
            raise ValueError(f"invalid counts {pair}")
        bins.append((over, n))
    if len(bins) != size:
        raise ValueError(f"expected {size} bins")
    return bins


def totals(bins):
    return tuple(map(sum, zip(*bins)))


def verify_windows(text, bins, expected):
    windows = histogram(text, 20)
    if (totals(bins) != expected or totals(bins[:2]) != totals(windows[:19])
            or totals(bins[2:]) != windows[19]):
        raise ValueError("phase counts disagree with the full sample")


def verify_cadence(lines, kind, over):
    row = single(lines, "core_cadence")
    lags = ("lag5", "lag10", "lag15")
    folds = ("fold_10000000", "fold_10000225")
    if (row.pop("core_cadence") != kind or set(row) != {"n", *lags, *folds}
            or any(not (v.isascii() and v.isdecimal()) for v in row.values())):
        raise ValueError(f"invalid {kind} cadence fields")
    # The first event has no predecessor. A nonempty phase window can
    # always cover at least one event. Neither statistic is a latency gate.
    if (int(row["n"]) != over
            or any(int(row[k]) > max(0, over - 1) for k in lags)
            or any(not int(over > 0) <= int(row[k]) <= over for k in folds)):
        raise ValueError(f"{kind} cadence disagrees with the slow sample")


def baseline(lines):
    clock = single(lines, "idle_clock_ns")
    if int(clock["idle_clock_ns"]) < 5_000_000_000 or int(clock["n"]) <= 0:
        raise ValueError("incomplete idle control")
    bins = histogram(single(lines, "idle_core_phase")["idle_core_phase"], 4)
    key = "idle_core_over_10us_by_phase_50us"
    verify_windows(single(lines, key)[key], bins, (int(clock["over_budget"]), int(clock["n"])))
    verify_cadence(lines, "idle", int(clock["over_budget"]))
    return owner(lines), bins


def compare(lines, bindings, control):
    cpu, idle = control
    if owner(lines) != cpu:
        raise ValueError("owner CPU placement differs from idle control")
    tails = list(read_rows(lines, "binding_tail", stage="BC"))
    if sorted(int(row["binding_tail"]) for row in tails) != list(range(bindings)):
        raise ValueError("expected one BC tail per binding")
    tails = {int(row["binding_tail"]): row for row in tails}
    routes = {}
    for row in read_rows(lines, "binding_core_phase"):
        k = int(row["binding_core_phase"])
        if k in routes or k not in range(bindings):
            raise ValueError(f"duplicate or unexpected binding {k}")
        bins = histogram(row["over_total"], 4)
        tail = tails[k]
        if (int(tail["budget_ns"]) != 10000 or int(tail["n"]) != 200000 // bindings
                or totals(bins) != (int(tail["over_budget"]), int(tail["n"]))):
            raise ValueError(f"binding {k} differs from BC tail")
        routes[k] = bins
    if len(routes) != bindings:
        raise ValueError("missing binding")
    stage = single(lines, "application_stage", application_stage="BC")
    if int(stage["budget_ns"]) != 10000 or int(stage["n"]) != 200000:
        raise ValueError("unexpected BC workload")
    key = "application_core_over_10us_by_phase_50us"
    verify_windows(single(lines, key)[key], [totals(group) for group in zip(*routes.values())],
                   (int(stage["over_budget"]), int(stage["n"])))
    verify_cadence(lines, "bc", int(stage["over_budget"]))
    for k, bins in sorted(routes.items()):
        # Four pairs of raw fractions. An empty bin (0/0) is not a zero rate.
        pairs = ",".join(f"{a}/{b}:{c}/{d}" for (a, b), (c, d) in zip(bins, idle))
        yield f"binding={k} bc_vs_idle={pairs}"


def main(folder):
    try:
        control = baseline((folder / "idle-clock").read_text().splitlines())
    except (OSError, KeyError, ValueError) as error:
        print(f"idle-clock: control unavailable ({error})", file=sys.stderr)
        return 1
    complete = incomplete = 0
    for name, bindings in workloads():
        try:
            lines = (folder / name).read_text().splitlines()
            for row in compare(lines, bindings, control):
                print(f"clock_control={name} {row}")
        except (OSError, KeyError, ValueError) as error:
            print(f"{name}: comparison unavailable ({error})", file=sys.stderr)
            incomplete += 1
        else:
            complete += 1
    if incomplete:
        print(f"Complete workloads: {complete}, unavailable: {incomplete}. "
              "Check the original workload steps. No cause inferred.", file=sys.stderr)
    return int(incomplete > 0)


if __name__ == "__main__":
    sys.exit(main(Path(sys.argv[1])))
