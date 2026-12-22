#!/usr/bin/env python3

import sys

import zestdb
from zestdb import Match

from common import Action, ScenarioResult, base_parser, connect, measure, print_table, write_json

POPULATE_BATCH = 10_000


def populate(client: zestdb.Client, num: int) -> None:
    pipe = client.pipeline()
    for i in range(num):
        prefix = "bench_user:" if i % 2 == 0 else "bench_order:"
        pipe.set(f"{prefix}{i}", f"v_{i}")
        if len(pipe) >= POPULATE_BATCH or i == num - 1:
            pipe.execute()


def scenarios() -> list[tuple[str, Action]]:
    """delete_by runs once, the others --repeat times."""
    return [
        ("count all", lambda c: c.count()),
        ("count prefix", lambda c: c.count(Match.PREFIX, "bench_user:")),
        ("count regex", lambda c: c.count(Match.REGEX, r"bench_user:\d*8")),
        ("count rare prefix", lambda c: c.count(Match.PREFIX, "bench_user:1234")),
        ("count no match", lambda c: c.count(Match.PREFIX, "nothing:")),
        ("keys prefix, lim 100", lambda c: c.keys(Match.PREFIX, "bench_user:", limit=100)),
        ("keys next page, lim 100", lambda c: c.keys(Match.PREFIX, "bench_user:", limit=100, after="bench_user:5")),
        ("keys all, lim 1000", lambda c: c.keys(limit=1000)),
        ("keys prefix, all", lambda c: c.keys(Match.PREFIX, "bench_user:")),
        ("keys regex", lambda c: c.keys(Match.REGEX, r"bench_user:\d*8")),
        ("getby prefix, lim 100", lambda c: c.get_by(Match.PREFIX, "bench_user:", limit=100)),
        ("getby prefix, all", lambda c: c.get_by(Match.PREFIX, "bench_user:")),
        ("getby exact key", lambda c: c.get_by(Match.EXACT, "bench_user:42")),
        ("getby contains", lambda c: c.get_by(Match.CONTAINS, ":12")),
        ("getby suffix", lambda c: c.get_by(Match.SUFFIX, "99")),
        ("getby regex", lambda c: c.get_by(Match.REGEX, r"bench_user:\d*8")),
        ("getby regex, no match", lambda c: c.get_by(Match.REGEX, "(a+)+$")),
        ("setby prefix, lim 1000", lambda c: c.set_by(Match.PREFIX, "bench_order:", "updated", limit=1000)),
        ("setby prefix, all", lambda c: c.set_by(Match.PREFIX, "bench_order:", "updated")),
        ("delby prefix, lim 1000", lambda c: c.delete_by(Match.PREFIX, "bench_order:", limit=1000)),
        ("delby prefix, all", lambda c: c.delete_by(Match.PREFIX, "bench_")),
    ]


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

    results: list[ScenarioResult] = []
    if args.archive:
        results.append(measure(client, "save", lambda c: c.admin.save(), 1))
        results.append(measure(client, "lsaves", lambda c: c.admin.list_saves(), args.repeat))
        latest = client.admin.list_saves()[-1]
        results.append(measure(client, "restore", lambda c: c.admin.restore(latest), 1))
    for name, action in scenarios():
        results.append(measure(client, name, action, 1 if name.startswith("delby") else args.repeat))
    client.close()

    print_table(results)
    write_json(args.json, results)


if __name__ == "__main__":
    main()
