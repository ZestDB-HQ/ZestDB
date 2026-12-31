#!/usr/bin/env python3
"""Stops real servers brutally under random writes, then checks that every confirmed write is there. The four scenarios run at once:

- kill: `kill -9`, or a clean stop from time to time;
- power: the same, then every file is cut at its last synced size, as a power cut would;
- clients: power cuts while 24 clients share the syncs of two shards;
- replica: a primary and its replica, killed in turn, and an observer of each, which must all end with the same data.
"""

import json
import multiprocessing
import random
import subprocess
import threading
import time
import urllib.request
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

from zest import WORK, Client, Commands, Server, arguments, kill_all, same


def power_env(name):
    return {"LD_PRELOAD": str(WORK / "power_cut.so"), "SYNC_LOG": str(WORK / name / "syncs"), "SYNC_DELAY": str(WORK / name / "delay")}


def cut_power(server):
    """@return the files that lost something"""
    synced = {}
    for line in (server.dir / "syncs").read_text().splitlines():
        what, inode, size = line.split()
        synced[int(inode)] = int(size) if what == "SYNC" else 0
    lost = []
    for path in (server.dir / "db").rglob("*"):
        if path.is_file() and path.stat().st_size > (keep := synced.get(path.stat().st_ino, 0)):
            lost.append(path.name)
            with open(path, "r+b") as file:
                file.truncate(keep)
    return lost


def one_client(binary, seconds, seed, mode):
    rng = random.Random(f"{mode}{seed}")
    server = Server(
        binary, mode, env=power_env(mode) if mode == "power" else None, MaxValueSize=2500, CompactingInterval=rng.choice([1, 3]),
        SegSize=rng.choice([3000, 20000, 128000]), CacheSize=rng.choice([0, 20, 1000]),
    ).start()  # fmt: skip
    commands, data, stops, writes, problems = Commands(rng), {}, 0, 0, []
    end = time.monotonic() + seconds
    while time.monotonic() < end and not problems:
        client = Client(server.port)
        stop_at = time.monotonic() + rng.uniform(0.2, 2)
        while time.monotonic() < stop_at:
            batch = [commands.next(data) for _ in range(rng.choice([1, 1, 5, 40]))]
            writes += len(batch)
            for (command, code), reply in zip(batch, client.many([command for command, _ in batch])):
                if code is not None and reply["code"] != code:
                    problems.append(f"{command[:80]}: code {reply['code']} instead of {code}")

        states = {}  # of the keys that the last request changes: each one may be in any of them
        stops += 1
        if rng.random() < 0.25:
            if server.stop() != 0:
                problems.append("the server did not stop cleanly")
            if mode == "power" and [name for name in cut_power(server) if name not in ("CLEAN", "WAL")]:
                problems.append("a clean stop left data that is not on the disk")
        else:
            after, batch = dict(data), []
            for _ in range(rng.choice([1, 5, 60])):
                before = dict(after)
                batch.append(commands.next(after)[0])
                for key in before.keys() | after.keys():
                    if before.get(key) != after.get(key):
                        states.setdefault(key, [data.get(key)]).append(after.get(key))
            client.send(batch)
            time.sleep(rng.choice([0, 0, 0.0005, 0.002, 0.01]))
            server.kill()
            if mode == "power":
                cut_power(server)
        client.close()
        server.start()

        client = Client(server.port)
        keys = sorted(data.keys() | states.keys())
        values = client.many([f"get {key}" for key in keys] or ["info"])
        ttls = client.many([f"ttl {key}" for key in keys] or ["info"])
        for key, value, ttl in zip(keys, values, ttls):
            for state in states.get(key, [data.get(key)]):
                if is_state(value, ttl, state):
                    data.pop(key, None)
                    if state:
                        data[key] = state
                    break
            else:
                problems.append(f"{key}: {str(value)[:100]}, ttl {ttl['response']}, instead of {str(data.get(key))[:100]}")
        if (count := int(client.run("count")["response"])) != len(data) and not problems:
            problems.append(f"{count} keys instead of {len(data)}")
        client.close()
    return f"{stops} stops, {writes} writes", problems


def is_state(value, ttl, state):
    if state is None or value["code"] != 0:
        return state is None and value["code"] == 200
    left = int(ttl["response"])
    in_time = left == -1 if state[1] is None else abs(state[1] - time.time() - left) < 15
    return in_time and same(value["response"], state[0])


def shared_syncs(binary, seconds, seed, mode):
    rng = random.Random(seed)
    server = Server(binary, mode, env=power_env(mode), SegSize=128000, CompactingInterval=2).start()
    client, shards = Client(server.port), {}
    counts = keys_per_shard(server)
    while sum(len(keys) >= 24 for keys in shards.values()) < 2:
        key = f"q{sum(map(len, shards.values()))}"
        client.run(f'set {key} "0"')
        before, counts = counts, keys_per_shard(server)
        shards.setdefault(next(shard for shard in counts if counts[shard] != before[shard]), []).append(key)
    first, second = [keys for keys in shards.values() if len(keys) >= 24][:2]
    (server.dir / "delay").write_text("20")  # as a slow disk, so that the clients wait for the same syncs

    sent, confirmed = dict.fromkeys(first[:24] + second[:24], 0), {}
    stops, problems = 0, []
    end = time.monotonic() + seconds
    while time.monotonic() < end and not problems:

        def write(connection, keys):
            try:
                while True:
                    for key in keys:
                        sent[key] += 1
                    for key, reply in zip(keys, connection.many([f'set {key} "{sent[key]}"' for key in keys])):
                        if reply["code"] == 0:
                            confirmed[key] = sent[key]
            except OSError:
                pass  # the server is dead

        threads = [threading.Thread(target=write, args=(Client(server.port), keys)) for keys in zip(first[:24], second[:24])]
        for thread in threads:
            thread.start()
        time.sleep(rng.uniform(0.3, 1.5))
        server.kill()
        for thread in threads:
            thread.join()
        cut_power(server)
        server.start()
        stops += 1
        client = Client(server.port)
        for key in sent:
            value = int(client.run(f"get {key}")["response"])
            if not confirmed.get(key, 0) <= value <= sent[key]:
                problems.append(f"{key}: {value}, but {confirmed.get(key, 0)} was confirmed")
            confirmed[key] = value
    return f"{stops} stops, {sum(sent.values())} writes", problems


def keys_per_shard(server):
    metrics = urllib.request.urlopen(f"http://127.0.0.1:{server.web_port}/metrics").read().decode()
    return dict(line.rsplit(" ", 1) for line in metrics.splitlines() if line.startswith("zestdb_keys{"))


def read_all(port):
    client = Client(port)
    rows = client.run("getby re .*")["response"] or []
    client.close()
    return {key: comparable(value) for row in rows for key, value in row.items()}


def comparable(value):
    try:
        return json.loads(value) if isinstance(value, str) else value
    except ValueError:
        return value


class Observer(threading.Thread):
    """Keeps a copy of the data up to date from the events, and resumes after each disconnection."""

    def __init__(self, port, rng):
        super().__init__(daemon=True)
        self.port, self.rng, self.data, self.position, self.done = port, rng, {}, None, False
        self.start()

    def run(self):
        while not self.done:
            try:
                self.follow(Client(self.port, timeout=5))
            except (OSError, ValueError):
                time.sleep(0.05)

    def follow(self, client):
        since = f" from {self.position[0]} {self.position[1]}" if self.position else ""
        reply = client.run("observe re .* on set del expire" + since)
        if reply["code"] == 214:  # the server no longer has the events since then
            self.position = None
        elif reply["code"] == 0:
            if not self.position:
                self.position = reply["response"]["historyId"], reply["response"]["nextSeq"]
                self.data = read_all(self.port)
            until = time.monotonic() + self.rng.uniform(0.2, 20)
            while time.monotonic() < until and not self.done:
                line = client.receive()[0]
                if line:  # an empty one shows that the connection lives
                    event = json.loads(line, strict=False)
                    if event["event"] == "set":
                        self.data[event["key"]] = comparable(event["value"])
                    else:
                        self.data.pop(event["key"], None)
                    self.position = self.position[0], event["seq"]
        client.close()


def replica(binary, seconds, seed, mode):
    rng = random.Random(seed)
    settings = {"MaxValueSize": 2500, "SegSize": 20000, "CompactingInterval": 2}
    history = f"replication:\n  historySize: {rng.choice([300, 5000, 100000])}\n"
    primary = Server(binary, "primary", users=(("t", "admin"), ("rep", "replica")), extra=history, **settings).start()
    link = f"  role: replica\n  primary: 127.0.0.1:{primary.port}\n  user: rep\n  password: t\n"
    second = Server(binary, "replica", extra=history + link, **settings).start()
    observers = {server.dir.name: Observer(server.port, random.Random(rng.random())) for server in (primary, second)}

    commands, data, stops, writes = Commands(rng), {}, 0, 0
    client, next_stop = Client(primary.port), time.monotonic() + 3
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        batch = [commands.next(data)[0] for _ in range(rng.choice([1, 5, 40]))]
        batch += [f'setex short{rng.randrange(60)} {rng.choice([1, 2, 3])} "x"'] * (rng.random() < 0.3)
        client.many(batch)
        writes += len(batch)
        time.sleep(rng.uniform(0, 0.005))
        if time.monotonic() > next_stop:
            server = rng.choice([second, second, primary])
            server.kill() if rng.random() < 0.7 else server.stop()
            time.sleep(rng.uniform(0, 1))
            server.start()
            stops += 1
            next_stop = time.monotonic() + rng.uniform(2, 6)
            client = Client(primary.port)

    # Until the short keys have expired and everyone has caught up
    end = time.monotonic() + 30
    while True:
        time.sleep(1)
        expected = read_all(primary.port)
        copies = {"the replica": read_all(second.port)} | {f"the observer of the {name}": dict(o.data) for name, o in observers.items()}
        wrong = {name: [key for key in expected.keys() | copy.keys() if expected.get(key) != copy.get(key)] for name, copy in copies.items()}
        if not any(wrong.values()) or time.monotonic() > end:
            break
    for observer in observers.values():
        observer.done = True
    return f"{stops} stops, {writes} writes", [f"{name} differs on {sorted(keys)[:5]}" for name, keys in wrong.items() if keys]


SCENARIOS = {"kill": one_client, "power": one_client, "clients": shared_syncs, "replica": replica}


def run(name, binary, seconds, seed):
    try:
        return SCENARIOS[name](binary, seconds, seed, name)
    finally:
        kill_all()  # the processes of a pool do not run atexit


if __name__ == "__main__":
    args = arguments(__doc__, "zestdb", seconds=30)
    source = Path(__file__).with_name("power_cut.c")
    subprocess.run(["cc", "-shared", "-fPIC", "-O1", "-Wall", "-o", WORK / "power_cut.so", source, "-ldl"], check=True)
    failed = False
    with ProcessPoolExecutor(len(SCENARIOS), multiprocessing.get_context("fork")) as pool:
        futures = {name: pool.submit(run, name, args.zestdb, args.seconds, args.seed) for name in SCENARIOS}
        for name, future in futures.items():
            summary, problems = future.result()
            print(f"{name}: {summary}, {len(problems)} problems (--seed {args.seed})")
            for problem in problems[:10]:
                print("   ", problem)
            failed |= bool(problems)
    raise SystemExit(failed)
