"""A lock shared by several workers: only one of them builds the report at a time.

`setnx` with a TTL takes the lock, and `delete_if` releases it only if it is still ours. If a worker crashes, its lock
expires by itself.
"""
import secrets
import threading
import time
from collections.abc import Iterator
from contextlib import contextmanager

import zestdb

from connection import connect


@contextmanager
def lock(client: zestdb.Client, name: str, ttl: int) -> Iterator[bool]:
    """Gives True if the lock was free. `ttl` must be longer than the work, or another worker could start meanwhile."""
    key, owner = f"lock:{name}", secrets.token_urlsafe(16)
    taken = client.setnx(key, owner, ttl=ttl)
    try:
        yield taken
    finally:
        if taken:
            client.delete_if(key, owner)  # not `delete`: after the TTL, the lock may belong to someone else


def work(number: int) -> None:
    with connect() as client:
        for _ in range(3):
            with lock(client, "report", ttl=30) as taken:
                print(f"worker {number}: {'builds the report' if taken else 'someone else is on it'}", flush=True)
                time.sleep(0.05)


if __name__ == "__main__":
    workers = [threading.Thread(target=work, args=(i,)) for i in range(1, 5)]
    for worker in workers:
        worker.start()
    for worker in workers:
        worker.join()
