#!/usr/bin/env python3
"""Opens with a new server the database that an older one left, after a clean stop then after a `kill -9`, and restores its archive."""

import random

from zest import Client, Commands, Server, arguments, same

args = arguments(__doc__, "old", "new")
for how in ("stop", "kill"):
    commands, data = Commands(random.Random(how), latest=False), {}
    server = Server(args.old, how, fsyncOnWrite="false", MaxValueSize=2500, SegSize=128000).start()

    def write(client, count):
        for _ in range(count):
            command, code = commands.next(data)
            reply = client.run(command)
            assert code is None or reply["code"] == code, (command, reply)

    def check(client, expected, what):
        assert int(client.run("count")["response"]) == len(expected), f"{what}: {client.run('count')} instead of {len(expected)}"
        for key, (value, expiry) in expected.items():
            assert same(client.run(f"get {key}")["response"], value), f"{what}: {key} changed"
            assert (int(client.run(f"ttl {key}")["response"]) == -1) == (expiry is None), f"{what}: the expiry of {key} changed"
        print(f"{how}: {what}, {len(expected)} keys")

    client = Client(server.port)
    write(client, 3000)
    assert client.run("save")["code"] == 0
    archive, archived = client.run("lsaves")["response"][-1], dict(data)
    write(client, 1000)
    getattr(server, how)()

    server.binary = args.new
    client = Client(server.start().port)
    check(client, data, "database opened")
    commands.latest = True
    write(client, 1000)
    server.kill()
    client = Client(server.start().port)
    check(client, data, "database written, then opened again")
    assert client.run(f"restore {archive}")["code"] == 0
    check(client, archived, "archive restored")
    assert server.stop() == 0
