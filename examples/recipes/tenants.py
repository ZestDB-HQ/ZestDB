"""Two applications on one server, each limited to its own keys, and what an admin sees of them.

Needs an admin user. It creates two users with a key prefix, then deletes them. The `user` commands rewrite the server's
config.yaml (its comments are lost): do not run it on a server you care about.
"""
import secrets
import time

import zestdb
from zestdb import Match, PermissionDeniedError

from connection import connect

if __name__ == "__main__":
    with connect() as root:
        names = [f"shop-{secrets.token_hex(3)}", f"blog-{secrets.token_hex(3)}"]
        passwords = {name: secrets.token_urlsafe(24) for name in names}
        for name in names:
            root.admin.user_add(name, passwords[name], key_prefix=f"{name}:")
        shop, blog = (connect(name, passwords[name]) for name in names)
        try:
            shop.set(f"{names[0]}:cart", 3)
            blog.set(f"{names[1]}:title", "Hello")
            print("the shop sees", shop.keys(Match.REGEX, ".*"))  # its keys only, whatever the pattern
            try:
                shop.get(f"{names[1]}:title")
            except PermissionDeniedError as error:
                print("refused:", error)

            print("\nconnections:")
            for client in root.admin.clients():
                print(f"  #{client.id} {client.user} from {client.ip}, {client.kind}, {client.age} s")
                if client.user == names[1]:
                    root.admin.clients_kill(client.id)  # the client connects again at its next command
            time.sleep(0.1)  # the kill closes the connection just after its reply: a command sent meanwhile would fail
            print("after the kill, the blog reads", blog.get(f"{names[1]}:title"))

            slow = sorted(root.admin.slowlog(), key=lambda s: -s.ms)[:5]
            print("\nslowest of the latest slow commands:" if slow else "\nno command reached the server's SlowLogThreshold")
            for command in slow:
                print(f"  {command.ms:.0f} ms  {command.user}  {command.command}")
        finally:
            shop.close()
            blog.close()
            for name in names:
                root.admin.user_del(name)
                root.delete_by(Match.PREFIX, f"{name}:")
        print("\nusers left:", ", ".join(user.name for user in root.admin.users()))
