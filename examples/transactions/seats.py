"""Book seats side by side while other customers do the same: every seat of a booking, or none of them.

Each seat is a key, `seat:<row><number>`, that holds its customer. Six customers book at the same time, each on its own
connection. No seat is sold twice and no booking is cut in half, without any lock: see `book()`.
"""
import os
import secrets
import threading
import warnings

import zestdb
from zestdb import Match, TransactionConflictError

ROWS, SEATS = "ABCDE", 10

# For a local server without TLS
warnings.filterwarnings("ignore", category=zestdb.InsecureConnectionWarning)


def connect() -> zestdb.Client:
    return zestdb.connect(os.environ.get("ZEST_HOST", "127.0.0.1"), port=int(os.environ.get("ZEST_PORT", "7321")),
                          username=os.environ.get("ZEST_USER", "bob"), password=os.environ.get("ZEST_PASSWORD", "bob"))


def find_free(client: zestdb.Client, count: int) -> list[str] | None:
    """`count` free seats in a row of the room, as of now."""
    taken = set(client.keys(Match.PREFIX, "seat:"))
    free = [block for row in ROWS for first in range(1, SEATS - count + 2)
            if taken.isdisjoint(block := [f"seat:{row}{n}" for n in range(first, first + count)])]
    return secrets.choice(free) if free else None


def book(client: zestdb.Client, customer: str, count: int) -> tuple[list[str] | None, int]:
    """Book `count` seats side by side. Returns them, or None if no row has room, and how many times it had to retry."""
    retries = 0
    while seats := find_free(client, count):
        transaction = client.transaction()
        for seat in seats:
            transaction.check(seat, None).set(seat, customer)  # only if the seat is still free
        try:
            transaction.execute()
            return seats, retries
        except TransactionConflictError:  # someone took one of them since find_free(): nothing was booked, look again
            retries += 1
    return None, retries


def run_customer(number: int) -> None:
    with connect() as client:
        for booking in range(4):
            customer = f"customer{number}-{booking}"
            seats, retries = book(client, customer, count=2 + booking % 2)
            names = ", ".join(s.removeprefix("seat:") for s in seats) if seats else "no room left"
            print(f"{customer}: {names}" + (f" (after {retries} retries)" if retries else ""), flush=True)


if __name__ == "__main__":
    with connect() as client:
        client.delete_by(Match.PREFIX, "seat:")
        customers = [threading.Thread(target=run_customer, args=(i,)) for i in range(1, 7)]
        for thread in customers:
            thread.start()
        for thread in customers:
            thread.join()
        room = client.get_by(Match.PREFIX, "seat:")
        print(f"{len(room)} of {len(ROWS) * SEATS} seats sold")
