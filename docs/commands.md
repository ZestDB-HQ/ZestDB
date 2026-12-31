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
| `getex <key> <seconds>` | Return the value and make the key expire after `<seconds>`, for a session that lasts as long as it is used; code `200` if it does not exist. It needs the `write` role. |
| `setexat <key> <ms> "<value>"` / `expireat <key> <ms>` | Same as `setex` / `expire` with an absolute expiry date, in milliseconds since the Unix epoch (the form written to the WAL). |
| `ttl <key>` | Seconds before the key expires (`-1`: no TTL, `-2`: no key). |
| `exists <key>` | `true` if the key exists and has not expired, `false` otherwise (`affectedRows` is `1` or `0`). |
| `count [<mode> <pattern>]` | Number of live keys, or of the keys matching the pattern (same modes as `getby`), without reading any value. |
| `keys [<mode> <pattern>] [between <a> <b>] [lim <n>] [after <key>] [rev]` | Live keys as a sorted JSON array, or the keys matching the pattern; with `lim`, the `n` smallest ones (e.g. `keys sw user: lim 100`). Values are not read. See [ranges and reverse order](#ranges-and-reverse-order) for `between` and `rev`, and [reading page by page](#reading-page-by-page) for `after`. |
| `setnx <key> "<value>" [ex <seconds>]` | Store a value only if the key does not exist (an expired key counts as absent); otherwise returns code `207`. With `ex`, the key expires after `<seconds>`. |
| `delif <key> "<expected>"` | Delete a key only if its value equals `<expected>`; otherwise returns code `208`. |
| `jget <key> <pointer>` | Get a part of a JSON value (see [JSON fields](#json-fields)). |
| `jset <key> <pointer> "<json>"` | Replace or add a part of a JSON value; the rest and the TTL are kept. |
| `jdel <key> <pointer>` | Delete a part of a JSON value. |
| `jincr <key> <pointer> [n]` | Add `n` (default 1, may be negative) to an integer of a JSON value and return the result; a missing field counts as 0. |
| `jfind <prefix> <pointer> "<json>" [between <a> <b>] [lim <n>] [after <key>] [rev]` | Get the entries whose JSON holds a value at a pointer, sorted like `getby … lim`, with an index (see [finding keys by a JSON field](#finding-keys-by-a-json-field)). |
| `check <key> "<expected>"` | Succeed (code `0`) only if the value equals `<expected>`, byte for byte; otherwise returns code `208`, or `200` if the key does not exist. Changes nothing and does not return the value. |
| `check <key> absent` | Succeed only if the key does not exist; otherwise returns code `207`. Without quotes: `"absent"` is a value. |
| `multi`, then one command per line | Apply several writes together, or none of them (see [transactions](#transactions)). |
| `getdel <key>` | Delete a key and return the value it had; code `200` if it does not exist. |
| `getset <key> "<value>"` | Store a value like `set` (any TTL is removed) and return the one it replaced, or an empty response if there was none (or if it was empty). |
| `cas <key> "<expected>" "<new>"` | Atomically replace the value only if it equals `<expected>`, e.g. `cas balance "100" "80"`; otherwise returns code `208`. The TTL is kept. |
| `incr <key> [n]` / `decr <key> [n]` | Atomically add or subtract `n` (default 1) to an integer value and return the result; a missing key counts as 0, the TTL is kept. |
| `getby [<mode> <pattern>] [between <a> <b>] [lim <n>] [after <key>] [rev]` / `gb ...` | Get all entries whose key matches the rule, in no particular order. With `lim`, the `n` smallest matching keys, sorted. Without a pattern, it needs one of the options. If a value is damaged on disk, the code is `501` and `response` holds the other entries. |
| `take [<mode> <pattern>] [between <a> <b>] [lim <n>] [after <key>] [rev]` | Delete the first matching keys (1 without `lim`) and return them with their values, like `getby`. Two clients never get the same key (see [queues](#one-time-tokens-and-queues)). |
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
- A value may be empty, and may hold any byte. One that is not valid UTF-8 comes back in [base64](protocol.md#response-format). A key that is not UTF-8 is stored as it is too, but shown with these bytes replaced.
- With `jsonOnly`, any value that is not valid JSON is rejected; with `readOnly`, every write is blocked while reads still work.

### Quoted values

- A value starts and ends with `"`. Inside it, `\"` stands for a quote and `\\` for a backslash; any other backslash is kept as is.
- Nothing may follow the closing quote, except `ex <seconds>` for `setnx` and `lim <n>` for `setby`: `sb sw order: "paid lim 5" lim 10` stores `paid lim 5` in at most 10 keys.
- A value that is not quoted, not terminated or followed by anything else is rejected with code `113`.

```
zestdb> s user "{\"name\": \"Bob\", \"path\": \"C:\\\\tmp\"}"
{"affectedRows":1,"code":0,"response":""}
zestdb> g user
{"affectedRows":1,"code":0,"response":{"name": "Bob", "path": "C:\\tmp"}}
```
A stored JSON object or array is embedded as is in the response. Any other value is returned as a JSON string, even a valid JSON number or boolean: `42` comes back as `"42"`.

### JSON fields

`jget`, `jset`, `jdel` and `jincr` read or change one part of a JSON value, without sending the rest:

```
set user:1 "{\"name\":\"Bob\",\"address\":{\"city\":\"Paris\"},\"tags\":[\"a\"]}"
jget user:1 /address/city               # "Paris", with its quotes
jset user:1 /address/city "\"Lyon\""    # replaces a field
jset user:1 /age "42"                   # adds a field
jset user:1 /tags/- "\"b\""             # appends to an array
jdel user:1 /name
jincr user:1 /visits                   # 1, then 2...
jincr user:1 /visits -5
```

- The pointer is a [JSON Pointer](https://datatracker.ietf.org/doc/html/rfc6901): `/` before each field name or array index (from 0). In a name, write `~1` for `/` and `~0` for `~`.
- Put the pointer between double quotes if a name holds a space, as in `jget user:1 "/first name"`. An empty pointer, `""`, is the whole document.
- Both sides are JSON: `jget` returns a string with its quotes, and `jset` needs them. So the text `"42"` and the number `42` stay different.
- `jincr` takes 64-bit integers only: a field that holds something else is refused with code `205`.
- `jset` and `jincr` only create the last part of the pointer: with no `address`, `/address/city` is refused with code `213`. The key must exist too.
- Everything else in the document is kept as it was written: order of the fields, spacing, numbers.
- Clients that change different fields of a key at the same time lose nothing: each change is applied to the latest value.
- The server still writes the whole value to disk, to the WAL and to the replicas, and `observe` sends it whole: these commands save network and conflicts, not disk.

| Code | Meaning |
| ---: | --- |
| `114` | The pointer is invalid, or `jdel` was given the whole document (use `del`). |
| `204` | The value given to `jset` or `jfind` is not JSON. |
| `205`, `206` | `jincr`: the field is not an integer, or the result would leave the 64-bit range. |
| `212` | The stored value is not JSON. |
| `213` | The pointer leads nowhere in the document. |

### Finding keys by a JSON field

`jfind` returns the entries whose JSON holds a value, without reading the others. It needs an index, declared in [`JsonIndexes`](configuration.md#json-indexes) with a key prefix and a pointer:

```yaml
JsonIndexes:
  - { prefix: "user:", pointer: /address/city }
```

```
jfind user: /address/city "\"Paris\""            # every user in Paris
jfind user: /address/city "\"Paris\"" lim 100    # the first 100, then `after` the last one
```

- The prefix and the pointer must be those of an entry of `JsonIndexes`, otherwise the code is `215`.
- The value is JSON: a string needs its quotes. A string, a number, `true`, `false` or `null` can be found, not an object nor an array. `1` and `1.0` are different numbers.
- Every write keeps the index up to date, whatever the command, and the values returned are read and checked again.
- `between`, `lim`, `after` and `rev` work on the keys, as for `getby`.

## Expiration (TTL)

- `setex`, `expire`, `ttl` and `persist` give keys a time to live; the expiry is stored as an absolute date in the index.
- Expired keys are invisible to every command and are dropped at the next compaction. An [`observe … on expire`](#observing-keys) tells when a key expires, and a Lua [trigger](scripting.md#expiries) can react to it.

## Atomic operations

- `incr` / `decr` on integer values, `setnx` (write only if the key is absent), `cas` (compare and swap), `jset`, `jdel` and `jincr` (change a part of a JSON value), `delif` (compare and delete), `getdel` (read and delete), `getset` (read and replace), `getex` (read and extend) and `take` (find, read and delete).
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

It accepts `check` and every command that writes one key: `set`, `setex`, `setexat`, `getset`, `setnx`, `cas`, `incr`, `decr`, `jset`, `jdel`, `jincr`, `expire`, `expireat`, `persist`, `getex`, `del`, `getdel` and `delif`. Any other command is refused with code `101`. They run in order, and each one sees the changes of the ones before it.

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
| `211` | A `check`, a `setnx`, a `cas` or a `delif` failed, for the reason given by the inner code (`200`, `207` or `208`). Read the values again and retry. |
| Any other | The inner code is the same: this command is invalid, refused, or rejected by a trigger. Retrying changes nothing. |
| `502`, `503` | The server could not write. With `502` nothing was applied; with `503` the transaction was applied, but may be lost if the server crashes. |

- A `del`, a `getdel`, an `expire`, a `persist` or a `getex` of a missing key does not stop the transaction: its result has code `200`. Add a `check` to require the key. A `jset`, a `jdel` or a `jincr` of a missing key stops it.
- After a crash, or on a replica, the whole transaction is there, or nothing of it.
- Other clients never see a key between two steps of a transaction. Two separate reads, or the rows of one `getby`, may still fall on either side of it.
- `multi` needs the `write` role. It spans several lines, so the server's console cannot send it. Scripts use [`zest.multi`](scripting.md#transactions).
- Under heavy contention on one key, many transactions have to retry: for a counter, use `incr`, alone or in the `multi`, instead of a `check` and a `set`.

### One-time tokens and queues

`getdel` gives a value to one client only, even if several ask for it at once:

```
setex token:8f3a 600 "user:42"    # valid for 10 minutes
getdel token:8f3a                 # "user:42" for the first client, 200 for the others
```

`take` does the same for the first keys of a pattern, which makes a queue shared by several workers:

```
set job:0001 "resize photo.png"
take sw job:                      # [{"job:0001":"resize photo.png"}]
take sw job: lim 10               # up to 10 jobs, deleted together
```

- Two workers never get the same job. An empty answer, `[]`, means that there is none left: if other workers took the first ones, `take` goes on with the next ones.
- The jobs come in the byte order of their keys: `job:10` is before `job:9`, so write the numbers with a fixed width.
- If a value is damaged on disk, the code is `501`, nothing is deleted and `response` holds its key: delete it to go on with the others.

A value is gone once it is returned: if the client crashes before using it, or its connection drops before the reply arrives, the job is lost. An `after` trigger that fails replaces the value of a `getdel` with its error; a `take` still returns every value, with the code of the trigger.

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

`getby`, `setby`, `delby`, `take`, `count` and `keys` select keys with a matching rule:

- `re` - regex match on the full key (ECMAScript syntax via `std::regex`). A regex that would expand to more than 2,000 states is refused with code `107`, for example `(a?){5000}`. So is a command whose regex is too slow: more than 10 seconds of computing, plus 50 µs per key. A `setby` or a `delby` then changes nothing. `getby`, `count` and `keys` let the writes go on while they compare the keys with the regex, so a key written meanwhile may be in the result or not.
- `eq` - key equals the pattern.
- `sw` - key starts with the pattern.
- `ct` - key contains the pattern.
- `ew` - key ends with the pattern.
- `lim <n>` - global cap on the number of matched/affected entries, enforced across all shards: the `n` smallest keys. `setby` and `delby` then change and log the keys one by one, so another client can see the state in between.

Bulk operations are executed in parallel across shards and the results are merged.

### Ranges and reverse order

`keys`, `getby`, `take` and `jfind` also take these options, in any order after the pattern:

- `between <a> <b>` - only the keys from `a` to `b`, both included, in byte order. With dates in the keys, it reads a period.
- `rev` - the last keys first, sorted. With `lim`, the `n` largest keys.

```
getby sw temp:kitchen: rev lim 10                                              # the last 10 values
getby between temp:kitchen:2026-11-01 temp:kitchen:2026-11-02                  # one day
keys sw log: between log:2026-11 log:2026-12 rev                               # with a pattern too
```

- The upper bound is a key, not a prefix: `log:2026-11-02T08:00` sorts after `log:2026-11-02`, so it is not in the second example.
- Only the keys of the range are visited, whatever the size of the database.
- `count`, `setby` and `delby` do not take them.

### Reading page by page

`after <key>` makes `keys` and `getby` start after a key, in byte order. Send the last key of each page to get the next one, until a page is empty:

```
getby sw user: lim 100                    # first page, up to user:0099
getby sw user: lim 100 after user:0099    # next page
```

- With `rev`, `after <key>` gives the keys before this one: a log can be read page by page from its end.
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
- `set` covers every command that writes a value (`set`, `setex`, `setnx`, `cas`, `getset`, `jset`, `jdel`, `jincr`, `incr`, `decr`, `setby`, a script...), and `del` covers `del`, `delif`, `getdel`, `take` and `delby`. `setby`, `delby` and `multi` send one event per key written; those of a `multi` have the same `seq`.
- `expire` is the end of a key's TTL, sent within about 50 ms of its date. It must be asked for: without `on`, only `set` and `del` are sent. A key written again after its date gives an `expire`, then a `set`. The commands `expire`, `persist` and `getex` send nothing.
- Several `observe` can share a connection, up to 64 (code `111` past that), sent together or later. A change that several of them want is sent once. To stop one, close the connection.
- Without `from`, only the changes made after the reply are sent.
- It works on a replica too, with the writes it receives from its primary.
- The first `observe` makes the server keep its last `historySize` writes in memory. Meanwhile, `setby` and `delby` are logged key by key, which makes them slower on many keys. Both stop once no `observe` nor replica has been connected for an hour, unless an `expire` [trigger](scripting.md#expiries) is loaded.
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
