# Return codes

Every response carries a numeric `code`: `0` on success, otherwise one of the error codes below. On an error, `response` is empty, with two exceptions: the script errors `600`, `603` and `604`, where it holds the Lua error message (for example `lib.lua:3: JSON expected`), and a [`multi`](commands.md#transactions) that a command stopped, where it is `{"index":N,"code":N}`, with the Lua message in `message`.

```json
{"affectedRows":0,"code":200,"response":""}
```

The values are part of the protocol: a code is never renumbered or reused. They come from `ResultType::Code` in `src/Settings.hpp`, and this file must be updated with it.

| Range | Family |
| --- | --- |
| `0` | Success |
| `1xx` | Malformed command or request |
| `2xx` | Key or value |
| `3xx` | Authentication and permissions |
| `4xx` | Configuration |
| `5xx` | Server-side failure |
| `6xx` | Scripts |

## 0 - Success

| Code | Name | Meaning |
| ---: | --- | --- |
| 0 | `Success` | The command succeeded. `response` holds the data it returns (value, previous value for `getdel` / `getset`, `getby` / `take` results, `ttl`, `gcfg`, `help`), or is empty. `affectedRows` counts the entries read or modified. |

## 1xx - Malformed command or request

| Code | Name | Meaning |
| ---: | --- | --- |
| 100 | `NoCommand` | The command is empty or only whitespace. |
| 101 | `UnknownCommand` | The command name, or the `script`, `user`, `clients` or `slowlog` sub-command, does not exist, or the command cannot be in a `multi`. |
| 102 | `MissingKey` | The command needs a key. |
| 103 | `MissingValue` | The command needs a value (or `script load` needs the code). |
| 104 | `MissingPattern` | `delby` needs a mode and a pattern; `count` / `keys` got a mode without a pattern. |
| 105 | `MissingArguments` | Not enough arguments (`jget`, `getby`, `take`, `jfind`, `getex`, `observe`, `expire`, `scfg`, `restore`, `script`, `call`...). |
| 106 | `InvalidMode` | `delby`: the mode is not `re`, `eq`, `sw`, `ct` or `ew`, or the regex is invalid, too complex or uses back-references; `observe`: something other than `on` with `set`, `del` or `expire`, then `from <historyId> <seq>`, follows the pattern. |
| 107 | `InvalidRegex` | `getby` / `take` / `setby` / `count` / `keys` / `observe`: invalid mode, or regex invalid, too complex or using back-references. `getby` / `take` / `setby` / `delby` / `count` / `keys`: regex too slow. |
| 108 | `InvalidLimit` | `lim` is not followed by a whole number, or (`keys` / `getby` / `take` / `jfind`) something other than `lim <n>`, `after <key>`, `between <a> <b>` or `rev` follows the pattern, or (`delby`) something other than `lim <n>`. |
| 109 | `InvalidTtl` | The TTL is not a positive integer (`setex`, `expire`, `getex`, `setexat`, `expireat`, `setnx` with `ex`). |
| 110 | `MalformedBatch` | A command length in the batch frame does not match its content. |
| 111 | `PayloadTooLarge` | The request exceeds 1 MiB before authentication or 64 MiB after; the connection is closed. Inside a batch: the replies before it exceed 64 MiB, so this command was not run; the connection stays open. Or the reply of this `getby`, `take`, `jfind`, `keys` or `multi` alone would exceed 64 MiB: nothing was changed, read [page by page](commands.md#reading-page-by-page). Or the connection already has 64 `observe`. |
| 112 | `InvalidIncrement` | The increment of `incr` / `decr` / `jincr` is not an integer. |
| 113 | `InvalidValueFormat` | A value (or a `call` argument, or a quoted pointer) is not between double quotes, its closing quote is missing, or something other than `lim <n>` (for `setby`) or `ex <seconds>` (for `setnx`) follows it. Or the command has more words than it takes (`del a b`): nothing was done. |
| 114 | `InvalidPointer` | `jget` / `jset` / `jdel` / `jincr`: the JSON Pointer does not start with `/` or has a `~` not followed by `0` or `1`, or `jdel` was given the whole document. |

## 2xx - Key or value

| Code | Name | Meaning |
| ---: | --- | --- |
| 200 | `KeyNotFound` | The key does not exist, was deleted or has expired. |
| 201 | `InvalidKey` | The key is longer than `MaxKeySize`, or a script gave an empty key or one with a space, a tab or a line break. |
| 202 | `InvalidValue` | The value is longer than `MaxValueSize`. |
| 203 | `EmptyValue` | `user add` / `user passwd`: the password is empty. |
| 204 | `JsonOnly` | `jsonOnly` is enabled, or the command is `jset` or `jfind`, and the value is not valid JSON. `jset` also refuses a value that starts with a byte order mark. |
| 205 | `NotAnInteger` | `incr` / `decr` / `jincr`: the stored value, or the field, is not a 64-bit integer; it is left unchanged. |
| 206 | `IntegerOverflow` | `incr` / `decr` / `jincr`: the result would leave the 64-bit integer range; the value is left unchanged. |
| 207 | `KeyExists` | `setnx`: the key already exists; its value is left unchanged. `check … absent`: the key exists. |
| 208 | `ValueMismatch` | `cas` / `delif` / `check`: the current value differs from the expected one; it is left unchanged. |
| 209 | `ArchiveNotFound` | `restore`: no such `.zip` file in `ArchiveStoragePath` (a path, rather than a file name, is refused the same way). |
| 210 | `InvalidArchive` | `restore`: the file is not a readable zip, holds no `shards/` data, or has an entry that would be written outside the database folder. The database is left unchanged. |
| 211 | `TransactionConflict` | `multi`: a `check`, a `setnx`, a `cas` or a `delif` failed, and nothing was applied. Read the values again and retry. |
| 212 | `NotJson` | `jget` / `jset` / `jdel` / `jincr`: the stored value is not valid JSON. |
| 213 | `PathNotFound` | `jget` / `jset` / `jdel` / `jincr`: the pointer leads nowhere in the document; it is left unchanged. |
| 214 | `HistoryLost` | `observe … from`: the server no longer has every change since that number, or its history is another one. Observe without `from`, then read the keys again. |
| 215 | `IndexNotFound` | `jfind`: [`JsonIndexes`](configuration.md#json-indexes) has no entry with this prefix and this pointer. |

## 3xx - Authentication and permissions

| Code | Name | Meaning |
| ---: | --- | --- |
| 300 | `AuthFailed` | Wrong user or token, malformed `Authorization` line, or the user is locked out from this address after too many failures; the connection is closed. |
| 301 | `PermissionDenied` | The user's role does not allow this command, or the key is outside the user's [`keyPrefix`](configuration.md#limiting-a-user-to-a-key-prefix). |
| 302 | `SessionRevoked` | The user was deleted or its password changed (`user del`, `user passwd` or a `reload`) while its batch was running; the connection is closed. |
| 303 | `ReadOnly` | `readOnly` is enabled and the command writes. |
| 304 | `RateLimited` | The user's `rateLimit` or `bandwidthLimit` is exceeded: the command was not run. Retry later (see [rate limits](configuration.md#rate-limits)). |
| 305 | `UserExists` | `user add`: a user of that name already exists. |
| 306 | `UserNotFound` | `user passwd`, `role`, `prefix` or `del`: no user of that name. |
| 307 | `InvalidUserName` | `user add`: the name is empty, longer than 64 characters, or holds a `.`, a space, a quote, a backslash or a non-ASCII character. `user del` / `user prefix`: more words than they take. |
| 308 | `InvalidRole` | The role is not `read`, `write`, `admin` or `replica`, or it is `admin` or `replica` for a user that has a `keyPrefix`. |
| 309 | `LastAdmin` | `user del` or `user role` would leave no admin. |
| 310 | `ReplicaNotAllowed` | `replicate`: the replica's address does not match `allowedReplicas`. |
| 311 | `NotPrimary` | `replicate`: this instance is itself a replica, and serves no replica. |
| 312 | `ReplicaReadOnly` | A write, a `call` or a `restore` sent to a replica: its data comes from its primary only. |
| 313 | `ClientNotFound` | `clients kill`: no open connection has this id. |

## 4xx - Configuration

| Code | Name | Meaning |
| ---: | --- | --- |
| 400 | `UnknownConfigParam` | `scfg` parameter does not exist. |
| 401 | `InvalidConfigValue` | `scfg` value is invalid or out of range (e.g. `SegSize` not greater than `MaxValueSize`, `MaxKeySize` of 0 or above 256, interval of 0, invalid regex). |
| 402 | `ConfigNotReloadable` | The setting cannot change at runtime (paths, ports, SSL, connection limits, the `replication` block): edit `config.yaml` and restart. |
| 403 | `ReloadFailed` | `reload` could not read or parse `config.yaml`; the current configuration is kept. |

## 5xx - Server-side failure

| Code | Name | Meaning |
| ---: | --- | --- |
| 500 | `InternalError` | The command raised an unexpected exception. |
| 501 | `ReadFailed` | The value could not be read from its data segment, failed its checksum (corrupted on disk) or could not be decompressed. For a `getby`, `response` still holds the entries that could be read, and the server's log says where the damaged ones are. |
| 502 | `WriteFailed` | The value could not be written to a data segment (for a `multi`, nothing was applied; for a `setby`, `affectedRows` counts the keys that were written), or a script file could not be written or removed. Or `config.yaml` could not be written: a `user` command then changes nothing, and a `scfg` setting applies until the next restart. |
| 503 | `WalWriteFailed` | The write was applied but could not be logged in the WAL. For `getdel` / `getset`, `response` still holds the previous value. |
| 504 | `ArchiveFailed` | `save` could not create the archive (or there is not enough free space for it, an archive or a restore is already in progress, or the server is stopping). |
| 505 | `RestoreFailed` | `restore` could not extract or swap the files, or an archive or a restore is already in progress. The database keeps its previous data. |
| 506 | `IndexFull` | The key is new and the index has reached [`IndexMemory`](configuration.md#memory). Existing keys can still be changed and deleted. For a `multi`, nothing was applied. |

## 6xx - Scripts

| Code | Name | Meaning |
| ---: | --- | --- |
| 600 | `ScriptError` | A script could not be loaded (invalid script name, syntax error, invalid `register_function` / `register_trigger` call, name already used by another script) or raised an error while running. |
| 601 | `ScriptNotFound` | `script del`: no script has this name; `script reload <name>`: `<DbPath>/scripts/<name>.lua` does not exist. |
| 602 | `FunctionNotFound` | `call`: no registered function has this name. |
| 603 | `TriggerRejected` | A `before` trigger rejected the write; nothing was written. |
| 604 | `ScriptLimitExceeded` | A script exceeded its instruction, time or memory limit, or functions (`zest.call`) and triggers were nested more than 16 levels deep. |
