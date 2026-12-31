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
    return windows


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


def verify_edges(lines, kind, windows, crossing, required):
    # Older runs lack the leading edge or the whole short-cadence row.
    rows = list(read_rows(lines, "core_short_cadence"))
    if not required and not any("slow_0_49us" in row or "slow_950_989us" in row for row in rows):
        return
    if len(rows) != 1:
        raise ValueError(f"expected one {kind} short cadence, found {len(rows)}")
    row = rows[0]
    sizes = {"0_49us": 50, "950_989us": 40, "990_999us": 10}
    lags = ("lag1", "lag2", "lag4")
    prefixes = ("slow", "total") if kind == "bc" else ("slow",)
    names = {f"{prefix}_{part}" for part in sizes for prefix in prefixes}
    if row.pop("core_short_cadence") != kind or set(row) != {"n", *lags, *names}:
        raise ValueError("unexpected short cadence fields")
    for key, text in row.items():
        values = text.split(",")
        size = sizes[key.split("_", 1)[1]] if key in names else 1
        if len(values) != size or any(not (v.isascii() and v.isdecimal()) for v in values):
            raise ValueError(f"invalid short cadence field {key}")
        row[key] = list(map(int, values))
    n = totals(windows)[0]
    if row["n"][0] != n or any(row[k][0] > max(0, n - 1) for k in lags):
        raise ValueError("short cadence disagrees with slow sample")
    for index, prefix in enumerate(prefixes):
        start = sum(row[f"{prefix}_0_49us"])
        end = sum(row[f"{prefix}_950_989us"]) + sum(row[f"{prefix}_990_999us"])
        if (start, end) != (windows[0][index], windows[-1][index]):
            raise ValueError("microsecond bins disagree with 50 us windows")
    # A BC interval longer than 10 us starting in the last 10 us must cross.
    if sum(row["slow_990_999us"]) > crossing:
        raise ValueError("missing millisecond crossings")
    if kind == "bc":
        for part in sizes:
            if any(s > t for s, t in zip(row["slow_" + part], row["total_" + part])):
                raise ValueError("more slow starts than starts in one microsecond")


def baseline(lines, *, require_edges=False):
    clock = single(lines, "idle_clock_ns")
    if int(clock["idle_clock_ns"]) < 5_000_000_000 or int(clock["n"]) <= 0:
        raise ValueError("incomplete idle control")
    bins = histogram(single(lines, "idle_core_phase")["idle_core_phase"], 4)
    key = "idle_core_over_10us_by_phase_50us"
    windows = verify_windows(single(lines, key)[key], bins, (int(clock["over_budget"]), int(clock["n"])))
    verify_cadence(lines, "idle", int(clock["over_budget"]))
    verify_edges(lines, "idle", windows, bins[3][0], require_edges)
    return owner(lines), bins


def verify_pressure(lines, routes, windows, required):
    rows = list(read_rows(lines, "binding_pressure"))
    if not rows and not required:  # Historical reports predate the pressure breakdown.
        return
    if sorted(int(row["binding_pressure"]) for row in rows) != sorted(routes):
        raise ValueError("expected one pressure report per binding")
    tails = {}
    for stage in ("AB", "AC"):
        data = list(read_rows(lines, "binding_tail", stage=stage))
        if sorted(int(t["binding_tail"]) for t in data) != sorted(routes):
            raise ValueError(f"expected one {stage} tail per binding")
        tails[stage] = {int(t["binding_tail"]): t for t in data}
    phases = []
    for row in rows:
        k = int(row["binding_pressure"])
        slow, n = totals(routes[k])
        groups = histogram(row["bc_by_late_ab"], 4)
        if totals(groups) != (slow, n):
            raise ValueError(f"binding {k} pressure differs from BC tail")
        # Overlap is a subset, not a fifth category. Both slow and non-slow
        # orders in this subset must fit their respective full populations.
        (hits, overlap), = histogram(row["overlap"], 1)
        if hits > slow or overlap - hits > n - slow:
            raise ValueError(f"binding {k} invalid overlap subset")
        before, during = int(row["ac_before"]), int(row["ac_during"])
        if not 0 <= before <= totals(groups[2:])[1] or not 0 <= during <= n - before:
            raise ValueError(f"binding {k} invalid AC breakdown")
        for stage, over in (("AB", before), ("AC", before + during)):
            tail = tails[stage][k]
            if (int(tail["n"]), int(tail["budget_ns"]), int(tail["over_budget"])) != (n, 50000, over):
                raise ValueError(f"binding {k} pressure differs from {stage} tail")
        phases.append(verify_windows(row["phase_50us"], routes[k], (slow, n)))
    if [totals(group) for group in zip(*phases)] != windows:
        raise ValueError("binding phases differ from full BC windows")


def compare(lines, bindings, control, *, require_pressure=False, require_edges=False):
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
    windows = verify_windows(single(lines, key)[key], [totals(group) for group in zip(*routes.values())],
                             (int(stage["over_budget"]), int(stage["n"])))
    verify_pressure(lines, routes, windows, require_pressure)
    verify_cadence(lines, "bc", int(stage["over_budget"]))
    verify_edges(lines, "bc", windows, sum(r[3][0] for r in routes.values()), require_edges)
    for k, bins in sorted(routes.items()):
        # Four pairs of raw fractions. An empty bin (0/0) is not a zero rate.
        pairs = ",".join(f"{a}/{b}:{c}/{d}" for (a, b), (c, d) in zip(bins, idle))
        yield f"binding={k} bc_vs_idle={pairs}"


def main(folder, *, require_pressure=False, require_edges=False):
    try:
        control = baseline((folder / "idle-clock").read_text().splitlines(), require_edges=require_edges)
    except (OSError, KeyError, ValueError) as error:
        print(f"idle-clock: control unavailable ({error})", file=sys.stderr)
        return 1
    complete = incomplete = 0
    for name, bindings in workloads():
        try:
            lines = (folder / name).read_text().splitlines()
            for row in compare(lines, bindings, control, require_pressure=require_pressure,
                               require_edges=require_edges):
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
    sys.exit(main(Path(sys.argv[1]), require_pressure=True, require_edges=True))
