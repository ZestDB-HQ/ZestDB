# ZestDB

ZestDB is a sharded key-value store written in C++20. Each of its 32 shards has its own write-ahead log, append-only data segments, in-memory index and LRU cache, and the server answers over a length-prefixed TCP protocol (optionally TLS).

- `get` / `set` / `del`, plus `setex`, `expire`, `ttl` and `persist` for keys that expire
- Atomic `incr` / `decr`, `setnx`, `cas`, `delif`, `getdel`, `getset` and `getex`, transactions on several keys with `multi`, queues with `take`, `jget` / `jset` / `jdel` / `jincr` on the fields of a JSON value, and `jfind` to search by one of them
- Pattern commands: `getby`, `setby`, `delby`, `count` and `keys` by exact key, prefix, suffix, substring or regex, with `lim`; `keys` and `getby` also read a range (`between`), the last keys first (`rev`), or page by page (`after`)
- Change notifications: `observe` pushes every write, deletion or expiry of the matching keys to a client
- Lua scripting: functions called in one round trip, and triggers that validate, transform or react to writes, in a sandbox
- Replication: a primary streams its writes to replicas, which catch up after a disconnection or get a full sync
- Users with `read`, `write`, `admin` or `replica` roles, that can be limited to a key prefix, audit log of the admin commands, auth lockout, idle and auth timeouts
- Zip archives with retention, and `restore`
- HTTP stats server, with Prometheus metrics and health probes, and the lists of open connections and slow commands

Source and full documentation: https://github.com/ZestDB-HQ/ZestDB

## Quick start

```bash
docker run -dit --name zestdb \
  -p 7321:7321 -p 1237:1237 \
  -v zestdb-data:/data/db \
  -v zestdb-archive:/data/archive \
  -v "$(pwd)/config.yaml:/data/config.yaml" \
  benahmedadam/zestdb:latest
```

| Port | Use |
| --- | --- |
| `7321` | Database (TCP, length-prefixed frames) |
| `1237` | HTTP stats: JSON at `/`, Prometheus metrics at `/metrics`, probes at `/health` and `/ready` |

| Path | Content |
| --- | --- |
| `/data/db` | Database files and Lua scripts (volume) |
| `/data/archive` | Zip archives (volume) |
| `/data/config.yaml` | Configuration |

- **Use named volumes** (`-v name:/data/db`): without them Docker creates anonymous volumes that a new `docker run` does not reuse.
- **One container per `/data/db` volume**: a second one stops at once with `another ZestDB is using /data/db`.
- **The container runs a REPL**:
  - `docker attach zestdb` gives you a `zestdb>` prompt with admin rights, and `Ctrl+P` `Ctrl+Q` detaches.
  - This needs `-it` (here `-dit`); without it the server runs but nothing reads the terminal.
- **The server runs as user `zest` (uid 10001)**: files you mount must be readable by it, and `config.yaml` writable too for `scfg` and the `user` commands.

```
zestdb> s name "Bob"
{"affectedRows":1,"code":0,"response":""}
zestdb> g name
{"affectedRows":1,"code":0,"response":"Bob"}
```

## Configuration and users

The image ships **with no user account**, so no TCP client can authenticate until you mount your own `config.yaml` over `/data/config.yaml`. Start from [the image's default one](https://github.com/ZestDB-HQ/ZestDB/blob/main/docker/config.yaml) and add your users:

```yaml
users:
  - user: alice
    role: admin   # read, write, admin or replica
    tokenHash: <sha256 of sha256("alice" + password)>
```

Compute the hash with:

```bash
printf %s "$(printf %s "<user><password>" | sha256sum | cut -d' ' -f1)" | sha256sum | cut -d' ' -f1
```

At startup, the server replaces it by [a hash that is slow to attack](https://github.com/ZestDB-HQ/ZestDB/blob/main/docs/configuration.md#password-hashes). If it cannot write the file, it logs a warning and the users can still log in.

Clients then authenticate with `Authorization: alice.<sha256("alice" + password)>`. See [the protocol](https://github.com/ZestDB-HQ/ZestDB/blob/main/docs/protocol.md), and the official clients: [zestdb-py](https://github.com/ZestDB-HQ/zestdb-py) for Python and [zestdb-js](https://github.com/ZestDB-HQ/zestdb-js) for JavaScript.

Three settings of the image's default configuration to know:

| Setting | Value | Why |
| --- | --- | --- |
| `NetworkValidation` | `'.*'` | In the container every client comes from the Docker network. Limit access with the ports you publish, or set `useSSL: true` with your certificate and key before exposing the server. |
| `fsyncOnWrite` | `false` | Faster writes. Set it to `true` if every write must reach the disk before it is acknowledged. |
| `AutoArchiveSaving` | `false` | No automatic archive. Use `save`, or set it to `true` for an archive every `ArchiveCreationDelay` seconds. |

All the settings are described in [the configuration page](https://github.com/ZestDB-HQ/ZestDB/blob/main/docs/configuration.md).

## Lua scripts

Scripts live in `/data/db/scripts/<name>.lua` and are loaded at startup. Two ways to add one:

- **Send it** with `script load <name> "<code>"` from an admin client or the REPL. It is written to the volume, so it survives restarts.
- **Mount a folder of scripts**, kept with your code, then run `script reload` to load them:
  ```bash
  -v "$(pwd)/scripts:/data/db/scripts:ro"
  ```
  The folder is read-only, so `script load` and `script del` then fail with code `502`.

See [the scripting guide](https://github.com/ZestDB-HQ/ZestDB/blob/main/docs/scripting.md) and [ready-to-use examples](https://github.com/ZestDB-HQ/ZestDB/tree/main/examples/lua-scripts).

## Replication

A container is a primary by default. To run a replica, give it a config whose `replication` block names its primary, and a user of the primary with the `replica` role:

```yaml
replication:
  role: replica
  primary: zestdb-primary:7321   # host:port of the primary's DBPort
  user: repl
  password: <repl's password>
```

The replica gets a full sync on its first link, then streams the primary's writes, and refuses its own clients' writes with code `312`. `info` and `/metrics` show the state of the link. See [operations](https://github.com/ZestDB-HQ/ZestDB/blob/main/docs/operations.md#replication) and the [Docker Compose example with two replicas](https://github.com/ZestDB-HQ/ZestDB/tree/main/examples/replication).

## Archives

`save` writes a zip of the data and the scripts of `/data/db` to `/data/archive`, and `lsaves` lists them. `restore <archive.zip>` replaces the data with one of them; the scripts loaded at that moment are kept. See [operations](https://github.com/ZestDB-HQ/ZestDB/blob/main/docs/operations.md#archives).

## Stopping

`docker stop zestdb` sends `SIGTERM`. ZestDB stops accepting connections, lets each session finish its current request and send the reply (up to 5 seconds), then flushes every shard before exiting. An archive in progress is abandoned. Docker kills the container after 10 seconds, which leaves time for both steps.

## Tags

- `latest`: the last release (branch `main`).
- `<version>`, such as `1.0.0`: a given release. Each merge into `main` that changes the server publishes the next one.
- `sha-<commit>`: a given commit of `main` (7 characters).
- `dev`: the development version (branch `dev`), for testing what comes next.
- `dev-sha-<commit>`: a given commit of `dev`.

The releases are for amd64 and arm64 (Apple silicon, Raspberry Pi, ARM servers), and the `dev` tags for amd64 only. Each tag is published when a pull request is merged, once its tests passed on Linux and Windows. `docker run --rm benahmedadam/zestdb --version` prints the version of an image.

Docker Compose examples (an app, TLS, Prometheus and Grafana, replication, and most of them together) are in [`examples/`](https://github.com/ZestDB-HQ/ZestDB/tree/main/examples).
