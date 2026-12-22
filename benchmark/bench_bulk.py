#!/usr/bin/env python3

import sys
from collections.abc import Callable
from typing import TypeAlias, TypedDict

import zestdb
from zestdb import Match

from common import Stats, base_parser, connect, summarize, timed, write_json

POPULATE_BATCH = 10_000

Queue: TypeAlias = Callable[[zestdb.Pipeline], zestdb.Pipeline]
"""Queues the measured command in a pipeline."""


class Result(TypedDict):
    scenario: str
    rows: int
    latency_ms: Stats


def populate(client: zestdb.Client, num: int) -> None:
    pipe = client.pipeline()
    for i in range(num):
        prefix = "bench_user:" if i % 2 == 0 else "bench_order:"
        pipe.set(f"{prefix}{i}", f"v_{i}")
        if len(pipe) >= POPULATE_BATCH or i == num - 1:
            pipe.execute()


def scenarios() -> list[tuple[str, Queue]]:
    """delete_by runs once, the others --repeat times."""
    return [
        ("count all", lambda p: p.count()),
        ("count prefix", lambda p: p.count(Match.PREFIX, "bench_user:")),
        ("count regex", lambda p: p.count(Match.REGEX, r"bench_user:\d*8")),
        ("count rare prefix", lambda p: p.count(Match.PREFIX, "bench_user:1234")),
        ("count no match", lambda p: p.count(Match.PREFIX, "nothing:")),
        ("keys prefix, lim 100", lambda p: p.keys(Match.PREFIX, "bench_user:", limit=100)),
        ("keys next page, lim 100", lambda p: p.keys(Match.PREFIX, "bench_user:", limit=100, after="bench_user:5")),
        ("keys all, lim 1000", lambda p: p.keys(limit=1000)),
        ("keys prefix, all", lambda p: p.keys(Match.PREFIX, "bench_user:")),
        ("keys regex", lambda p: p.keys(Match.REGEX, r"bench_user:\d*8")),
        ("getby prefix, lim 100", lambda p: p.get_by(Match.PREFIX, "bench_user:", limit=100)),
        ("getby prefix, all", lambda p: p.get_by(Match.PREFIX, "bench_user:")),
        ("getby contains", lambda p: p.get_by(Match.CONTAINS, ":12")),
        ("getby suffix", lambda p: p.get_by(Match.SUFFIX, "99")),
        ("getby regex", lambda p: p.get_by(Match.REGEX, r"bench_user:\d*8")),
        ("getby regex, no match", lambda p: p.get_by(Match.REGEX, "(a+)+$")),
        ("setby prefix, lim 1000", lambda p: p.set_by(Match.PREFIX, "bench_order:", "updated", limit=1000)),
        ("setby prefix, all", lambda p: p.set_by(Match.PREFIX, "bench_order:", "updated")),
        ("delby prefix, lim 1000", lambda p: p.delete_by(Match.PREFIX, "bench_order:", limit=1000)),
        ("delby prefix, all", lambda p: p.delete_by(Match.PREFIX, "bench_")),
    ]


def rows(result: object) -> int:
    """Keys read or changed: a count, or the size of the returned keys or entries."""
    if isinstance(result, int):
        return result
    return len(result) if isinstance(result, (list, dict)) else 0


def measure(client: zestdb.Client, name: str, queue: Queue, runs: int) -> Result:
    latencies: list[float] = []
    result: object = None
    pipe = client.pipeline()
    for _ in range(runs):
        queue(pipe)
        try:
            ms, (result,) = timed(pipe)
        except zestdb.ZestError as e:
            sys.exit(f"{name!r} failed: {e}")
        latencies.append(ms)
    out: Result = {"scenario": name, "rows": rows(result), "latency_ms": summarize(latencies)}
    print(f"  {name:<26} {out['rows']:>8,} rows  {out['latency_ms']['med']:>10.2f} ms (median)")
    return out


def main() -> None:
    p = base_parser(__doc__)
    p.add_argument("--entries", type=int, default=100_000, help="keys to populate (default: 100000)")
    p.add_argument("--repeat", type=int, default=5, help="runs per scenario (default: 5); delby, save and restore run once")
    p.add_argument("--archive", action="store_true", help="also measure save, lsaves and restore (restore replaces the database with the archive just taken)")
    args = p.parse_args()

    client = connect(args)
    sys.stdout.write(f"Populating {args.entries:,} keys ... ")
    sys.stdout.flush()
    populate(client, args.entries)
    print("done")

    results: list[Result] = []
    if args.archive:
        results.append(measure(client, "save", lambda p: p.admin.save(), 1))
        results.append(measure(client, "lsaves", lambda p: p.admin.list_saves(), args.repeat))
        latest = client.admin.list_saves()[-1]
        results.append(measure(client, "restore", lambda p: p.admin.restore(latest), 1))
    for name, queue in scenarios():
        results.append(measure(client, name, queue, 1 if name.startswith("delby") else args.repeat))
    client.close()

    print("\n" + "=" * 92)
    print(f"  {'Scenario':<26} | {'Rows':>8} | {'Runs':>4} | {'Avg (ms)':>9} | {'Med (ms)':>9} | {'Best (ms)':>9} | {'Worst (ms)':>10}")
    print("-" * 92)
    for r in results:
        s = r["latency_ms"]
        print(f"  {r['scenario']:<26} | {r['rows']:>8,} | {s['count']:>4} | {s['avg']:>9.2f} | {s['med']:>9.2f} | {s['best']:>9.2f} | {s['worst']:>10.2f}")
    print("=" * 92)
    write_json(args.json, results)


if __name__ == "__main__":
    main()
