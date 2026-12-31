"""What the system tests share: a real server in a temporary folder, a client of the raw protocol, and random commands with the
data they must leave. Only the standard library, on Linux."""

import argparse
import atexit
import hashlib
import json
import os
import random
import re
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path

WORK = Path(tempfile.mkdtemp(prefix="zestdb_system_"))
atexit.register(shutil.rmtree, WORK, ignore_errors=True)
atexit.register(lambda: kill_all())  # before


def arguments(description, *binaries, seconds=0):
    parser = argparse.ArgumentParser(description=description)
    for name in binaries:
        parser.add_argument(name, type=lambda path: Path(path).resolve(strict=True))
    if seconds:
        parser.add_argument("--seconds", type=float, default=seconds)
        parser.add_argument("--seed", type=int, default=random.randrange(1_000_000), help="to repeat a run")
    return parser.parse_args()


def sha256(text):
    return hashlib.sha256(text.encode()).hexdigest()


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class Server:
    """`users` are (name, role) pairs, whose password is "t"."""

    all = []

    def __init__(self, binary, name, users=(("t", "admin"),), extra="", env=None, **settings):
        self.binary, self.dir, self.env = binary, WORK / name, env or {}
        self.port, self.web_port = free_port(), free_port()
        self.process, self.starts = None, 0
        self.dir.mkdir(parents=True)
        config = {
            "DbPath": "./db",
            "ArchiveStoragePath": "./archives",
            "DBPort": self.port,
            "WebPort": self.web_port,
            "AutoArchiveSaving": "false",
            "fsyncOnWrite": "true",
            "FlushInterval": 1,
            **settings,
        }
        text = "".join(f"{key}: {value}\n" for key, value in config.items()) + extra + "users:\n"
        for user, role in users:
            text += f"  - user: {user}\n    role: {role}\n    tokenHash: {sha256(sha256(user + 't'))}\n"
        (self.dir / "config.yaml").write_text(text)
        Server.all.append(self)

    def start(self, limit=60):
        self.starts += 1
        self.log_path = self.dir / f"log{self.starts}.txt"
        with open(self.log_path, "wb") as log:
            self.process = subprocess.Popen(
                [self.binary], cwd=self.dir, stdin=subprocess.DEVNULL, stdout=log, stderr=log, env={**os.environ, **self.env}
            )
        end = time.monotonic() + limit
        while time.monotonic() < end and self.process.poll() is None:
            try:
                socket.create_connection(("127.0.0.1", self.port), 1).close()
                return self
            except OSError:
                time.sleep(0.02)
        raise RuntimeError(f"{self.dir.name} did not start (exit code {self.process.poll()}):\n{self.log()[-2000:]}")

    def stop(self, limit=60):
        self.process.send_signal(signal.SIGTERM)
        return self.process.wait(limit)

    def kill(self):
        if self.process and self.process.poll() is None:
            self.process.kill()
            self.process.wait()

    def log(self):
        return re.sub(r"\x1b\[[0-9;]*m", "", self.log_path.read_text(errors="replace"))


def kill_all():
    for server in Server.all:
        server.kill()


class Client:
    def __init__(self, port, timeout=60):
        self.socket = socket.create_connection(("127.0.0.1", port), timeout)
        self.buffer = b""
        reply = self.run(f"Authorization: t.{sha256('tt')}")
        if reply["code"] != 0:
            raise ConnectionError(reply)

    @staticmethod
    def frame(commands):
        commands = [c if isinstance(c, bytes) else c.encode() for c in commands]
        body = b"".join(struct.pack(">I", len(c)) + c for c in commands)
        return struct.pack(">I", len(body)) + body

    def send(self, commands):
        self.socket.sendall(self.frame(commands))

    def receive(self):
        """The replies of one request, or one event."""
        while not (end := re.search(rb"(?<!\r)\n", self.buffer)):  # the replies of a request are separated by \r\n\r\n
            data = self.socket.recv(1 << 20)
            if not data:
                raise ConnectionError("closed by the server")
            self.buffer += data
        replies, self.buffer = self.buffer[: end.start()], self.buffer[end.end() :]
        return replies.split(b"\r\n\r\n")

    def many(self, commands):
        self.send(commands)
        return [json.loads(reply, strict=False) for reply in self.receive()]

    def run(self, command):
        return self.many([command])[0]

    def close(self):
        self.socket.close()


def quote(text):
    return '"' + text.replace("\\", "\\\\").replace('"', '\\"') + '"'


class Commands:
    """Random commands, each applied to a dict that maps the keys to (value, expiry date or None). `latest`: False for a server
    of 1.0, which has no `take`, `getex`, `jincr` nor empty value, and takes few commands in a `multi`."""

    KEYS = {"s": 250, "t": 60, "n": 12, "j": 20}  # any value (twice), a counter, a JSON document

    def __init__(self, rng, latest=True):
        self.rng, self.latest = rng, latest

    def value(self):
        if self.latest and self.rng.random() < 0.03:
            return ""
        if self.rng.random() < 0.5:
            return "".join(self.rng.choices("abcdefghij", k=self.rng.choice([1, 8, 60, 70, 300, 2000])))
        return self.rng.randbytes(self.rng.choice([4, 40, 900])).hex()

    def next(self, data):
        """@return a command, now applied to `data`, and the code it must get"""
        draw = self.rng.random()
        if draw < 0.03 and self.latest:
            return "multi\n" + "\n".join(self.applied(data) for _ in range(self.rng.randrange(2, 9))), 0
        if draw < 0.03:
            return "multi\n" + "\n".join(self.single(data, in_multi=True)[0] for _ in range(self.rng.randrange(2, 9))), 0
        if draw < 0.035:
            prefix, value = self.rng.choice(["s1", "s2", "t"]), self.value()
            matching = [key for key in data if key.startswith(prefix)]
            data.update({key: (value, data[key][1]) for key in matching})
            return f"setby sw {prefix} {quote(value)}", 0 if matching else None
        if draw < 0.04:
            prefix = self.rng.choice(["s3", "t1", "n1"])
            matching = [key for key in data if key.startswith(prefix)]
            for key in matching:
                del data[key]
            return f"delby sw {prefix}", 0 if matching else None
        if draw < 0.05 and self.latest:
            prefix, count = self.rng.choice(["s", "s1", "t", "n1"]), self.rng.randrange(1, 5)
            for key in sorted(key for key in data if key.startswith(prefix))[:count]:
                del data[key]
            return f"take sw {prefix} lim {count}", 0
        return self.single(data)

    def applied(self, data):
        """@return a command that does not stop a `multi`, now applied to `data`"""
        while True:
            after = dict(data)
            command, code = self.single(after)
            if code == 0 or (code == 200 and command.startswith(("del ", "getdel ", "expire ", "persist ", "getex "))):
                data.clear()
                data.update(after)
                return command

    def single(self, data, in_multi=False):
        kind = self.rng.choice("ssssttnj")
        key = f"{kind}{self.rng.randrange(self.KEYS[kind])}"
        value, expiry = data.get(key, (None, None))
        exists = value is not None
        found = 0 if exists else 200
        name = self.name(kind, in_multi)
        new, seconds = self.value(), self.rng.randrange(1000, 90000)

        if name in ("incr", "decr"):
            step = self.rng.randrange(1, 99)
            data[key] = (str(int(value or 0) + (step if name == "incr" else -step)), expiry)
            return f"{name} {key} {step}", 0
        if name == "document":
            data[key] = (json.dumps({"a": 1, "b": {"c": new}}), None)
            return f"set {key} {quote(data[key][0])}", 0
        if name == "jincr":
            if exists:
                document = json.loads(value)
                document["a"] = document.get("a", 0) - 7
                data[key] = (json.dumps(document), expiry)
            return f"jincr {key} /a -7", found
        if name in ("jset", "jdel"):
            document = json.loads(value) if exists else {}
            if name == "jset" and exists:
                document["a"] = self.rng.randrange(9999)
            elif "a" not in document:
                return f"jdel {key} /a", 213 if exists else 200
            else:
                del document["a"]
            data[key] = (json.dumps(document), expiry)
            return f"jset {key} /a \"{document['a']}\"" if name == "jset" else f"jdel {key} /a", 0
        if name in ("set", "getset"):
            data[key] = (new, None)
            return f"{name} {key} {quote(new)}", 0
        if name == "setex":
            data[key] = (new, time.time() + seconds)
            return f"setex {key} {seconds} {quote(new)}", 0
        if name == "setexat":
            data[key] = (new, time.time() + seconds)
            return f"setexat {key} {int(data[key][1] * 1000)} {quote(new)}", 0
        if name == "setnx":
            if not exists:
                data[key] = (new, None)
            return f"setnx {key} {quote(new)}", 207 if exists else 0
        if name in ("del", "getdel"):
            data.pop(key, None)
            return f"{name} {key}", found
        if name in ("expire", "getex"):
            if exists:
                data[key] = (value, time.time() + seconds)
            return f"{name} {key} {seconds}", found
        if name == "persist":
            if exists:
                data[key] = (value, None)
            return f"persist {key}", found
        # cas and delif, with the right value or another one
        right = exists and self.rng.random() < 0.6
        expected = quote(value if right else "another")
        if right and name == "cas":
            data[key] = (new, expiry)
        elif right:
            del data[key]
        code = 0 if right else 208 if exists else 200
        return f"cas {key} {expected} {quote(new)}" if name == "cas" else f"delif {key} {expected}", code

    def name(self, kind, in_multi):
        if in_multi:
            return "del" if kind in "nj" else self.rng.choice(["set"] * 6 + ["setex", "del", "del", "getdel", "getset"])
        if kind == "n":
            return self.rng.choice(["incr", "incr", "incr", "decr", "del", "expire"])
        if kind == "j":
            return self.rng.choice(["document", "jset", "jset", "jset", "jdel", "del"] + ["jincr"] * self.latest)
        others = ["getex"] * self.latest + ["setex", "setexat", "del", "del", "getdel", "getset", "setnx", "cas", "cas", "delif", "expire", "persist"]
        return self.rng.choice(["set"] * 6 + others)


def same(value, expected):
    """Compares the value of a reply, where a JSON document is an object, with the text that was written."""
    return value == (expected if isinstance(value, str) else json.loads(expected))
