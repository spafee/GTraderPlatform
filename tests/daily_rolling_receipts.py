"""Independent post-run check for the fixed 50-day, all-buy rolling fixture."""
from array import array
from datetime import date, timedelta
import zlib


def check_segment(term, venue_day, archive, receipt):
    """Build the Sink key and all v2 receipt words from the fixture schedule."""
    generation = term + 6
    orders = 2000
    rows = 7 + 3 * orders
    assert len(archive) == rows * 970, term
    key = (18, 1, 99, generation, 11, rows)
    # Sink stores native uint64 words. The archive itself is big endian.
    words = array("Q", key)
    words.extend((2, *key, 0x4D424731, 1, 1, 11, generation, 11, 0, 0,
                  len(archive), zlib.crc32(archive), 2, generation, venue_day, 2 * orders, 2))

    # Per-segment replay funding, separate from the cumulative marked account.
    opening = 10**15
    lots = orders // 2
    balance, margin = opening - 2 * lots, 100 * lots
    for account in (10, 11):
        words.extend((account, 1, 1, 2, 3, *b"USD", opening, 100, 2, 128, rows, lots, 0,
                      balance, balance - margin, margin, 0, 2 * lots, 0))
    words.append(4)
    for account in (10, 11):
        for instrument in (99, 100):
            words.extend((account, 7, instrument, lots // 2))

    # Eight routes, each with its first lane followed by 249 private lanes.
    offset = (term - 1) * orders
    scopes = [(1, 10 + k // 4, 7, 99 + k % 2, 100 + 9 * (term - 1) + k,
               1000 + 2 * k, 7, 42 + 2 * (term - 1), venue_day, 300 + k // 2 % 2,
               20 + k, 3, generation) for k in range(8)]
    ingress = [[] for _ in scopes]
    trades = []
    reported = 0

    def fill():
        nonlocal reported
        k = reported % 8
        ingress[k].append(trades[reported])
        reported += 1

    for i in range(orders):
        turn, k = divmod(i, 8)
        lane = k if not turn else 8 + 249 * k + turn - 1
        plan = 602 + offset + lane
        hold = 802 + offset + lane
        scope = scopes[k]
        common = (plan, 100 + offset + k * 250 + turn, 1, scope[1], 902 + offset + lane,
                  1, hold, 7, scope[3], 1, hold, 1, 99, scope[4], turn + 1)
        ingress[k].append((0, 1, *common, 0, plan, 0, 0, 1, 0))
        seq = turn + 2
        trades.append((0, 3, *common, seq, seq, seq, 0, 1, 99))
        # Live depth is 32 per route. Drain two reports per order at the end.
        if i + 1 >= 256:
            fill()
            if reported < i + 1 and orders - i <= 256:
                fill()
    assert reported == orders

    by_order = sorted(trades, key=lambda f: f[6])
    words.append(orders)
    for f in by_order:
        words.extend((f[5], 7, f[10], f[6], f[8], f[3], 0, 1, 0, 99, 0, 1, 1, 0, 0, 0, 0, 0))
    routes = sorted(range(8), key=scopes.__getitem__)
    words.append(8)
    for k in routes:
        last = 100 + (term - 1) * 20010 + (orders - 7 + k) * 10
        words.extend((*scopes[k], term, 250, last + 2, last + 4, 250, 500, 250, 0, 0))
    words.append(orders)
    for i, f in enumerate(trades):
        scope = scopes[i % 8]
        words.extend((f[18], 1, 7, scope[5], f[17], f[2], f[2], 1, f[19], f[6], 1, f[5],
                      scope[4], 7, f[10], 1, 1, 99, scope[7], 1, 1, 99, 0))
    words.append(8)
    for k in routes:
        words.append(len(ingress[k]))
        for fact in ingress[k]:
            words.extend(fact)
    words.append(orders)
    for f in by_order:
        words.extend((f[6], f[5], 1, 9900, 2, 100, 0, 0))

    expected = words.tobytes()
    assert len(receipt) == len(expected), (term, len(receipt), len(expected))
    if receipt != expected:
        index = next(i for i, (a, b) in enumerate(zip(expected, receipt)) if a != b)
        raise AssertionError(f"segment {term} receipt differs at word {index // 8}")


def check_receipts(root):
    # The first cut after a settlement still uses the previous venue date.
    venue = date(2024, 11, 28)
    for term in range(1, 101):
        if term >= 4 and term % 2 == 0:
            venue += timedelta(days=3 if venue.weekday() == 4 else 1)
        segment = root / "segments" / str(term)
        check_segment(term, int(venue.strftime("%Y%m%d")), (segment / "local").read_bytes(),
                      (segment / "committed").read_bytes())
    print("rolling_verified_receipts=100 rolling_verified_orders=200000", flush=True)
