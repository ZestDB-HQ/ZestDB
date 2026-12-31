# Operations

## Running the server

```bash
make run            # or ./bin/zestdb
./bin/zestdb pop    # populate a million keys on startup (demo)
./bin/zestdb --version    # print the version and exit
```

The process also starts the HTTP monitoring server and an interactive REPL. Type `q` / `quit` to exit gracefully.

It logs the reason and stops at once, without losing anything, when:

- **Another ZestDB uses the same `DbPath`.** The server holds a lock on the file `LOCK` of that folder. The system releases it when the process ends, even after a crash, so there is no file to delete. On a network share without locks, the server only logs a warning.
- **A data file (`INDEX`, `WAL` or `.seg`) cannot be opened**: wrong permissions, too many open files or, on Windows, another program that holds it. Fix the cause, then start the server again.
- **Another program uses `DBPort`.** If it uses `WebPort`, the server only logs an error and runs without its HTTP server.
- **An `INDEX` or a `.seg` is missing or cut since a graceful stop**: the folder is an incomplete copy. Copy it again. If the file is lost, delete `shards/CLEAN` in `DbPath` to start without its keys; for a missing `INDEX`, delete the folder of its shard too. After a crash, only an `INDEX` that is missing while its shard still holds values stops the server, as the crash can explain the rest.

## Stopping

`q` in the REPL, `Ctrl+C` (`SIGINT`) and `SIGTERM` all stop the server gracefully:

1. The server stops accepting connections.
2. Idle sessions are closed at once.
3. A session processing a request finishes it, runs every command of the batch and sends the reply, then closes. Sessions still busy after 5 seconds are closed without their reply.
4. A `save` or an automatic archive in progress is abandoned: its unfinished file is deleted, and `save` gets code `504`.
5. Every shard is flushed to disk. The file `shards/CLEAN` then tells the next start that nothing may be missing.

A client that loses its connection without a reply cannot know whether its last request was applied. The writes of a request that ran are in the WAL either way, so retry it only if it is safe to apply twice.

After a crash, the server needs free disk space to replay the WAL. If the disk is full, it logs `the WAL cannot be replayed` or `a file of shards/flushing is damaged`, and does not start. The WAL is kept: free some space, then start it again.

If a WAL is damaged (a bad disk, for example), the server replays it up to the damage, then starts. The writes after it are not replayed, as they may depend on the lost one. The server logs an error and keeps a copy of the file in `<DbPath>/damaged/`, where the commands can be read with `strings`. It never deletes this copy.

If the disk fills up while the server runs, the writes cannot be confirmed: the server closes the connections that write. The others can still read. Once there is space again, clients can write without a restart.

### Open files

The server keeps one file open per segment, and one per connection. On Linux and macOS, it raises its limit at startup as far as the system allows it (the hard limit, `ulimit -Hn`). If that is still too low, the log shows `too many open files`: raise it with `LimitNOFILE` in a systemd unit or `--ulimit nofile` for Docker, or choose a larger `SegSize`.

### Moving to another system

A database folder (once the server is stopped) or an archive can go from Windows to Linux, or the other way. The versions before 1.0.1 opened it without an error but did not find most of its keys: they are still there, and 1.0.1 finds them.

If such a version also wrote to it after the move, the keys are split in two groups. The server keeps the larger one readable, and logs at startup how many keys `get`, `set` and `del` do not find. `keys` still lists them.

### Going back to an older version

Stop the server gracefully first, then check that the folder `shards/flushing/` of `DbPath` is gone. After a crash, it can hold confirmed writes, and the versions from before 24 December 2026 ignore it. If it is still there, start the current version again and stop it gracefully: it replays these writes.

On Windows, the versions before 1.0.1 do not find most keys of a database that 1.0.1 or later created.

## Connections

`clients` (admin role) lists the open connections, and `clients kill <id>` closes one:

```json
[{"age":3600,"id":1,"ip":"10.0.0.5","kind":"replica","port":51234,"user":"repl"},
 {"age":12,"id":42,"ip":"10.0.0.8","kind":"client","port":40022,"user":"bob"}]
```

- `age` is in seconds. `user` is `null` until the client logs in.
- `kind` is `client`, `observer` (the link of an `observe`) or `replica`.
- `clients kill` closes at once: a command already running finishes, but its reply may not be sent. Code `313` means that no open connection has this id.
- The client may connect again, and most libraries do so by themselves. To keep someone out, change the password or delete the user (`user passwd`, `user del`), which also closes their connections, or restrict the addresses with `NetworkValidation`.

## Docker

An image is published on Docker Hub as `benahmedadam/zestdb`: `latest`, `<version>` (such as `1.0.0`) and `sha-<commit>` for each release, on amd64 and arm64, then `dev` and `dev-sha-<commit>` for each merge into `dev` that changes the server, on amd64 only. To build it locally: `docker build -t zestdb .` The Docker Hub page is [`docker/README.md`](https://github.com/ZestDB-HQ/ZestDB/blob/main/docker/README.md): update it with the image. Docker Compose examples (an app, monitoring, replication, and a full stack with all three) are in [`examples/`](https://github.com/ZestDB-HQ/ZestDB/tree/main/examples).
```bash
docker run -it -p 7321:7321 -p 1237:1237 \
  -v zestdb-data:/data/db -v zestdb-archive:/data/archive \
  -v "$(pwd)/config.yaml:/data/config.yaml" \
  benahmedadam/zestdb:latest
```

- `-it` connects the interactive REPL; without it the server still runs, but nothing reads the commands typed in the terminal. Use `-dit` and `docker attach` to run it in the background and reach the REPL later (`Ctrl+P` `Ctrl+Q` detaches).
- `/data/db` and `/data/archive` are volumes: name them as above, otherwise Docker creates anonymous volumes that a new `docker run` does not reuse.
- The default configuration (`docker/config.yaml`) accepts every address and has **no user account**, so no client can connect over TCP until you mount your own `config.yaml` over `/data/config.yaml` with users. The REPL works without one.
- `docker stop` sends `SIGTERM`, which stops the server gracefully (see [stopping](#stopping)). Docker kills the container after 10 seconds: keep that default or raise it with `docker stop -t <seconds>`.

## Archives

- The data and the scripts (`shards/` and `scripts/` in `DbPath`) can be zipped into an archive stored in a separate `ArchiveStoragePath`, named after its creation time in UTC (`zestdb_archive_2026-11-15_10-00-00.123456789.zip`).
- Automatic archiving at a configurable `ArchiveCreationDelay` (in seconds), resuming from the most recent archive on restart. It can be disabled entirely with `AutoArchiveSaving`.
- Manual archiving on demand via the `save` command (admin role).
- Commands are blocked only while the last writes are flushed and the file sizes recorded: a first flush runs before that, without blocking them. The zip then reads the files of the database themselves, up to those sizes, through hard links in `<DbPath>/.snapshot`: nothing is copied, and the compactions go on. On Windows, and on a file system without hard links, the compactions wait for the end of the archive.
- At startup, the server deletes what a crash during an archive or a restore left in `ArchiveStoragePath` and `DbPath`. Two servers must not share the same `ArchiveStoragePath`.
- An archive needs free space in `ArchiveStoragePath`: 1.1 times the size of the database, for the zip and the writes made meanwhile. The files that a compaction replaces during an archive are only deleted at its end. With less, `save` changes nothing and returns code `504`, and the log gives both sizes.
- `ArchiveRetention` keeps the N most recent archives and deletes the older ones, once the new one is on disk.
- `lsaves` (admin role) lists the available archives, oldest first.
- `restore <archive.zip>` (admin role) replaces the database with an archive of `ArchiveStoragePath`.
  - The archive is extracted first while the database keeps serving; commands are then blocked only while the shards are closed, swapped and reopened.
  - If anything fails, the previous data is kept. If the server stops in the middle, the next start goes back to it. The restored files are on disk before the previous ones are deleted, so a power cut leaves one of the two, whole.
  - The archive's WAL is not replayed (archives are taken right after a flush, so it is empty).
  - Only the data is restored: the scripts currently loaded are kept.

## Replication

To add a replica (see [configuration](configuration.md#replication)):

1. On the primary, add a user with the `replica` role, then `reload` (or `user add`). Widening `allowedReplicas` needs a restart.
2. On the new instance, set the `replication` block with `role: replica`, then start it. Its first link is a full sync: the primary archives its database and sends it, so allow for the time and disk space of a `save`.

Then:

- `info` shows the state of each side, and `/metrics` shows `zestdb_replication_next_seq`, `zestdb_replicas` and `zestdb_replication_connected`. A replica's lag is its primary's `zestdb_replication_next_seq` minus its own.
- A replica that loses its primary keeps serving reads and retries every 1 to 30 seconds. It resumes the stream if the primary still holds the writes it missed. Otherwise, or if the primary restarted, it gets a full sync.
- A `restore` on the primary closes every replication link: each replica then gets a full sync. The `observe` connections are closed too, on both sides.
- There is no automatic failover. To promote a replica, stop the primary, set `role: primary` on the replica (or remove its `replication` block), restart it, and point the other replicas and the clients to it. The other replicas then get a full sync.
- Writes acknowledged by the primary but not yet sent are lost if the primary is lost: replication is asynchronous.

## Database summary

`info` (or `stats`, read role) returns the number of keys, the size of the database on disk, the cache hit ratio and the most recent archive as JSON (see [commands](commands.md)).

## Slow commands

`slowlog` (admin role) lists the latest 128 commands that took at least `SlowLogThreshold` milliseconds (100 by default), the newest first:

```json
[{"time":"2026-12-21T09:20:11.904Z","user":"bob","ip":"10.0.0.9","command":"getby re .*[0-9]+","code":0,"ms":412.7}]
```

- `ms` is the time spent running the command, waits for other commands included. The network is not counted, nor the disk sync that ends a batch.
- `time` is when it ended. The passwords, `user` and `ip` follow the rules of the [audit log](#audit-log). Values are shown, up to 500 characters per command.
- The list is in memory only: a restart or `slowlog clear` empties it.
- To change the threshold, edit `config.yaml`, then `reload`. `0` turns the slow log off.
- What often shows up: patterns over many keys (`getby`, `keys`, and `re` above all), `save` and `restore`, and Lua functions that loop over keys.

## Health checks

The HTTP server (`WebPort`) has two probes, which answer a small JSON object:

| Path | `200` | `503` |
| --- | --- | --- |
| `/health` | The server runs. | It is stopping. |
| `/ready` | It also is a primary, or a replica linked to its primary. | A replica that lost its primary: it still answers, but its data gets old. |

```json
{"connected":false,"role":"replica","status":"unavailable"}
```

- Use `/health` to decide on a restart: restarting a replica does not bring its primary back. Use `/ready` to decide whether to send it reads.
- Nothing answers while the server starts (WAL replay included).
- The probes follow `NetworkValidation`, like the whole HTTP server: the address that sends them must be allowed, or they get `403`.

Kubernetes:

```yaml
startupProbe:                 # gives the WAL replay up to 5 minutes
  httpGet: { path: /health, port: 1237 }
  periodSeconds: 5
  failureThreshold: 60
livenessProbe:
  httpGet: { path: /health, port: 1237 }
readinessProbe:
  httpGet: { path: /ready, port: 1237 }
```

Docker Compose (the image has no `curl`):

```yaml
healthcheck:
  test: ["CMD", "bash", "-c", "exec 3<>/dev/tcp/127.0.0.1/1237; printf 'GET /health HTTP/1.0\\r\\n\\r\\n' >&3; head -1 <&3 | grep -q 200"]
  start_period: 60s
```

With `useSSL`, set `scheme: HTTPS` in Kubernetes; the Compose line only works without TLS.

## HTTP monitoring

- A separate HTTP server (`WebPort`, default `1237`) exposes live per-shard performance statistics under `/`, as JSON: `{"stats": {"shard0": {...}, "shard1": {...}, ...}}`. It uses TLS when `useSSL` is set and the `NetworkValidation` allow-list.
- Statistics include request counts, cache misses, average latency and cache-miss percentage for each operation type (`get`, `set`, `del`, `getby`, `setby`, `delby`, `exists`, `count`, `keys`) plus an aggregate total.
  - Only `get` records cache misses, and a key that does not exist counts as one. `getby` never does, even when it reads the disk.
  - `getby`, `setby`, `delby`, `count` and `keys` are counted once per shard, the others on the key's shard only. With `lim`, `setby` and `delby` count as one `set` or `del` per key.
- The counters are per-shard, lock-free atomics, and can be used to observe hot spots or cache efficiency.

## Prometheus metrics

The same HTTP server serves every statistic at `/metrics`, in the Prometheus text format (same TLS and allow-list as `/`). It asks for no password: every address that `NetworkValidation` accepts can read them, including the names of the users with a rate limit. Grafana reads them through Prometheus, added as a data source.

| Metric | Type | Labels | Meaning |
| --- | --- | --- | --- |
| `zestdb_requests_total` | counter | `shard`, `op` | Requests handled (`nbRequests` of `/`). |
| `zestdb_cache_misses_total` | counter | `shard`, `op` | `get` whose value was not in the cache, missing keys included (`nbCacheMisses`). |
| `zestdb_request_duration_seconds` | histogram | `shard`, `op`, `le` | Request latency, with buckets from 0.1 ms to 1 s. |
| `zestdb_request_latency_avg_seconds` | gauge | `shard`, `op` | Mean latency since startup (`avgLatencyMs`, in seconds). |
| `zestdb_cache_miss_ratio` | gauge | `shard`, `op` | Share of cache misses since startup (`avgCacheMissPercent`, from 0 to 1). |
| `zestdb_keys` | gauge | `shard` | Keys stored; expired keys count until the next compaction. |
| `zestdb_live_bytes` | gauge | `shard` | Bytes of segment data the live keys point to. |
| `zestdb_stored_bytes` | gauge | `shard` | Bytes written to the segments, live or dead. |
| `zestdb_index_bytes` | gauge | `shard` | Memory taken by the keys, limited by [`IndexMemory`](configuration.md#memory). |
| `zestdb_cache_entries` | gauge | `shard` | Keys in the LRU cache. |
| `zestdb_cache_capacity` | gauge | `shard` | Maximum number of keys in the LRU cache (`CacheSize`); it holds fewer when `CacheMemory` is reached first. |
| `zestdb_compactions_total` | counter | `shard` | Compactions run since startup. |
| `zestdb_rate_limited_total` | counter | `user` | Commands refused by the user's rate or bandwidth limit (users with a limit only). |
| `zestdb_connections` | gauge | | Open TCP client connections. |
| `zestdb_replication_next_seq` | gauge | | On a primary, the sequence number of its next write. On a replica, the next one it expects. A replica's lag is its primary's value minus its own. |
| `zestdb_replicas` | gauge | | Primary only: the replicas streaming from it. |
| `zestdb_replication_connected` | gauge | | Replica only: `1` while its link to the primary is up. |

`op` is one of `get`, `set`, `del`, `getby`, `setby`, `delby`, `exists`, `count`, `keys`. The `total` of `/` has no series of its own: sum over the labels instead. The counters restart from zero with the server, which `rate()` handles.

Scrape configuration:
```yaml
scrape_configs:
  - job_name: zestdb
    static_configs:
      - targets: ["zestdb-host:1237"]
    # scheme: https   # with useSSL
```

Some queries:
```promql
sum by (op) (rate(zestdb_requests_total[1m]))                                            # operations per second
histogram_quantile(0.99, sum by (le, op) (rate(zestdb_request_duration_seconds_bucket[5m])))  # p99 latency
sum(rate(zestdb_cache_misses_total[5m])) / sum(rate(zestdb_requests_total{op="get"}[5m]))     # cache miss ratio of get
1 - sum(zestdb_live_bytes) / sum(zestdb_stored_bytes)                                    # share of dead data
```

## Audit log

Set `AuditLogPath` in `config.yaml` to record every admin command, one JSON object per line:

```json
{"time":"2026-12-21T09:14:03.512Z","user":"root","ip":"10.0.0.8","command":"user passwd bob \"***\"","code":0}
{"time":"2026-12-21T09:15:40.087Z","user":"bob","ip":"10.0.0.9","command":"flush","code":301}
```

- The admin commands are those of the [`admin` role](configuration.md#users-and-roles). The refused (`301`) and the failed ones are there too, with their [code](return-codes.md).
- `time` is in UTC. `ip` is `null` for the server's console, whose user is `ZestLocalAdmin`. Behind a proxy, it is the proxy's address.
- Passwords are replaced by `***`, and the code of a `script load` is left out. A command longer than 500 characters is cut.
- The server never deletes nor empties the file. It opens it for each line, so you can move it or use `logrotate` without a restart.
- The server refuses to start if it cannot write the file. If a write fails later, the command still runs and the error goes to the server's log.
- Changing the path needs a restart.
- Failed logins are not commands, so they are not there.

## Logging

- Multi-level logging (`INFO`, `DEBUG`, `WARNING`, `ERROR`, `CRITICAL`) with timestamps, on the standard output. The lines are colored in a terminal only, and each one is written at once. Control characters in messages are escaped.
- Debug level can be enabled/disabled at runtime through the configuration (`isDebug`).
- Scripts write to the same log with `print` and `zest.log` (see [scripting](scripting.md#api)).
