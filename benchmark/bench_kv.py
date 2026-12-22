#!/usr/bin/env python3

import sys
import time
from collections.abc import Callable
from typing import Any, TypeAlias, TypedDict

import zestdb

from common import Stats, base_parser, connect, int_list, summarize, timed, write_json

EXPIRY = int(time.time() * 1000) + 3_600_000  # an absolute date for setexat and expireat
ANY = ...  # any result, as long as the command did not fail

Command: TypeAlias = Callable[[zestdb.Pipeline, str, int, int], zestdb.Pipeline]
"""Queues the command for key number i out of n: (pipeline, prefix, i, n)."""


class Result(TypedDict):
    mode: str
    num: int
    batch_size: int
    requests: int
    errors: int
    total_time: float
    throughput: float
    per_batch_ms: Stats
    per_cmd_ms: Stats


# (name, queues the command for key number i out of n, expected result), run in this order: each mode relies on the state the previous ones left
MODES: list[tuple[str, Command, object]] = [
    ("set", lambda pipe, p, i, n: pipe.set(f"{p}{i}", f"v_{i}"), None),
    ("get", lambda pipe, p, i, n: pipe.get(f"{p}{i}"), ANY),
    # As many reads as get, cycling over 1% of the keys: the case a cache is for
    ("get-hot", lambda pipe, p, i, n: pipe.get(f"{p}{i % max(1, n // 100)}"), ANY),
    ("get-miss", lambda pipe, p, i, n: pipe.get(f"{p}missing{i}"), None),
    ("exists", lambda pipe, p, i, n: pipe.exists(f"{p}{i}"), True),
    ("exists-miss", lambda pipe, p, i, n: pipe.exists(f"{p}missing{i}"), False),
    ("setnx-new", lambda pipe, p, i, n: pipe.setnx(f"{p}nx{i}", "v"), True),
    ("setnx-existing", lambda pipe, p, i, n: pipe.setnx(f"{p}nx{i}", "w"), False),
    ("check-match", lambda pipe, p, i, n: pipe.check(f"{p}{i}", f"v_{i}"), True),
    ("check-mismatch", lambda pipe, p, i, n: pipe.check(f"{p}{i}", "x"), False),
    ("check-absent", lambda pipe, p, i, n: pipe.check(f"{p}missing{i}", None), True),
    ("cas-match", lambda pipe, p, i, n: pipe.cas(f"{p}{i}", f"v_{i}", f"w_{i}"), True),
    ("cas-mismatch", lambda pipe, p, i, n: pipe.cas(f"{p}{i}", f"v_{i}", "x"), False),
    ("getset", lambda pipe, p, i, n: pipe.getset(f"{p}{i}", "v"), ANY),
    ("incr-new", lambda pipe, p, i, n: pipe.incr(f"{p}c{i}"), 1),
    ("incr-existing", lambda pipe, p, i, n: pipe.incr(f"{p}c{i}", 5), 6),
    ("decr", lambda pipe, p, i, n: pipe.decr(f"{p}c{i}"), 5),
    # jget, jset and jdel work on the JSON values that set-json stores
    ("set-json", lambda pipe, p, i, n: pipe.set(f"{p}j{i}", {"name": "Bob", "tags": ["a", "b"], "address": {"city": "Paris"}}), None),
    ("jget", lambda pipe, p, i, n: pipe.jget(f"{p}j{i}", "/address/city"), "Paris"),
    ("jset", lambda pipe, p, i, n: pipe.jset(f"{p}j{i}", "/address/city", "Lyon"), True),
    ("jdel", lambda pipe, p, i, n: pipe.jdel(f"{p}j{i}", "/address/city"), True),
    ("setex", lambda pipe, p, i, n: pipe.set(f"{p}t{i}", "v", ttl=3600), None),
    ("setexat", lambda pipe, p, i, n: pipe.set(f"{p}t{i}", "v", expire_at=EXPIRY), None),
    ("ttl", lambda pipe, p, i, n: pipe.ttl(f"{p}t{i}"), ANY),
    ("expire", lambda pipe, p, i, n: pipe.expire(f"{p}{i}", 3600), True),
    ("expireat", lambda pipe, p, i, n: pipe.expireat(f"{p}{i}", EXPIRY), True),
    ("persist", lambda pipe, p, i, n: pipe.persist(f"{p}{i}"), True),
    ("delif-mismatch", lambda pipe, p, i, n: pipe.delete_if(f"{p}nx{i}", "x"), False),
    ("delif-match", lambda pipe, p, i, n: pipe.delete_if(f"{p}nx{i}", "v"), True),
    ("getdel", lambda pipe, p, i, n: pipe.getdel(f"{p}t{i}"), "v"),
    ("del", lambda pipe, p, i, n: pipe.delete(f"{p}{i}"), True),
    ("del-miss", lambda pipe, p, i, n: pipe.delete(f"{p}{i}"), False),
]


def count_errors(results: list[Any], expected: object) -> int:
    """Count the failed commands and the results that differ from the expected one (some modes expect a refusal, e.g. False)."""
    return sum(1 for r in results if isinstance(r, zestdb.ZestError) or (expected is not ANY and r != expected))


def run(client: zestdb.Client, mode: str, command: Command, expected: object, num: int, batch_size: int, prefix: str) -> Result:
    latencies: list[float] = []
    errors = 0
    pipe = client.pipeline(raise_on_error=False)
    t_start = time.perf_counter()
    for i in range(num):
        command(pipe, prefix, i, num)
        if len(pipe) >= batch_size or i == num - 1:
            ms, results = timed(pipe)
            latencies.append(ms)
            errors += count_errors(results, expected)
    total = time.perf_counter() - t_start

    stats = summarize(latencies)
    return {
        "mode": mode.upper(),
        "num": num,
        "batch_size": batch_size,
        "requests": int(stats["count"]),
        "errors": errors,
        "total_time": total,
        "throughput": num / total,
        "per_batch_ms": stats,
        "per_cmd_ms": {k: v / batch_size for k, v in stats.items() if k != "count"},
    }


def print_card(r: Result) -> None:
    b, c = r["per_batch_ms"], r["per_cmd_ms"]
    print("=" * 62)
    print(f"  {r['mode']} — {r['num']:,} entries | batch={r['batch_size']:,}")
    print("=" * 62)
    print(f"  Requests      : {r['requests']:>12,}")
    print(f"  Errors        : {r['errors']:>12,}")
    print(f"  Total time    : {r['total_time']:>12.2f} s")
    print(f"  Throughput    : {r['throughput']:>12,.0f} ops/s")
    print("-" * 62)
    print(f"  {'Metric':<16}{'Per batch (ms)':>17}{'Per command (ms)':>17}")
    for name in ("avg", "med", "p95", "p99", "best", "worst"):
        print(f"  {name:<16}{b[name]:>17.3f}{c[name]:>17.4f}")
    print("=" * 62 + "\n")


def main() -> None:
    names = [name for name, _, _ in MODES]
    p = base_parser(__doc__)
    p.add_argument("--entries", type=int_list, default=[100_000, 1_000_000], help="comma-separated volumes (default: 100000,1000000)")
    p.add_argument("--batches", type=int_list, default=[1, 100, 1_000, 10_000, 100_000, 250_000], help="comma-separated batch sizes")
    p.add_argument("--modes", type=lambda s: s.split(","), default=names, help=f"comma-separated modes, run in this order (default: all): {','.join(names)}")
    p.add_argument("--prefix", default="tk_", help="key prefix (default: tk_)")
    p.add_argument("--cleanup", action="store_true", help="delete the benchmark keys at the end (delete_by prefix)")
    args = p.parse_args()
    unknown = [m for m in args.modes if m not in names]
    if unknown:
        p.error(f"unknown mode(s): {', '.join(unknown)}")

    client = connect(args)
    results: list[Result] = []
    for num in args.entries:
        for batch_size in args.batches:
            if batch_size > num:
                continue
            client.delete_by(zestdb.Match.PREFIX, args.prefix)
            for mode, command, expected in MODES:
                if mode not in args.modes:
                    continue
                sys.stdout.write(f"{mode.upper():<15} | entries {num:,} | batch {batch_size:,} ... ")
                sys.stdout.flush()
                r = run(client, mode, command, expected, num, batch_size, args.prefix)
                print("done")
                print_card(r)
                results.append(r)

    if args.cleanup:
        client.delete_by(zestdb.Match.PREFIX, args.prefix)
    client.close()

    print("=" * 94)
    print(f"  {'Mode':<15}| {'Entries':>10} | {'Batch':>8} | {'Time (s)':>8} | {'Ops/s':>11} | {'Avg/cmd (ms)':>12} | {'Errors':>6}")
    print("-" * 94)
    for r in results:
        print(f"  {r['mode']:<15}| {r['num']:>10,} | {r['batch_size']:>8,} | {r['total_time']:>8.2f} | {r['throughput']:>11,.0f} | {r['per_cmd_ms']['avg']:>12.5f} | {r['errors']:>6,}")
    print("=" * 94)
    write_json(args.json, results)


if __name__ == "__main__":
    main()
