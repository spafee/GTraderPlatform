"""Audit the hosted counter P99 gates independently of the idle-clock diagnostics."""
from pathlib import Path
import sys

from compare_counter_clock import read_rows, single, workloads


ORDERS = 200000
# QuoteFeed starts at index zero. Even instantaneous processing cannot
# accept the final quote before its absolute 250 us release deadline.
LAST_QUOTE_NS = (ORDERS - 1) * 250_000
BUDGET_NS = {"BC": 10000, "AC": 50000, "AD": 100000}


def by_binding(lines, prefix, count, **filters):
    rows = sorted(read_rows(lines, prefix, **filters), key=lambda row: int(row[prefix]))
    if [row[prefix] for row in rows] != [str(i) for i in range(count)]:
        raise ValueError(f"expected one {prefix} {filters} per binding 0..{count-1}")
    return rows


def check(lines, count):
    """Return the slowest binding P99s and discrepancies for one full workload."""
    lines = [line.strip() for line in lines]
    routes = by_binding(lines, "application_route", count)
    n = ORDERS // count
    worst, failures = [], []
    overall_p99 = {}
    missed = set()

    def expect(condition, label):
        if not condition:
            failures.append(label)

    def tail(row, samples, budget, label):
        p99, over = int(row["p99_ns"]), int(row["over_budget"])
        expect(int(row["n"]) == samples and int(row["budget_ns"]) == budget, f"{label}_scope")
        # timing_v2.hpp uses zero-based floor(n * .99) and counts values strictly over budget.
        expect(p99 >= 0 and 0 <= over <= samples and
               (p99 > budget) == (over >= samples - samples * 99 // 100), f"{label}_counts")
        if p99 > budget:
            failures.append(f"{label}={p99}")
        return p99, over

    for stage, budget in BUDGET_NS.items():
        rows = by_binding(lines, "binding_tail", count, stage=stage)
        values = []
        total = 0
        for k, row in enumerate(rows):
            p99, over = tail(row, n, budget, f"{stage}@{k}")
            values.append(p99)
            total += over
            expect(int(routes[k][stage + "_ns"]) == p99, f"{stage}@{k}_route")
            if p99 > budget:
                missed.add(k)
        peak = max(values)
        worst.append(f"{stage}={peak}@{values.index(peak)}")
        overall = single(lines, "application_stage", application_stage=stage)
        p99, over = tail(overall, ORDERS, budget, f"overall_{stage}")
        overall_p99[stage] = p99
        # Every binding has the same number of samples, divisible by 100.
        # The combined P99 must fall within the range of binding P99s.
        expect(total == over and min(values) <= p99 <= peak, f"{stage}_aggregate")

    # A <= B <= C <= D for every order. Quantiles of the same sample
    # preserve BC <= AC <= AD, both per binding and across all orders.
    expect(overall_p99["BC"] <= overall_p99["AC"] <= overall_p99["AD"], "overall_stage_order")
    for k, row in enumerate(routes):
        expect(int(row["BC_ns"]) <= int(row["AC_ns"]) <= int(row["AD_ns"]), f"stage_order@{k}")
        expect(int(row["n"]) == n and row["route_performance"] ==
               ("missed" if k in missed else "passed"), f"route@{k}")
    gate = single(lines, "binding_count")
    expect(int(gate["binding_count"]) == count and gate["binding_gate"] ==
           ("missed" if missed else "passed"), "binding_gate")
    summary = single(lines, "application_orders")
    expect(int(summary["application_orders"]) == ORDERS and int(summary["slots"]) == 500000, "capacity")
    expect(4000 <= int(summary["peak_accepted"]) <= ORDERS, f"peak_accepted={summary['peak_accepted']}")
    expect(LAST_QUOTE_NS <= int(summary["accepted_ns"]) < 51_000_000_000,
           f"accepted_ns={summary['accepted_ns']}")
    for field, needed in (("application_functional", "passed"), ("performance", "passed"),
                          ("enforce_performance", "1")):
        expect(summary[field] == needed, f"{field}={summary[field]}")
    return " ".join(worst), failures


def main(folder):
    failed = unavailable = reported = 0
    cases = list(workloads())
    if len(cases) != 13 or len({name for name, _ in cases}) != 13 or sum(n for _, n in cases) != 98:
        print("expected 13 distinct workloads covering 98 bindings", file=sys.stderr)
        return 1
    for name, count in cases:
        try:
            worst, failures = check((folder / name).read_text().splitlines(), count)
        except (OSError, KeyError, ValueError) as error:
            print(f"counter_acceptance={name} unavailable ({error})", file=sys.stderr)
            unavailable += 1
            continue
        reported += count
        failed += bool(failures)
        status = "failed=" + ",".join(failures) if failures else "passed"
        print(f"counter_acceptance={name} worst_binding_p99_ns {worst} {status}")
    print(f"workloads={len(cases)} reported_bindings={reported} failed={failed} unavailable={unavailable}")
    return int(failed + unavailable > 0)


if __name__ == "__main__":
    sys.exit(main(Path(sys.argv[1])))
