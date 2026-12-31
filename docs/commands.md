# Commands

Commands are whitespace-delimited and case-insensitive, with short aliases (`s`, `g`, `d`...). Values are always written between double quotes, so they may contain spaces: `s greeting "hello world"`. A command with more words than it takes does nothing and returns an error: `del a b` deletes neither key (code `113`).

Every command returns one JSON object with `code`, `response` and `affectedRows` (see [the protocol](protocol.md#response-format) and [the return codes](return-codes.md)).

## Reference

| Command | Description |
| --- | --- |
| `get <key>` / `g <key>` | Retrieve the value stored for a key. |
| `set <key> "<value>"` / `s <key> "<value>"` | Store a value. |
| `del <key>` / `d <key>` | Delete a key (marks a tombstone). |
| `setex <key> <seconds> "<value>"` | Store a value that expires after `<seconds>`. |
| `expire <key> <seconds>` / `persist <key>` | Set or remove the TTL of an existing key. |
| `setexat <key> <ms> "<value>"` / `expireat <key> <ms>` | Same as `setex` / `expire` with an absolute expiry date, in milliseconds since the Unix epoch (the form written to the WAL). |
| `ttl <key>` | Seconds before the key expires (`-1`: no TTL, `-2`: no key). |
| `exists <key>` | `true` if the key exists and has not expired, `false` otherwise (`affectedRows` is `1` or `0`). |
| `count [<mode> <pattern>]` | Number of live keys, or of the keys matching the pattern (same modes as `getby`), without reading any value. |
| `keys [<mode> <pattern>] [lim <n>] [after <key>]` | Live keys as a sorted JSON array, or the keys matching the pattern; with `lim`, the `n` smallest ones (e.g. `keys sw user: lim 100`). Values are not read. See [reading page by page](#reading-page-by-page) for `after`. |
| `setnx <key> "<value>" [ex <seconds>]` | Store a value only if the key does not exist (an expired key counts as absent); otherwise returns code `207`. With `ex`, the key expires after `<seconds>`. |
| `delif <key> "<expected>"` | Delete a key only if its value equals `<expected>`; otherwise returns code `208`. |
| `jget <key> <pointer>` | Get a part of a JSON value (see [JSON fields](#json-fields)). |
| `jset <key> <pointer> "<json>"` | Replace or add a part of a JSON value; the rest and the TTL are kept. |
| `jdel <key> <pointer>` | Delete a part of a JSON value. |
| `check <key> "<expected>"` | Succeed (code `0`) only if the value equals `<expected>`, byte for byte; otherwise returns code `208`, or `200` if the key does not exist. Changes nothing and does not return the value. |
| `check <key> absent` | Succeed only if the key does not exist; otherwise returns code `207`. Without quotes: `"absent"` is a value. |
| `multi`, then one command per line | Apply several writes together, or none of them (see [transactions](#transactions)). |
| `getdel <key>` | Delete a key and return the value it had; code `200` if it does not exist. |
| `getset <key> "<value>"` | Store a value like `set` (any TTL is removed) and return the one it replaced, or an empty response if there was none. |
| `cas <key> "<expected>" "<new>"` | Atomically replace the value only if it equals `<expected>`, e.g. `cas balance "100" "80"`; otherwise returns code `208`. The TTL is kept. |
| `incr <key> [n]` / `decr <key> [n]` | Atomically add or subtract `n` (default 1) to an integer value and return the result; a missing key counts as 0, the TTL is kept. |
| `getby <mode> <pattern> [lim <n>] [after <key>]` / `gb ...` | Get all entries whose key matches the rule, in no particular order. With `lim`, the `n` smallest matching keys, sorted. If a value is damaged on disk, the code is `501` and `response` holds the other entries. |
| `setby <mode> <pattern> "<value>" [lim <n>]` / `sb ...` | Update the value of all matching keys; each key keeps its TTL. With `lim`, the `n` smallest matching keys. |
| `delby <mode> <pattern> [lim <n>]` / `db ...` | Delete all matching keys. |
| `observe <mode> <pattern> [on <set\|del\|expire>...] [from <historyId> <seq>]` | Push every change of the matching keys to this connection (see [observing keys](#observing-keys)). |
| `script load <name> "<lua code>"` | Save a Lua script and register its functions and triggers (see [scripting](scripting.md)). |
| `script reload [<name>]` | Reload `<DbPath>/scripts/<name>.lua` after editing it on disk, or every script of the folder without a name. |
| `script del <name>` / `script ls` | Remove a script with its functions and triggers / list the scripts, functions and triggers as JSON. |
| `call <function> ["<arg>" ...]` | Run a function registered by a script; its return value is the response. |
| `flush` / `f` | Force all in-memory data to disk and clear the WAL. |
| `reload` / `r` | Reload the configuration from `config.yaml`. |
| `scfg <param> <value>` | Set a configuration parameter at runtime. |
| `gcfg` | Print the active configuration as JSON, without the users, the rate limits and the `replication` block. |
| `save` | Manually create a zip archive of the database. |
| `restore <archive.zip>` | Replace the database with an archive from `ArchiveStoragePath` (e.g. `restore zestdb_archive_2026-11-15_10-00-00.123456789.zip`). Everything written since that archive is lost. |
| `lsaves` | List the archives of `ArchiveStoragePath` as a JSON array, oldest first (e.g. `["zestdb_archive_2026-11-15_10-00-00.123456789.zip"]`); `affectedRows` is their number. |
| `info` / `stats` | Database summary as JSON, e.g. `{"cacheHitRatio":0.93,"diskBytes":1048576,"keys":1200,"lastArchive":{"date":"2026-11-15T10:00:00Z","name":"zestdb_archive_2026-11-15_10-00-00.123456789.zip"}}`. `keys` counts expired keys until the next compaction drops them; `diskBytes` is the size of every file of `DbPath`; `cacheHitRatio` is the share of `get` answered from the cache since startup (`null` before the first one); `lastArchive` is `null` without an archive. `replication` is `{"historyId":"...","nextSeq":1500,"replicas":2,"role":"primary"}` on a primary (`nextSeq`: the sequence number of its next write; `replicas`: the replicas streaming from it), and `{"connected":true,"nextSeq":1500,"primary":"10.0.0.1:7321","role":"replica"}` on a replica (`nextSeq`: the next write it expects). A replica's lag is its primary's `nextSeq` minus its own. |
| `user add <name> "<password>" [role [prefix]]` | Create a user; the role is `read`, `write` (the default), `admin` or `replica`, and the prefix [limits its keys](configuration.md#limiting-a-user-to-a-key-prefix) (see [managing users](configuration.md#managing-users-at-runtime)). |
| `user passwd <name> "<password>"` | Change a user's password and close its open connections. |
| `user prefix <name> [<prefix>]` | Limit a `read` or `write` user to the keys that start with the prefix, or lift the limit without one, and close its open connections. |
| `user role <name> <role>` | Change a user's role; its open connections get it from their next command. |
| `user del <name>` | Delete a user and close its open connections. |
| `user ls` | List the users and their roles as a JSON array, sorted by name (e.g. `[{"role":"admin","user":"root"}]`), with its `keyPrefix` if it has one. |
| `clients` | List the open connections as a JSON array, the oldest first (see [connections](operations.md#connections)). |
| `clients kill <id>` | Close a connection at once. |
| `slowlog` | List the latest slow commands as a JSON array, the newest first (see [slow commands](operations.md#slow-commands)). |
| `slowlog clear` | Forget them; `affectedRows` is how many there were. |
| `help` / `h` | Print command and usage help. |

`script`, `user`, `clients`, `slowlog`, `scfg`, `reload`, `gcfg`, `save`, `restore`, `lsaves` and `flush` require the `admin` role; `call` and the commands that write require the `write` role (see [roles](configuration.md#users-and-roles)). A user can also be [limited to a key prefix](configuration.md#limiting-a-user-to-a-key-prefix). A replica refuses `call`, `restore` and every write from its clients with code `312` (see [replication](configuration.md#replication)). The paths, `useSSL`, the ports, the connection limits and the `replication` block can only be changed in `config.yaml`, followed by a restart.

## Values

- Keys and values are strings. The key length is limited by `MaxKeySize`, the value length by `MaxValueSize`.
- With `jsonOnly`, any value that is not valid JSON is rejected; with `readOnly`, every write is blocked while reads still work.

### Quoted values

- A value starts and ends with `"`. Inside it, `\"` stands for a quote and `\\` for a backslash; any other backslash is kept as is.
- Nothing may follow the closing quote, except `ex <seconds>` for `setnx` and `lim <n>` for `setby`: `sb sw order: "paid lim 5" lim 10` stores `paid lim 5` in at most 10 keys.
- A value that is not quoted, not terminated or followed by anything else is rejected with code `113`; an empty value `""` with code `203`.

```
zestdb> s user "{\"name\": \"Bob\", \"path\": \"C:\\\\tmp\"}"
{"affectedRows":1,"code":0,"response":""}
zestdb> g user
{"affectedRows":1,"code":0,"response":{"name": "Bob", "path": "C:\\tmp"}}
```
A stored JSON object or array is embedded as is in the response. Any other value is returned as a JSON string, even a valid JSON number or boolean: `42` comes back as `"42"`.

### JSON fields

`jget`, `jset` and `jdel` read or change one part of a JSON value, without sending the rest:

```
set user:1 "{\"name\":\"Bob\",\"address\":{\"city\":\"Paris\"},\"tags\":[\"a\"]}"
jget user:1 /address/city               # "Paris", with its quotes
jset user:1 /address/city "\"Lyon\""    # replaces a field
jset user:1 /age "42"                   # adds a field
jset user:1 /tags/- "\"b\""             # appends to an array
jdel user:1 /name
```

- The pointer is a [JSON Pointer](https://datatracker.ietf.org/doc/html/rfc6901): `/` before each field name or array index (from 0). In a name, write `~1` for `/` and `~0` for `~`.
- Put the pointer between double quotes if a name holds a space, as in `jget user:1 "/first name"`. An empty pointer, `""`, is the whole document.
- Both sides are JSON: `jget` returns a string with its quotes, and `jset` needs them. So the text `"42"` and the number `42` stay different.
- `jset` only creates the last part of the pointer: with no `address`, `/address/city` is refused with code `213`. The key must exist too.
- Everything else in the document is kept as it was written: order of the fields, spacing, numbers.
- Clients that change different fields of a key at the same time lose nothing: each change is applied to the latest value.
- The server still writes the whole value to disk, to the WAL and to the replicas, and `observe` sends it whole: these commands save network and conflicts, not disk.

| Code | Meaning |
| ---: | --- |
| `114` | The pointer is invalid, or `jdel` was given the whole document (use `del`). |
| `204` | The value given to `jset` is not JSON. |
| `212` | The stored value is not JSON. |
| `213` | The pointer leads nowhere in the document. |

## Expiration (TTL)

- `setex`, `expire`, `ttl` and `persist` give keys a time to live; the expiry is stored as an absolute date in the index.
- Expired keys are invisible to every command and are dropped at the next compaction. An [`observe … on expire`](#observing-keys) tells when a key expires.

## Atomic operations

- `incr` / `decr` on integer values, `setnx` (write only if the key is absent), `cas` (compare and swap), `jset` and `jdel` (change a part of a JSON value), `delif` (compare and delete), `getdel` (read and delete) and `getset` (read and replace).
- Each one reads and writes under the shard's exclusive lock, so concurrent clients never lose an update.

`check` only tells what was true when it ran: another client can change the key right after it, and a failed `check` does not stop the next commands of a batch. To write only if a value has not changed, use `cas`, `delif` or `setnx`, which compare and write at once, or `check` inside a [transaction](#transactions).

### Transactions

`multi` applies several writes together, or none of them. It is a single command that holds the others, one per line:

```
multi
check alice "100"
check bob "50"
set alice "80"
set bob "70"
```

It accepts `check`, `set`, `setex`, `setexat`, `getset`, `del` and `getdel`; any other command is refused with code `101`. They run in order, and each one sees the changes of the ones before it.

To change values that depend on each other, read them, compute the new ones, then send the writes with one `check` per value read. If another client changed one of them meanwhile, nothing is applied and the answer is code `211`: read again and retry. Nothing is locked between the read and the `multi`.

When the transaction is applied, the code is `0` and `response` holds the result of every command, in order:

```json
{"affectedRows":4,"code":0,"response":[{"affectedRows":1,"code":0,"response":""},...]}
```

Otherwise nothing is applied, and `response` says which command stopped it (counted from 0) and with which code:

```json
{"affectedRows":0,"code":211,"response":{"code":208,"index":1}}
```

| Code | Meaning |
| ---: | --- |
| `211` | A `check` failed, for the reason given by the inner code (`200`, `207` or `208`). Read the values again and retry. |
| Any other | The inner code is the same: this command is invalid, refused, or rejected by a trigger. Retrying changes nothing. |
| `502`, `503` | The server could not write. With `502` nothing was applied; with `503` the transaction was applied, but may be lost if the server crashes. |

- A `del` or a `getdel` of a missing key does not stop the transaction: its result has code `200`. Add a `check` to require the key.
- After a crash, or on a replica, the whole transaction is there, or nothing of it.
- Other clients never see a key between two steps of a transaction. Two separate reads, or the rows of one `getby`, may still fall on either side of it.
- `multi` needs the `write` role. It spans several lines, so the server's console cannot send it. Scripts use [`zest.multi`](scripting.md#transactions).
- Under heavy contention on one key, many transactions have to retry: for a counter, use `incr`.

### One-time tokens and simple queues

`getdel` gives a value to one client only, even if several ask for it at once:

```
setex token:8f3a 600 "user:42"    # valid for 10 minutes
getdel token:8f3a                 # "user:42" for the first client, 200 for the others
```

For a queue, list the waiting jobs with `keys sw job: lim 10`, then take one with `getdel`. On code `200` another client already took it: try the next one.

The value is gone once it is returned: if the client crashes before using it, or its connection drops before the reply arrives, the job is lost. An `after` trigger that fails also replaces the value with its error.

### Locks

`setnx` with `ex` and `delif` make a lock shared by several clients:

```
setnx lock:report "worker-1" ex 30     # 0: taken, 207: another client holds it
delif lock:report "worker-1"           # releases it only if it is still ours
```

- The key and its TTL are written at once: a client that crashes never leaves a lock without expiry.
- Give each holder its own value, such as a random id. If the lock expired and another client took it, `delif` answers `208` and leaves it.
- Keep the TTL above the duration of the work: past it, another client can take the lock while the first one is still working.

## Pattern commands

`getby`, `setby`, `delby`, `count` and `keys` select keys with a matching rule:

- `re` - regex match on the full key (ECMAScript syntax via `std::regex`). A regex that would expand to more than 2,000 states is refused with code `107`, for example `(a?){5000}`. So is a command whose regex is too slow: more than 10 seconds of computing, plus 50 µs per key. A `setby` or a `delby` then changes nothing. `getby`, `count` and `keys` let the writes go on while they compare the keys with the regex, so a key written meanwhile may be in the result or not.
- `eq` - key equals the pattern.
- `sw` - key starts with the pattern.
- `ct` - key contains the pattern.
- `ew` - key ends with the pattern.
- `lim <n>` - global cap on the number of matched/affected entries, enforced across all shards: the `n` smallest keys. `setby` and `delby` then change and log the keys one by one, so another client can see the state in between.

Bulk operations are executed in parallel across shards and the results are merged.

### Reading page by page

`after <key>` makes `keys` and `getby` start after a key, in byte order. Send the last key of each page to get the next one, until a page is empty:

```
getby sw user: lim 100                    # first page, up to user:0099
getby sw user: lim 100 after user:0099    # next page
```

- A reply holds 64 MiB at most: a larger `getby` or `keys` gets code `111` instead, so read a large database this way.
- The key given to `after` does not have to exist any more.
- Nothing is kept on the server between two pages. A key present from the first page to the last is returned exactly once; one written or deleted meanwhile may or may not appear.
- With `sw`, or without a pattern, a page reads only the keys it returns, wherever it starts. With `ct`, `ew` and `re`, it also tests the keys in between: when few of them match, prefer large pages.

## Observing keys

`observe` turns a client connection into a stream of the changes made to the matching keys, with the same modes as `getby`:

```
observe eq user:123                       # every change of one key
observe sw sensor: on set                 # every value written
observe re sensor:\d+ on del              # every deletion
observe sw session: on del expire         # deletions and expiries
observe sw sensor: from 5f0c...e1 1043    # also the changes made since number 1043
```

- It needs the `read` role and a client connection: the console and the scripts cannot run it. The connection then only takes other `observe` commands and receives events (see [the protocol](protocol.md#observe-stream) for their format), so use a separate one for the rest. `client.observe()` does it in [zestdb-py](https://github.com/ZestDB-HQ/zestdb-py) and [zestdb-js](https://github.com/ZestDB-HQ/zestdb-js), from version 0.3.0, or 0.6.0 for `expire`, `from` and several `observe` on one connection ([examples](https://github.com/ZestDB-HQ/ZestDB/tree/main/examples/observe)).
- `set` covers every command that writes a value (`set`, `setex`, `setnx`, `cas`, `getset`, `jset`, `jdel`, `incr`, `decr`, `setby`, a script...), and `del` covers `del`, `delif`, `getdel` and `delby`. `setby`, `delby` and `multi` send one event per key written; those of a `multi` have the same `seq`.
- `expire` is the end of a key's TTL, sent within about 50 ms of its date. It must be asked for: without `on`, only `set` and `del` are sent. A key written again after its date gives an `expire`, then a `set`. The commands `expire` and `persist` send nothing.
- Several `observe` can share a connection, up to 64 (code `111` past that), sent together or later. A change that several of them want is sent once. To stop one, close the connection.
- Without `from`, only the changes made after the reply are sent.
- It works on a replica too, with the writes it receives from its primary.
- The first `observe` makes the server keep its last `historySize` writes in memory. Meanwhile, `setby` and `delby` are logged key by key, which makes them slower on many keys. Both stop once no `observe` nor replica has been connected for an hour.
- The first `on expire` reads the TTL of every key, about 1.5 seconds for a million keys that have one. The other connections go on meanwhile. The dates then stay in memory, about 200 bytes per key with a TTL, until then or a `restore`.

### Resuming after a disconnection

The reply of `observe` gives `{"historyId":"5f0c...e1","nextSeq":1043}`, and each event has its `seq`. To get what was missed, send the same command with `from`, the `historyId` and a number:

- The number is the `seq` of the last event received, or the `nextSeq` of the reply if none came. The events of that number are sent again: those of a `multi` share theirs, and the connection may have been cut between two of them.
- Code `214` means that the changes cannot all be given: the server restarted, a `restore` replaced the data, no `observe` nor replica was connected for an hour, more than `historySize` writes (or 256 MB of them) were made since, or, with `on expire`, nobody was following the expiries yet. Observe again without `from`, then read the keys again.
- `historySize` counts the writes to every key, not only those observed: with a pattern that rarely matches, the last `seq` received can be too old even after a short cut.
- A replica has its own `historyId` and numbers: resume on the server that gave them.

## Example session

```
zestdb> s name "Bob"
{"affectedRows":1,"code":0,"response":""}
zestdb> g name
{"affectedRows":1,"code":0,"response":"Bob"}
zestdb> gb sw na
{"affectedRows":1,"code":0,"response":[{"name":"Bob"}]}
zestdb> scfg cachesize 500
{"affectedRows":0,"code":0,"response":""}
zestdb> d name
{"affectedRows":1,"code":0,"response":""}
zestdb> g name
{"affectedRows":0,"code":200,"response":""}
```

## `scfg` parameters

Changes made with `scfg` apply at once and are written back to `config.yaml`. Code `502` means that the file could not be written: the change applies, but only until the next restart or `reload`.

| Parameter | Type | Notes |
| --- | --- | --- |
| `SegSize` | int | Must be greater than `MaxValueSize`, and less than 2^63. |
| `MaxKeySize` | int | From 1 to the internal limit (256). |
| `MaxValueSize` | int | At least 1, and less than `SegSize`. |
| `CacheSize` | int | Maximum number of values in the cache of each shard. |
| `CacheMemory` | int | Approximate maximum memory of the cache for all the shards, in bytes (no suffix here). |
| `IndexMemory` | int | Approximate maximum memory of the keys for all the shards, in bytes; `0` for no limit. |
| `CompactingInterval` | int | Maximum seconds between two compactions of a shard; a shard is compacted earlier once half of its data is dead. |
| `FlushInterval` | int | Seconds between disk syncs. |
| `NetworkValidationStr` | string | IP allow-list regex. |
| `isDebug` | bool | Enable debug logging (`true/false` or `1/0`). |
| `jsonOnly` | bool | Reject non-JSON values. |
| `readOnly` | bool | Block write operations. |
| `ArchiveCreationDelay` | int | Seconds between automatic archives. |
| `AutoArchiveSaving` | bool | Enable/disable automatic archiving. |
