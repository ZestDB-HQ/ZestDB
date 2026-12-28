"""A local copy of some keys that follows the database: reading it costs no round trip.

Good for settings or feature flags, read often and changed rarely. Run it, then change `config:` keys from another client.
Keys that expire stay in the copy, since `observe` only sends the expiries on request: do not mirror keys with a TTL.
"""
import os
import threading
import time
import warnings

import zestdb
from zestdb import EventType, Match, Value

# For a local server without TLS
warnings.filterwarnings("ignore", category=zestdb.InsecureConnectionWarning)


class Mirror:
    """The keys starting with `prefix`, kept up to date by a background thread."""

    def __init__(self, client: zestdb.Client, prefix: str) -> None:
        self._client, self._prefix = client, prefix
        self._data: dict[str, Value] = {}
        self._loaded = threading.Event()
        threading.Thread(target=self._follow, daemon=True).start()

    def get(self, key: str, default: Value = None) -> Value:
        self._loaded.wait()
        return self._data.get(key, default)

    def _follow(self) -> None:
        while True:
            try:
                # Observe first, then read: a write made in between is seen twice instead of being missed
                with self._client.observe(Match.PREFIX, self._prefix) as stream:
                    self._data = self._client.get_by(Match.PREFIX, self._prefix)
                    self._loaded.set()
                    for event in stream:
                        if event.type is EventType.SET:
                            self._data[event.key] = event.value
                        else:
                            self._data.pop(event.key, None)
            except zestdb.ConnectionError:
                time.sleep(1)  # the changes made meanwhile are lost: start over with a full read


if __name__ == "__main__":
    with zestdb.connect(os.environ.get("ZEST_HOST", "127.0.0.1"), port=int(os.environ.get("ZEST_PORT", "7321")),
                        username=os.environ.get("ZEST_USER", "bob"), password=os.environ.get("ZEST_PASSWORD", "bob")) as client:
        config = Mirror(client, "config:")
        while name := input("setting (empty to quit)> "):
            print(config.get(f"config:{name}", "(not set)"))
