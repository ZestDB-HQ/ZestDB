"""A simple job queue: `getdel` hands each job to one worker only, without any lock.

A job is gone once a worker has taken it: if the worker crashes before the end, the job is lost. Use it for work that
can be, or note the jobs in progress under another key.
"""
import datetime
import threading

from zestdb import Match

from connection import connect


def add_jobs(count: int) -> None:
    with connect() as client:
        for _ in range(count):
            number = client.incr("seq:job")
            client.set(f"job:{number:09}", {"send": f"mail {number}"})  # padded, so that `keys` lists the oldest first


def work(name: str) -> None:
    done = 0
    with connect() as client:
        while waiting := client.keys(Match.PREFIX, "job:", limit=10):
            for key in waiting:
                job = client.getdel(key)
                if job is not None:  # None: another worker was faster
                    done += 1
    print(f"{name} did {done} jobs", flush=True)


if __name__ == "__main__":
    with connect() as main:
        now = datetime.datetime.now().isoformat(timespec="seconds")
        print("previous run:", main.getset("jobs:last-run", now) or "never")  # stores the new date, returns the old one
    add_jobs(60)
    workers = [threading.Thread(target=work, args=(f"worker {i}",)) for i in range(1, 4)]
    for worker in workers:
        worker.start()
    for worker in workers:
        worker.join()
