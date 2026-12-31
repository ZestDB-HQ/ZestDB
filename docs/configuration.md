# Configuration

Configuration is provided through `config.yaml` in the working directory. The file must exist, but all its fields are optional and fall back to the defaults below.

- `reload` / `r` reloads the file without restarting. The paths, ports, `useSSL` and the connection limits cannot change that way (code `402`): edit them and restart.
- `scfg <param> <value>` changes most parameters at runtime and writes them back to `config.yaml` (see [`scfg` parameters](commands.md#scfg-parameters)).
- `gcfg` returns the active configuration as JSON, without the users, the rate limits and the `replication` block.

## Settings

| Key | Default | Description |
| --- | --- | --- |
| `DbPath` | current dir | Folder containing the database files. |
| `SegSize` | 67108864 | Maximum size of a data segment (bytes), 64 MB by default. The server keeps every segment open: with small ones, a large database can reach the system's limit of [open files](operations.md#open-files). |
| `MaxKeySize` | 64 | Maximum key length, from 1 to 256. |
| `MaxValueSize` | 10000 | Maximum value length. |
| `CacheSize` | 1000 | Maximum number of values in the LRU cache of each shard; `0` turns the cache off. |
| `CacheMemory` | 256MB | Approximate maximum memory of the cache, shared equally between the 32 shards: a byte count, or a number with a `KB`, `MB` or `GB` suffix. The first of the two limits reached applies. A value larger than its shard's share (8 MB by default) is not cached. |
| `IndexMemory` | 0 | Approximate maximum memory of the keys, written like `CacheMemory`; `0` sets no limit. Past it, new keys are refused (see [memory](#memory)). |
| `CompactingInterval` | 3600 | Maximum seconds between two compactions of a shard. A shard is compacted earlier, as soon as half of its stored data is dead (overwritten or deleted); the interval bounds how long expired keys stay on disk. |
| `FlushInterval` | 120 | Seconds between disk syncs. |
| `DBPort` | 7321 | TCP data server port. Both servers listen on IPv6 and IPv4, or on IPv4 only where IPv6 is disabled (some containers). |
| `WebPort` | 1237 | HTTP monitoring server port. |
| `NetworkValidation` | ".*" | Regex for allowed client IP addresses, TCP and HTTP stats (empty also allows all). The HTTP server asks for no password: this list is its only protection. IPv4 clients are matched by their IPv4 address (`10.0.0.1`), IPv6 clients by their address as Asio prints it (`::1`, `fe80::1`). The provided `config.yaml` sets `^127\.0\.0\.1$` (local IPv4 only; `^(127\.0\.0\.1\|::1)$` also allows local IPv6). |
| `isDebug` | false | Enable debug logging. |
| `jsonOnly` | false | Accept only JSON values. |
| `readOnly` | false | Block write operations. |
| `fsyncOnWrite` | true | Force fsync on every write, before it is acknowledged. Reads do not wait for it: they can show a write that is not on disk yet. |
| `useSSL` | false | Enable TLS on the servers. |
| `SSLCertPath` | "" | Path to the TLS certificate (PEM). |
| `SSLKeyPath` | "" | Path to the TLS private key (PEM). |
| `AuditLogPath` | "" | File that records the admin commands (see [audit log](operations.md#audit-log)); no audit log when empty. |
| `SlowLogThreshold` | 100 | Commands that take at least this many milliseconds are kept in the [slow log](operations.md#slow-commands); `0` turns it off. |
| `ArchiveStoragePath` | ./archive/ | Folder where zip archives are written. |
| `ArchiveCreationDelay` | 3600 | Seconds between automatic archives. |
| `AutoArchiveSaving` | true | Enable automatic archiving. |
| `ArchiveRetention` | 10 | Number of archives kept, the oldest are deleted (`0` keeps all). |
| `MaxConnections` | 1024 | Maximum number of simultaneous client connections. |
| `AuthTimeout` | 10 | Seconds a client has to finish the TLS handshake and authenticate. |
| `IdleTimeout` | 300 | Seconds of inactivity before an authenticated connection is closed. One that is still sending a request or receiving a reply, even slowly, is not inactive. |
| `JsonIndexes` | empty | List of `{prefix, pointer}` entries: the JSON fields that `jfind` can search (see [JSON indexes](#json-indexes)). |
| `rateLimit` | unlimited | Commands per second allowed to each user that sets no limit of its own (see [rate limits](#rate-limits)). |
| `burst` | `rateLimit` | Commands each such user may send at once. |
| `bandwidthLimit` | unlimited | Request bytes per second allowed to each such user. |
| `users` | empty | List of `{user, role, tokenHash}` entries (see below). |
| `replication` | primary | Whether this instance is a primary or a replica, and how it replicates (see [replication](#replication)). |

The server refuses to start when:

- `MaxKeySize` or `MaxValueSize` is `0`, or `MaxValueSize` is not smaller than `SegSize`.
- An interval, a timeout or `MaxConnections` is `0`.
- `DBPort` equals `WebPort`, or one of them is not between 1 and 65535.
- `useSSL` is set without `SSLCertPath` and `SSLKeyPath`.
- `NetworkValidation` or `allowedReplicas` is not a valid regex.
- A role is unknown, or a [`keyPrefix`](#limiting-a-user-to-a-key-prefix) is empty, holds a space or belongs to an `admin` or a `replica`.
- A rate limit, `CacheMemory` or `historySize` is not positive (`burst` must be at least 1).
- An entry of `JsonIndexes` has no prefix, a prefix with a space, or a pointer that is empty or not valid.
- A replica has no `primary`, `user` or `password`.
- Another ZestDB uses `DbPath`, or a data file cannot be opened, is missing or is cut (see [running the server](operations.md#running-the-server)).

A `MaxKeySize` above 256 is lowered to 256. An unknown setting, such as a misspelled name, is ignored with a warning in the log.

The provided `config.yaml` contains a development account (`bob`/`bob`, admin) and only accepts local connections: replace the account before widening `NetworkValidation`.

## Memory

Every key stays in memory, whatever the size of its value: about 25 bytes for a short key like `user:123456`, more for a long one. Without a limit, the system may kill the server once there are too many keys.

`IndexMemory` limits this memory. Each of the 32 shards gets an equal part of it, and once a shard has used its own:

- A write that would add a key is refused with the code `506`. Near the limit, some new keys still fit in the pages already allocated.
- Writes to existing keys, `incr` and `setby` included, and deletes keep working.
- The room of the deleted keys is used again at once. That of expired keys comes back when a write needs it, a few seconds after they expire.
- Nothing already stored is lost: a restart, a `restore` and the writes a replica receives ignore the limit.

The server also needs `CacheMemory`, about 20 MB of its own and, once a replica or an `observe` has connected, the last `historySize` writes with their values, up to 256 MB, until none has been connected for an hour. An `observe … on expire` adds about 200 bytes per key that has a TTL. An `expire` [trigger](scripting.md#expiries) takes both for as long as it is loaded. Keep the total under the memory of the machine or the container. The metric `zestdb_index_bytes` shows how much the keys take.

## JSON indexes

An entry of `JsonIndexes` lets [`jfind`](commands.md#finding-keys-by-a-json-field) find the keys that start with `prefix` by the value at `pointer`, a [JSON Pointer](commands.md#json-fields), in their JSON:

```yaml
JsonIndexes:
  - { prefix: "user:", pointer: /address/city }
  - { prefix: "user:", pointer: /age }
```

- `reload` applies a change. The commands wait while it builds a new index, which reads every value of the prefix. A start and a `restore` build them all again.
- An index stays in memory, about 120 bytes per key that has the field (more for a key longer than 15 characters), on top of `IndexMemory`. Each write of the prefix reads its JSON once more per entry.
- The entries are not replicated: a replica that must answer `jfind` needs them in its own `config.yaml`.

## Users and roles

Each entry of `users` has a `user`, a `role` and a `tokenHash`:

| Role | Allowed commands |
| --- | --- |
| `read` | `get`, `getby`, `ttl`, `exists`, `check`, `jget`, `count`, `keys`, `observe`, `info`, `help` |
| `write` (the default) | `read` + `set`, `del`, `setby`, `delby`, `setex`, `setexat`, `expire`, `expireat`, `persist`, `incr`, `decr`, `setnx`, `cas`, `delif`, `getdel`, `getset`, `jset`, `jdel`, `multi`, `call` |
| `admin` | `write` + `flush`, `reload`, `scfg`, `gcfg`, `save`, `restore`, `lsaves`, `script`, `user`, `clients`, `slowlog` |
| `replica` | None: only the `replicate` handshake of a replica (see [replication](#replication)) |

Roles are checked on every command, so a `reload` that removes a user or changes its role applies to open sessions.

### Limiting a user to a key prefix

`keyPrefix` limits a `read` or `write` user to the keys that start with it, so that several applications can share one server:

```yaml
users:
  - user: app1
    role: write
    keyPrefix: "app1:"
    tokenHash: ...
```

- A command on any other key gets code `301`, whether the key exists or not. Keys keep their full name: this user writes `app1:cart`, not `cart`.
- `getby`, `setby`, `delby`, `count`, `keys` and `observe` only see the keys of the prefix, whatever the pattern. One `multi` command on another key refuses the whole transaction.
- `info` is refused (code `301`): it describes the whole server.
- **Scripts:** a function run with `call` keeps the limit of its caller, so `zest.get` on another key raises an error. The triggers have no limit: they are the rules of the database, and an audit trigger can write its own keys. Do not let a trigger copy other users' data under the prefix.
- **End the prefix with a separator**, as in `app1:`. With `app1`, the user would also reach `app10:...`.
- **What stays shared:** memory, disk, CPU and the settings. Give each user a [rate limit](#rate-limits) if one must not slow the others down. The HTTP port (`WebPort`) has no login and shows the statistics of the whole server: do not open it to these users.
- To set it without editing the file: `user prefix app1 app1:`, or `user add app1 "<password>" write app1:` for a new user. `user prefix app1` alone lifts the limit. A change closes the user's connections, as does a `reload` that changes it. `user ls` shows it.
- The `admin` and `replica` roles cannot have one: the server refuses to start, and the `user` commands answer `308`.

### Password hashes

`tokenHash` is a hash of the password: a leaked `config.yaml` does not grant access. The [`user` commands](#managing-users-at-runtime) write it. To write it yourself, use `sha256(token)`, where the token is `sha256(user+password)` (the value the client sends, see [authentication](protocol.md#authentication)):
```bash
printf %s "$(printf %s "<user><password>" | sha256sum | cut -d' ' -f1)" | sha256sum | cut -d' ' -f1
```

- **At startup, the server replaces it by a salted scrypt hash**, `scrypt-<salt>-<hash>`, and leaves the rest of the file as it is. Each guess on a leaked file then takes about 0.2 s of computing, instead of less than a microsecond. So does the first login of each user after a start, but not the next ones.
- **Older versions of ZestDB cannot read this form.** Keep a copy of `config.yaml` before the update if you may go back to one.
- **If the server cannot write the file** (a read-only mount), the users can still log in, and a warning is logged at each start. This gives a scrypt hash to put in the file yourself:

```bash
python3 -c '
import hashlib, os, sys
sha = lambda text: hashlib.sha256(text.encode()).hexdigest()
salt = os.urandom(16).hex()
key = hashlib.scrypt(sha(sha(sys.argv[1] + sys.argv[2])).encode(), salt=salt.encode(), n=16384, r=8, p=5, dklen=32)
print(f"scrypt-{salt}-{key.hex()}")' "<user>" "<password>"
```

A plaintext `password` field is still accepted but deprecated.

## Managing users at runtime

The `user` commands (admin role) change the users without a restart, and write them to `config.yaml`:

```
user add carol "s3cret" read      # role: read, write (default), admin or replica, then an optional key prefix
user passwd carol "n3w-s3cret"
user role carol write
user prefix carol shop:           # only the keys that start with shop: (without a prefix: every key)
user del carol
user ls                           # [{"role":"write","user":"carol"}, ...]
```

- The password is sent in clear, as a quoted value, and only its hash is kept: enable `useSSL` outside a trusted network. These commands are not written to the WAL.
- A name has 1 to 64 printable ASCII characters, without `.` (it ends the name in the `Authorization` line), spaces, quotes or backslashes.
- `user del`, `user passwd` and `user prefix` close the user's open connections: an idle one at once; a busy one finishes its current command, answers `302` (`SessionRevoked`) to the rest of its batch, then closes. `user role` closes nothing, as the new role applies from the next command, except when it takes the `replica` role away. A `reload` that removes a user, changes its `tokenHash` or takes its `replica` role away closes its connections the same way.
- The last admin cannot be deleted or lose the role (code `309`): the REPL stays admin, but remote administration would be lost.
- `config.yaml` is rewritten through a temporary file and a rename, and keeps its permissions and its owner. If the file is mounted alone in a container, it cannot be renamed, so it is written in place. Each entry keeps its other fields (its rate limits and `keyPrefix`), a `password` field is replaced by the `tokenHash`, and new users are added at the end. Comments in the file are not kept.
- A new user has no limit of its own: the top-level rate limits apply, and it reaches every key unless `user add` gives it a [prefix](#limiting-a-user-to-a-key-prefix).

## Replication

One primary streams its writes to any number of replicas, asynchronously: a client gets its reply once the write is done on the primary, without waiting for the replicas. A replica serves reads and refuses every write from its own clients (code `312`).

On the primary, the defaults need no `replication` block. Give each replica a user with the `replica` role:

```yaml
users:
  - user: repl
    role: replica
    tokenHash: ...

replication:
  allowedReplicas: '^10\.0\.0\.[0-9]+$'   # addresses allowed to replicate (default: any)
  historySize: 100000                     # writes kept for replicas that reconnect (default: 100000)
```

On each replica:

```yaml
replication:
  role: replica
  primary: 10.0.0.1:7321      # host:port of the primary's DBPort ([v6]:port for an IPv6 address)
  user: repl                  # a user of the primary with the replica role
  password: secret
  primaryCA: /etc/zestdb/ca.pem   # with useSSL: the CA that signed the primary's certificate
```

| Key | Default | Description |
| --- | --- | --- |
| `role` | primary | `primary` or `replica`. |
| `primary` | | Replica only, required: the primary's address and `DBPort`. |
| `user` / `password` | | Replica only, required: the primary's user it logs in as. |
| `primaryCA` | "" | Replica only: with `useSSL`, the primary's certificate is checked against this CA file, host name included. Unset, the certificate is not checked, and a warning is logged. |
| `allowedReplicas` | ".*" | Primary only: a regex the replicas' IP addresses must match (code `310` otherwise). |
| `historySize` | 100000 | How many writes are kept in memory, up to 256 MB of them, for the replicas that reconnect (a replica further behind gets a full sync) and for [`observe`](commands.md#observing-keys), on a replica too. An observer that reconnects can [resume](commands.md#resuming-after-a-disconnection) within them. |

- The block is read at startup only: a `reload` that changes it fails with code `402`.
- The link uses TLS when `useSSL` is set, on both sides.
- Expiry dates are replicated as absolute dates, and each instance expires its keys itself: keep the clocks in sync (NTP).
- The replica's `password` is stored in plain text: protect its `config.yaml`, and give that user the `replica` role only.

## Rate limits

`rateLimit`, `burst` and `bandwidthLimit` can be set at the top of the file, for every user, and in a user's entry, for that user only:

```yaml
rateLimit: 500          # commands per second
burst: 1000             # commands at once (default: rateLimit)
bandwidthLimit: 5MB     # request bytes per second: a number, or a KB, MB or GB suffix (powers of 1024)

users:
  - user: bob
    role: write
    tokenHash: ...
    rateLimit: 1000     # bob's own limits
    burst: 2000
    bandwidthLimit: 10MB
  - user: alice         # no limit of her own: the top-level ones apply
    role: read
    tokenHash: ...
```

- Each limit a user does not set falls back to the top-level one, then to unlimited: without any of these fields, nobody is limited. A user who sets a `rateLimit` without a `burst` gets a burst equal to that `rateLimit`.
- The limits are per user, not shared by all users, and a user's connections share them: opening more connections does not raise them.
- Every command counts, so a batch of 10,000 commands counts 10,000; `call` counts as one command, whatever the script does.
- A user may send up to `burst` commands at once, then `rateLimit` per second (a token bucket). In a batch that exceeds it, the first commands run and the others are refused with code `304` (`RateLimited`), without being parsed. A `multi` counts for as many commands as it holds: one with more than `burst` commands is always refused.
- The bandwidth is checked before a request is read, from its length. A request larger than the limit still passes when the user has not used it recently, and the next requests wait until the average is back under the limit. A refused request is read and dropped without being stored, and each of its commands is answered `304`.
- `reload` applies new limits to open sessions without resetting what users have already used. The REPL is never limited, nor is the request that carries the `Authorization` line (it is capped at 1 MiB).
- `zestdb_rate_limited_total{user}` counts the refused commands of each limited user (see [Prometheus metrics](operations.md#prometheus-metrics)).
