<p align="center">
  <img src="images/zestdb.png" alt="ZestDB Logo" width="350"/>
</p>

# ZestDB

ZestDB is a fast, persistent key-value store written in C++20.

## Features

- **Key-value commands** on string keys and values: `get`, `set`, `del`, TTL (`setex`, `expire`, `ttl`), atomic `incr`, `setnx`, `cas`, `delif`, `getdel`, `getset` and `getex`, transactions on several keys (`multi`), queues (`take`), JSON fields (`jget`, `jset`, `jdel`, `jincr`) and indexes on them (`jfind`), and pattern commands (`getby`, `setby`, `delby`, `count`, `keys`) by exact key, prefix, suffix, substring or regex.
- **Change notifications**: `observe` pushes every write, deletion or expiry of the matching keys to a client, as it happens, and resumes after a disconnection.
- **Durable storage**: 32 shards, each with append-only segments, an in-memory index, an LRU cache and a write-ahead log. Values are zstd-compressed when that makes them smaller, every record and value carries a CRC-32 checksum, and a shard is compacted in the background once half of its data is dead.
- **Lua scripting**: functions called in one round trip or run on a schedule, and triggers that validate, transform or react to writes and expiries, in a sandbox with instruction and memory limits.
- **Network server**: asynchronous TCP with batched commands, optional TLS, per-user roles (`read`, `write`, `admin`, `replica`) and key prefixes, an audit log of the admin commands and an IP allow-list.
- **Replication**: asynchronous primary → replicas streaming, with catch-up after a disconnection, full sync from an archive, and TLS with certificate checks.
- **Operations**: hot-reloadable configuration, zip archives with restore, live per-shard statistics over HTTP, as JSON and as Prometheus metrics, health probes, and the lists of open connections and slow commands.

## Quick start

```bash
make            # builds bin/zestdb; CMake downloads the dependencies
./bin/zestdb    # starts the server (port 7321), the HTTP stats (port 1237) and a REPL
```

The binaries for Linux and Windows (x64) are on the [releases page](https://github.com/ZestDB-HQ/ZestDB/releases). On Linux, they need glibc 2.38 and OpenSSL 3 (Ubuntu 24.04, Debian 13 or later). Their `config.yaml` has no user account and accepts every address: add your users to it.

Or with Docker:

```bash
docker run -it -p 7321:7321 -p 1237:1237 -v zestdb-data:/data/db benahmedadam/zestdb:latest
```

The image's default configuration has no user account: mount your own `config.yaml` to accept TCP clients (see [Docker](docs/operations.md#docker)).

Then, in the REPL:

```
zestdb> s name "Bob"
{"affectedRows":1,"code":0,"response":""}
zestdb> g name
{"affectedRows":1,"code":0,"response":"Bob"}
zestdb> incr visits
{"affectedRows":1,"code":0,"response":"1"}
```

The `config.yaml` of the repository has a development account (`bob`/`bob`) and only accepts local connections. Replace the account before opening the server to other addresses.

## Clients

| Language | Package |
| --- | --- |
| Python | [zestdb-py](https://github.com/ZestDB-HQ/zestdb-py) |
| JavaScript / TypeScript | [zestdb-js](https://github.com/ZestDB-HQ/zestdb-js) |

Any other language can talk to the server through [the network protocol](docs/protocol.md).

## Performance

These results are from a laptop, with the Python client and the server side by side: the time the client takes is included.

| Workload | Result |
| --- | ---: |
| `set`, batches of 10,000 | ~310k ops/s |
| `get`, cold / hot keys | ~240k / ~320k ops/s |
| 16 concurrent clients, 80% GET | ~700k ops/s |

## Documentation

Also as a website with search: **<https://zestdb-hq.github.io/ZestDB/>**

| | |
| --- | --- |
| [Commands](docs/commands.md) | Every command and its options |
| [Configuration](docs/configuration.md) | `config.yaml`, users and roles, replication |
| [Network protocol](docs/protocol.md) | Framing, authentication, responses, replication and observe streams |
| [Lua scripting](docs/scripting.md) | Functions, triggers, API ([examples](examples/lua-scripts/)) |
| [Return codes](docs/return-codes.md) | Every response code |
| [Operations](docs/operations.md) | Docker, connections, archives, replication, slow commands, health checks, monitoring, audit log |
| [Architecture](docs/architecture.md) | How the storage engine works |
| [Building and testing](docs/building.md) | Dependencies, Windows build, tests, CI, releases, branches |
| [Benchmarks](docs/benchmarks.md) | Full results and how to run them |
| [Examples](examples/) | One for each feature: Lua and Python scripts, a FastAPI app, TLS, replication, Prometheus and Grafana, and a full shop with an admin panel |

## Contributing

Bug reports, ideas and pull requests are welcome: see [CONTRIBUTING.md](CONTRIBUTING.md).

## License

[MIT](LICENSE)
