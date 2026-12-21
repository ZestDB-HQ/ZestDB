"""One JSON value, read and changed one field at a time: the rest is neither sent nor overwritten."""
import threading

from connection import connect

KEY = "profile:ada"


def fill(field: str) -> None:
    with connect() as client:
        for n in range(1, 51):
            client.jset(KEY, f"/{field}", n)


if __name__ == "__main__":
    with connect() as client:
        client.set(KEY, {"name": "Ada", "address": {"city": "London"}, "tags": ["admin"]})

        print(client.jget(KEY, "/address/city"))           # London
        client.jset(KEY, "/address/city", "Paris")         # replaces a field
        client.jset(KEY, "/address/zip code", "75001")     # adds one: a str stays a str
        client.jset(KEY, "/tags/-", "ops")                 # appends to an array
        client.jdel(KEY, "/tags/0")
        print(client.jget(KEY, "/phone", "no phone"))
        print(client.jset(KEY, "/work/city", "Rome"))      # False: `work` does not exist, only the last part is created

        # Two clients on different fields: with get + set, each would erase the other's changes
        writers = [threading.Thread(target=fill, args=(field,)) for field in ("visits", "likes")]
        for writer in writers:
            writer.start()
        for writer in writers:
            writer.join()
        print(client.get(KEY))
