"""Export the keys of a prefix as JSON lines, one page after the other: the whole database never travels in one reply.

    python export.py                    # every key
    python export.py user: > users.jsonl
"""
import json
import sys
from collections.abc import Iterator

import zestdb
from zestdb import Match

from connection import connect

PAGE = 1000  # each page makes the server look at all its keys: a few large pages cost less than many small ones


def pages(client: zestdb.Client, prefix: str) -> Iterator[list[str]]:
    after = None
    while keys := client.keys(Match.PREFIX, prefix, limit=PAGE, after=after) if prefix else client.keys(limit=PAGE, after=after):
        yield keys
        after = keys[-1]


def export(client: zestdb.Client, prefix: str) -> int:
    count = 0
    for keys in pages(client, prefix):
        batch = client.pipeline()
        for key in keys:
            batch.get(key, raw=True).ttl(key)
        results = batch.execute()
        for key, value, ttl in zip(keys, results[::2], results[1::2], strict=True):
            if value is not None:  # deleted or expired since the page was read
                print(json.dumps({"key": key, "value": value, "ttl": ttl if ttl > 0 else None}))
                count += 1
    return count


if __name__ == "__main__":
    with connect() as main:
        print(f"{export(main, sys.argv[1] if len(sys.argv) > 1 else '')} keys", file=sys.stderr)
