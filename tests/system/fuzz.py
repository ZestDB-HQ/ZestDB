#!/usr/bin/env python3
"""Random commands and damaged frames on a server built with AddressSanitizer and UndefinedBehaviorSanitizer: it must answer all
of them with JSON, stay alive and report nothing."""

import collections
import json
import random
import socket
import time

from zest import Client, Server, arguments, quote

args = arguments(__doc__, "zestdb", seconds=30)
rng = random.Random(args.seed)
pick = rng.choice

KEYS = [f"k{i}" for i in range(40)]
KEYS += ["user:1", "é", "a" * 64, "a" * 65, "x" * 300, "", " ", "\t", "\0", "k\0z", "ÿ", "'", "lim", "after", "ex", "absent", "multi"]
NUMBERS = ["0", "1", "-1", "7", "60", "4294967295", "4294967296", "9223372036854775807", "-9223372036854775807", "9223372036854775808"]
NUMBERS += ["18446744073709551615", "18446744073709551616", "1e9", "0x10", "+5", "007", "3.5", "NaN", "", "9" * 23]
DOCUMENTS = ['{"a":1}', '{"a":{"b":[1,2,{"c":null}]},"~k":"/x","é":"\\u00e9"}', "[]", "[1,[2,[3]]]", '"text"', "true", "{", "nul"]
DOCUMENTS += ['{"a":1,"a":2}', "\ufeff{}", "[" * 60 + "]" * 60, "[" * 3000 + "]" * 3000]
POINTERS = ["", "/", "/a", "/a/b/2/c", "/a/b/-", "/a/b/9", "/a/b/01", "/~0k", "/~1", "/~", "/~2", "/é", "a", "/0/0", "/-", "/" * 300]
POINTERS += ["/a/b/18446744073709551616"]
REGEXES = [".*", "k[0-9]+", "(k|u).*", "(a+)+$", "[", "(", "a{99999}", "(?=a)", r"\1", r"(a)\1", "[[:alpha:]]+", "[z-a]", "", "^$"]
REGEXES += [".{1000}", "((((((a?)?)?)?)?)?)", r"\d", r"\u0061", "[^\\x00]", "a|", "|", "*", "k{0,3}[^9]", "\\"]
SCRIPTS = ["return 1", "x = ", "\x1bLua", "zest.set('a', 'b')", "zest.register_function('f1', 5)", "for i = 1, 1e9 do end"]
SCRIPTS += [
    f"zest.register_function('f{rng.randrange(1, 6)}', function(a, b, ...) {body} end)"
    for body in (
        "return select('#', ...)",
        "return zest.get(a)",
        "zest.set(a, b or 'z', 5) return zest.ttl(a)",
        "return #zest.keys('re', a or '.*')",
        "return tostring(string.find(b or ('a'):rep(24), a or '(a*)*b'))",
        "return zest.call('f1', a, b)",
        "local r = zest.multi({{'check', a, nil}, {'set', a, 'v', 3}, {'del', a}, {'getset', a, 'w'}}) return r and #r",
        "while true do end",
        "local t = {} while true do t[#t + 1] = ('x'):rep(9999) .. #t end",
        "error({})",
        "return string.format(a or '%q', 1/0, 2, 3)",
        "return zest.jset(a, b, '1')",
        "local r = zest.multi({{'incr', a}, {'jincr', b, '/a'}, {'getex', b, 5}, {'cas', a, '1', ''}, {'jset', b, '/a', '2'}}) return r and #r",
    )
]
SCRIPTS += [
    "zest.register_trigger{ name = 'before', phase = 'before', event = 'set', mode = 'sw', pattern = 'user', fn = function(k, v) return v .. '!' end }",
    "zest.register_trigger{ name = 'count', phase = 'after', event = 'del', fn = function(k) zest.incr('dels') end }",
    "zest.register_trigger{ name = 'copy', phase = 'after', event = 'set', mode = 're', pattern = 'k1.*', fn = function(k, v) zest.set('k2' .. k, v) end }",
]
ADMIN = ["info", "gcfg", "help", "flush", "lsaves", "clients", "clients kill 1", "slowlog", "slowlog clear", "save", "restore x.zip", "stats"]
ADMIN += ["restore ../x.zip", "reload", "script ls", "script reload", "script reload s1", "script del s1", "script", "script del ../../x"]
ADMIN += ["user ls", "user add bob p read", "user role bob write", "user role bob zz", "user prefix bob k", "user prefix bob", "user del bob"]
SETTINGS = ["cachesize", "cachememory", "indexmemory", "segsize", "maxkeysize"]
SAFE_SETTINGS = ["segsize 20000", "maxvaluesize 9000", "maxkeysize 64", "indexmemory 0", "jsononly 0", "zzz 1", "networkvalidationstr ["]
FRAMES = ['set a "b"', "getby sw k", 'multi\nset a "b"', 'jset a /b "1"', "observe sw k", "Authorization: t.x", "replicate - 0"]


def value():
    size = pick([0, 1, 5, 80, 900])
    return pick([pick(DOCUMENTS), pick(NUMBERS), "".join(rng.choices('AB"\\\n\r\t\0é€ ', k=size)), "y" * pick([63, 64, 8999, 9000, 9001, 20000])])


def rule():
    mode = pick(["eq", "sw", "ct", "ew", "re", "RE", "zz", ""])
    return f"{mode} {pick(REGEXES if mode.lower() == 're' else ['k', 'k1', 'user:', 'é', '', 'ÿ'])}"


def tail():
    number, key = pick(NUMBERS), pick(KEYS)
    options = [f" lim {number}", f" after {key}", f" between {key} {pick(KEYS)}", " rev", " lim", " after", " between k"]
    return "".join(rng.sample(options, k=pick([0, 0, 1, 2, 3])))


def damaged(frame):
    frame = bytearray(frame)
    for _ in range(rng.randrange(1, 5)):
        frame[rng.randrange(len(frame))] = rng.randrange(256)
    return bytes(frame)


def command():
    key, number, pointer = pick(KEYS), pick(NUMBERS), pick([quote, str])(pick(POINTERS))
    arguments_of_call = " ".join(quote(pick([key, value(), pick(REGEXES), pick(POINTERS)])) for _ in range(rng.randrange(4)))
    name = pick(["get", "del", "ttl", "exists", "persist", "getdel"])
    text = pick(
        [
            f"set {key} {quote(value())}",
            f"set {key} {quote(value())}",
            f"{name} {key}",
            f"getset {key} {quote(value())}",
            f"{pick(['setex', 'setexat'])} {key} {number} {quote(value())}",
            f"{pick(['expire', 'expireat', 'getex', 'incr', 'decr'])} {key} {number}",
            f"setnx {key} {quote(value())}{pick(['', ' ex', f' ex {number}'])}",
            f"{pick(['check', 'delif'])} {key} {pick([quote(value()), 'absent'])}",
            f"cas {key} {quote(value())} {quote(value())}",
            f"{pick(['jget', 'jdel'])} {key} {pointer}",
            f"jset {key} {pointer} {quote(value())}",
            f"jincr {key} {pointer} {number}",
            f"jfind {pick(['k', 'k', 'user:'])} {pick(['/a', '/a', pointer])} {quote(pick([pick(DOCUMENTS), '1', number]))}{tail()}",
            f"{pick(['getby', 'delby', 'count', 'keys', 'take'])} {rule()}{tail()}",
            f"setby {rule()} {quote(value())}{tail()}",
            f"call f{rng.randrange(7)} {arguments_of_call}",
            f"script load {pick(['s1', 's2', 's3', '../x', 'é', ''])} {quote(pick(SCRIPTS))}",
            pick(ADMIN),
            f"scfg {pick([*SAFE_SETTINGS, pick(SETTINGS) + ' ' + pick(['0', '1', '7', '60', '4096', '1000000', '-1', '3.5', '5MB', ''])])}",
            "multi",
            None,
        ]
    )
    if text is None:
        return damaged(pick(FRAMES).encode())
    if text == "multi":
        return pick([b"\n", b"\r\n", b"\n\n"]).join([b"multi", *(command() for _ in range(rng.randrange(6)))])
    return text.encode()


server = Server(
    args.zestdb, "fuzz", users=(("t", "admin"), ("reader", "read"), ("rep", "replica")), CompactingInterval=1, SegSize=20000,
    MaxValueSize=9000, IndexMemory=pick(["0", "3MB"]), CacheSize=pick([0, 5, 1000]), NetworkValidation="'.*'",
    JsonIndexes="[{prefix: k, pointer: /a}, {prefix: 'user:', pointer: /a/b}]",
    env={"ASAN_OPTIONS": "detect_leaks=1:exitcode=77", "UBSAN_OPTIONS": "print_stacktrace=1"},
).start()  # fmt: skip
codes, problems, recent, client = collections.Counter(), [], collections.deque(maxlen=30), None
end = time.monotonic() + args.seconds
while time.monotonic() < end and server.process.poll() is None:
    try:
        client = client or Client(server.port)
        draw = rng.random()
        if draw < 0.93:
            batch = [command() for _ in range(pick([1, 1, 3, 20]))]
            # These turn the connection into something else, or close it
            batch = [c for c in batch if not c.lower().lstrip().startswith((b"observe", b"replicate", b"authorization"))] or [b"info"]
            recent.extend(batch)
            client.send(batch)
            for reply in client.receive():
                try:
                    codes[json.loads(reply, strict=False)["code"]] += 1
                except ValueError:
                    problems.append(f"not JSON: {reply[:200]}")
        elif draw < 0.96:
            other = socket.create_connection(("127.0.0.1", server.port), 5) if rng.random() < 0.4 else Client(server.port).socket
            frame = Client.frame([command() for _ in range(3)])
            recent.append(damaged(frame[:12]) + frame[12:])
            other.sendall(recent[-1])
            other.settimeout(0.02)
            try:
                other.recv(65536)
            except OSError:
                pass
            other.close()
        else:
            other = Client(server.port)
            recent.append(f"observe {rule()}{pick(['', ' on set', ' on del expire', ' on', f' from abc {pick(NUMBERS)}'])}".encode())
            other.send([recent[-1]])
            other.socket.settimeout(0.05)
            try:
                other.socket.recv(65536)
            except OSError:
                pass
            other.close()
    except OSError:  # `clients kill`, or a frame that the server refuses
        client = None
        time.sleep(0.05)

if server.process.poll() is not None:
    problems.append(f"the server died after {[c[:150] for c in recent]}")
elif (code := server.stop()) != 0:
    problems.append(f"exit code {code}")
if any(word in server.log() for word in ("runtime error", "Sanitizer", "terminate called")):
    problems.append(server.log()[-6000:])
print(f"fuzz: {codes.total()} commands, codes {dict(codes.most_common())}, {len(problems)} problems (--seed {args.seed})")
for problem in problems[:5]:
    print("   ", problem)
raise SystemExit(bool(problems))
