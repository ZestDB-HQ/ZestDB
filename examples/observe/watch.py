"""Print the changes of the matching keys as they happen, until Ctrl+C.

    python watch.py sw sensor:              # every change of the keys starting with sensor:
    python watch.py eq user:1 --on del      # only the deletions of one key
    python watch.py sw session: --on set expire
"""
import argparse
import os
import warnings

import zestdb

# For a local server without TLS
warnings.filterwarnings("ignore", category=zestdb.InsecureConnectionWarning)

parser = argparse.ArgumentParser()
parser.add_argument("match", choices=[m.value for m in zestdb.Match])
parser.add_argument("pattern")
parser.add_argument("--on", nargs="+", choices=[e.value for e in zestdb.EventType], help="set and del by default")
args = parser.parse_args()

with (
    zestdb.connect(os.environ.get("ZEST_HOST", "127.0.0.1"), port=int(os.environ.get("ZEST_PORT", "7321")),
                   username=os.environ.get("ZEST_USER", "bob"), password=os.environ.get("ZEST_PASSWORD", "bob")) as client,
    client.observe(args.match, args.pattern, on=args.on) as stream,
):
    try:
        for event in stream:
            if event.type is zestdb.EventType.SET:
                print(f"#{event.seq} {event.key} = {event.value!r}", flush=True)
            else:
                print(f"#{event.seq} {event.key} {'expired' if event.type is zestdb.EventType.EXPIRE else 'deleted'}", flush=True)
    except KeyboardInterrupt:
        pass
