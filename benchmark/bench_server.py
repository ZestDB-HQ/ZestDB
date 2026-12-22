#!/usr/bin/env python3

from collections.abc import Callable
from itertools import count

import zestdb
from zestdb import ConfigParam, Match, Role

from common import Action, ScenarioResult, base_parser, connect, measure, print_table, write_json

PREFIX = "bench_srv:"
SCRIPT = "bench_script"
SCRIPT_CODE = 'zest.register_function("bench_echo", function(text) return text end)'
BATCH = 1_000


def each(action: Callable[[zestdb.Client, int], object]) -> Action:
    """Passes 0, 1, 2... to the successive runs."""
    numbers = count()
    return lambda c: action(c, next(numbers))


def transaction(client: zestdb.Client) -> int:
    t = client.transaction()
    for i in range(BATCH):
        t.set(f"{PREFIX}{i}", "v")
    return len(t.execute())


def calls(client: zestdb.Client) -> int:
    pipe = client.pipeline()
    for i in range(BATCH):
        pipe.call("bench_echo", f"v_{i}")
    return len(pipe.execute())


def changes(client: zestdb.Client, stream: zestdb.Observer) -> int:
    """From the first write until the observer has received the last one."""
    pipe = client.pipeline()
    for i in range(BATCH):
        pipe.set(f"{PREFIX}{i}", "w")
    pipe.execute()
    return sum(1 for _ in zip(range(BATCH), stream))


def main() -> None:
    p = base_parser(__doc__)
    p.add_argument("--repeat", type=int, default=20, help="runs per scenario (default: 20)")
    args = p.parse_args()

    client = connect(args)
    admin = client.admin
    others = {c.id for c in admin.clients()}
    victims = [connect(args) for _ in range(args.repeat)]
    victim_ids = [c.id for c in admin.clients() if c.id not in others]
    interval = admin.get_config()["FlushInterval"]
    stream = client.observe(Match.PREFIX, PREFIX)

    # Run in this order: the users, the script and the connections are created, used, then removed
    scenarios: list[tuple[str, Action]] = [
        (f"multi, {BATCH:,} set", transaction),
        (f"observe, {BATCH:,} changes", lambda c: changes(c, stream)),
        ("info", lambda c: c.info()),
        ("help", lambda c: c.help()),
        ("gcfg", lambda c: c.admin.get_config()),
        ("scfg", lambda c: c.admin.set_config(ConfigParam.FLUSH_INTERVAL, interval)),
        ("reload", lambda c: c.admin.reload()),
        ("flush", lambda c: c.admin.flush()),
        ("clients", lambda c: c.admin.clients()),
        ("clients kill", each(lambda c, i: c.admin.clients_kill(victim_ids[i]))),
        ("slowlog", lambda c: c.admin.slowlog()),
        ("slowlog clear", lambda c: c.admin.slowlog_clear()),
        ("user add", each(lambda c, i: c.admin.user_add(f"bench_{i}", "secret", Role.READ))),
        ("user passwd", each(lambda c, i: c.admin.user_passwd(f"bench_{i}", "other"))),
        ("user role", each(lambda c, i: c.admin.user_role(f"bench_{i}", Role.WRITE))),
        ("user prefix", each(lambda c, i: c.admin.user_prefix(f"bench_{i}", PREFIX))),
        ("user ls", lambda c: c.admin.users()),
        ("user del", each(lambda c, i: c.admin.user_del(f"bench_{i}"))),
        ("script load", lambda c: c.admin.script_load(SCRIPT, SCRIPT_CODE)),
        ("script reload", lambda c: c.admin.script_reload(SCRIPT)),
        ("script ls", lambda c: c.admin.scripts()),
        (f"call, {BATCH:,} in a batch", calls),
    ]
    results: list[ScenarioResult] = []
    try:
        for name, action in scenarios:
            results.append(measure(client, name, action, args.repeat))
        results.append(measure(client, "script del", lambda c: c.admin.script_del(SCRIPT), 1))
    finally:
        # Nothing left if a scenario failed before `user del`: these users have a known password
        for user in admin.users():
            if user.name in {f"bench_{i}" for i in range(args.repeat)}:
                admin.user_del(user.name)

    stream.close()
    for victim in victims:
        victim.close()
    client.delete_by(Match.PREFIX, PREFIX)
    client.close()

    print_table(results)
    write_json(args.json, results)


if __name__ == "__main__":
    main()
