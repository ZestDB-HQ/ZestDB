import argparse
import json
import statistics
import sys
import time
import warnings
from collections.abc import Callable, Mapping, Sequence
from typing import Any, TypeAlias, TypedDict

import zestdb

# The benchmark talks to a local test server: the warning about an unencrypted or unverified connection is expected
warnings.filterwarnings("ignore", category=zestdb.InsecureConnectionWarning)

ConnArgs: TypeAlias = tuple[str, int, str, str, bool]
"""host, port, user, password, tls: plain values, picklable for worker processes."""
Stats: TypeAlias = dict[str, float]
"""count, avg, med, p95, p99, best and worst of a list of latencies."""
Action: TypeAlias = Callable[[zestdb.Client], object]
"""Runs the measured command."""


class ScenarioResult(TypedDict):
    scenario: str
    rows: int
    latency_ms: Stats


def base_parser(description: str) -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description=description)
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=7321)
    p.add_argument("--user", default="bob")
    p.add_argument("--password", default="bob")
    p.add_argument("--ssl", action="store_true", help="connect over TLS (server started with useSSL: true); the certificate is not verified")
    p.add_argument("--json", metavar="PATH", help="also write the results to this JSON file")
    return p


def conn_args(args: argparse.Namespace) -> ConnArgs:
    """The values to pass to connect_with(*conn_args(args))."""
    return (args.host, args.port, args.user, args.password, args.ssl)


def connect_with(host: str, port: int, user: str, password: str, tls: bool) -> zestdb.Client:
    # No reply timeout: a 250,000-command batch or a restore can take longer than the default
    return zestdb.connect(host, port=port, username=user, password=password, tls=tls, timeout=None)


def connect(args: argparse.Namespace) -> zestdb.Client:
    return connect_with(*conn_args(args))


def timed(pipe: zestdb.Pipeline) -> tuple[float, list[Any]]:
    """Send the queued commands, return (latency in ms, results; failed commands as exceptions)."""
    t0 = time.perf_counter()
    results = pipe.execute()
    return (time.perf_counter() - t0) * 1000.0, results


def summarize(latencies_ms: list[float]) -> Stats:
    s = sorted(latencies_ms)
    n = len(s)
    return {
        "count": n,
        "avg": statistics.mean(s),
        "med": statistics.median(s),
        "p95": s[min(n - 1, int(n * 0.95))],
        "p99": s[min(n - 1, int(n * 0.99))],
        "best": s[0],
        "worst": s[-1],
    }


def rows(result: object) -> int:
    """Rows read or changed: a count, or the size of the returned list or dict."""
    if isinstance(result, int):
        return result
    return len(result) if isinstance(result, (list, dict)) else 0


def measure(client: zestdb.Client, name: str, action: Action, runs: int) -> ScenarioResult:
    latencies: list[float] = []
    result: object = None
    for _ in range(runs):
        t0 = time.perf_counter()
        try:
            result = action(client)
        except zestdb.ZestError as e:
            sys.exit(f"{name!r} failed: {e}")
        latencies.append((time.perf_counter() - t0) * 1000.0)
    out: ScenarioResult = {"scenario": name, "rows": rows(result), "latency_ms": summarize(latencies)}
    print(f"  {name:<26} {out['rows']:>8,} rows  {out['latency_ms']['med']:>10.2f} ms (median)")
    return out


def print_table(results: list[ScenarioResult]) -> None:
    print("\n" + "=" * 92)
    print(f"  {'Scenario':<26} | {'Rows':>8} | {'Runs':>4} | {'Avg (ms)':>9} | {'Med (ms)':>9} | {'Best (ms)':>9} | {'Worst (ms)':>10}")
    print("-" * 92)
    for r in results:
        s = r["latency_ms"]
        print(f"  {r['scenario']:<26} | {r['rows']:>8,} | {s['count']:>4} | {s['avg']:>9.2f} | {s['med']:>9.2f} | {s['best']:>9.2f} | {s['worst']:>10.2f}")
    print("=" * 92)


def int_list(text: str) -> list[int]:
    return [int(x.replace("_", "")) for x in text.split(",")]


def write_json(path: str | None, results: Sequence[Mapping[str, object]]) -> None:
    if path:
        with open(path, "w", encoding="utf-8") as f:
            json.dump(results, f, indent=2)
        print(f"Results written to {path}")
