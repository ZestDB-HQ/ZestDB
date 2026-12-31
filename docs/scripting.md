# Lua scripting

Scripts add functions and triggers to the database. They are written in Lua 5.4 and run inside the server, in a sandbox.

- **A function** is called by a client with `call <name> "<arg>" ...`. It can run several operations in one round trip.
- **A trigger** runs on a write (`set` or `del`) to the keys it watches. It can run before the write, to clean or reject the value, or after it, for side effects. It can also run when a key expires.
- **A scheduled function** is run by the server itself, every hour for example.

Complete scripts for real cases are in [`examples/lua-scripts/`](https://github.com/ZestDB-HQ/ZestDB/tree/main/examples/lua-scripts). They can all be loaded together, since no two files register the same name or watch overlapping keys:

| File | Shows |
| --- | --- |
| [`getting_started.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/getting_started.lua) | `register_function`, arguments, return values, `zest.incr`, `zest.log`, `print` |
| [`validation.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/validation.lua) | `before` `set` triggers that clean or reject a value, a `before` `del` trigger, `sw` and `re` filters, `zest.caller` |
| [`audit.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/audit.lua) | `after` `set` / `del` triggers, writes with a TTL, `zest.count`, `zest.caller` |
| [`secondary_index.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/secondary_index.lua) | `before` + `after` triggers working together, `zest.keys` scans |
| [`bank.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/bank.lua) | Procedures, transfers in a transaction (`zest.multi`), `zest.cas` |
| [`rate_limit.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/rate_limit.lua) | A counter with a TTL as a time window |
| [`sessions.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/sessions.lua) | `zest.setnx`, `zest.expire` |
| [`reservations.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/reservations.lua) | An `expire` trigger, `zest.register_schedule`, `zest.now`, `zest.json_encode` and `zest.json_decode`, `zest.multi` |
| [`locks.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/locks.lua) | `zest.setnx` with a TTL, `zest.delif` |
| [`tokens.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/tokens.lua) | `zest.getdel` for values used once, `zest.getset` |
| [`profiles.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/profiles.lua) | `zest.jget`, `zest.jset` and `zest.jdel` on the fields of a JSON value |
| [`maintenance.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/maintenance.lua) | `zest.keys`, `zest.count`, `zest.ttl`, `zest.persist`, `zest.multi`, varargs |
| [`api.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/api.lua) | `zest.call` to reuse the functions of other scripts, `pcall` to release a lock when a call fails |

## Loading a script

Two ways, both reserved to the `admin` role:

- **Copy the file** to `<DbPath>/scripts/<name>.lua`, then run `script reload <name>`. Every file in that folder is also loaded when the server starts.
  - `script reload` without a name reloads the whole folder: edited files are reloaded, new files loaded and deleted files unloaded.
  - It answers `{"loaded": [...], "failed": [...]}`. A file that fails is logged and skipped, and the others still load.
- **Send it** with `script load <name> "<code>"`. The code is a quoted value: escape `"` as `\"` and `\` as `\\`.

```
script load bank "zest.register_function(\"balance\", function(account) return zest.get(\"balance:\" .. account) or \"0\" end)"
script ls
call balance "alice"
script del bank
```

- **Script names** are 1 to 64 letters, digits, `_` or `-`; the file is `<DbPath>/scripts/<name>.lua`.
- **Loading a name that already exists replaces that script**: its old functions and triggers are removed and the new ones registered. The new version is checked first: if it fails, the old one stays loaded.
- **Function and trigger names are unique** across all scripts. A script that registers a name another script already uses is refused.
- **At startup**, every file of the folder is loaded; a file that fails is logged and skipped.
- **Archives** include the `scripts/` folder, but `restore` only replaces the data: the scripts loaded at that moment are kept.

`script ls` answers `{"scripts": [...], "functions": [...], "triggers": [...]}`, each list sorted by name. `script del <name>` removes the file with its functions and triggers.

`call <function> ["<arg>" ...]` needs the `write` role. Each argument is a quoted value, like the values of `set`.

## API

While a file is being loaded, it may only call the `register_*` functions and those that touch no data (`zest.now`, `zest.log`, `zest.json_encode` and `zest.json_decode`). Reading or writing data is refused at that point, because the file is run once per server thread and on every reload. The functions it registers run later, with the whole API.

| Function | Returns |
| --- | --- |
| `zest.register_function(name, fn)` | Registers `fn` for `call name ...`. The arguments arrive as strings. The first return value becomes the response, converted with `tostring`; `nil` or no value gives an empty response. |
| `zest.register_schedule(name, seconds, fn)` | Registers `fn` like `register_function`, and also runs it every `seconds`, without arguments (see [scheduled functions](#scheduled-functions)) |
| `zest.register_trigger{ name, phase, event, mode, pattern, fn }` | `phase`: `"before"` or `"after"`. `event`: `"set"`, `"del"`, or `"expire"` with the phase `"after"`. `mode` and `pattern` go together and are optional; without them the trigger applies to every key. |
| `zest.get(key)` | The value, or `nil` |
| `zest.set(key, value [, ttl])` | Nothing; `ttl` is a number of seconds, from 1 to 4294967295 |
| `zest.del(key)` | `true` if the key existed |
| `zest.exists(key)` | `true` / `false` |
| `zest.ttl(key)` | Seconds left, `-1` without a TTL, `-2` if the key does not exist |
| `zest.expire(key, seconds)` / `zest.persist(key)` | `true` if the key exists; `seconds` as the `ttl` of `zest.set` |
| `zest.getex(key, seconds)` | The value, or `nil`; the key now expires after `seconds` |
| `zest.incr(key [, n])` | The new value (a missing key counts as 0) |
| `zest.setnx(key, value [, ttl])` | `true` if the key was created; `ttl` as in `zest.set` |
| `zest.cas(key, expected, value)` | `true` if the value was replaced |
| `zest.delif(key, expected)` | `true` if the key held `expected` and was deleted |
| `zest.jget(key, pointer)` | The JSON text at a [JSON Pointer](commands.md#json-fields), or `nil` if the key or the field does not exist |
| `zest.jset(key, pointer, json)` | `true` if the field was replaced or added, `false` if the key or its parent does not exist |
| `zest.jdel(key, pointer)` | `true` if the field was deleted |
| `zest.jincr(key, pointer [, n])` | The new value of the field (a missing one counts as 0); an error if the key does not exist |
| `zest.getdel(key)` | The value of the deleted key, or `nil` if it did not exist |
| `zest.getset(key, value [, ttl])` | The value it replaced, or `nil` if there was none (or if it was empty); without `ttl`, the key has no TTL |
| `zest.multi(commands)` | Apply several writes together, or none: the list of their results, or `nil` if a condition failed (see [transactions](#transactions)) |
| `zest.count([mode, pattern])` | The number of live keys |
| `zest.keys([mode, pattern [, lim]])` | A table of keys, sorted; with `lim` (a positive number), the `lim` smallest ones |
| `zest.take(mode, pattern [, lim])` | Deletes the first matching keys (1 without `lim`) and returns them as a sorted list of `{ key = ..., value = ... }`, empty if there is none (see [queues](commands.md#one-time-tokens-and-queues)). If an `after` trigger fails, the error message holds the entries, as JSON |
| `zest.jfind(prefix, pointer, json [, lim])` | The entries whose JSON holds `json` at `pointer`, as the same kind of list, e.g. `zest.jfind("user:", "/city", '"Paris"')`. It needs an [index](configuration.md#json-indexes); without one, it fails with code `215` |
| `zest.call(name, ...)` | Runs the function `name`, which another script may have registered, as `call name ...` does: the arguments are converted with `tostring`, and the result is the response, a string (`""` for `nil`). An unknown function fails with code `602`. Calls nested more than 16 levels stop with `604`. |
| `zest.caller()` | The client that sent the command, as `{ user = "bob", role = "write" }`, or `nil` in a scheduled function, an `expire` trigger or a write the server makes on its own. Commands typed in the server's REPL come from `{ user = "ZestLocalAdmin", role = "admin" }`. It cannot be called while loading. |
| `zest.now()` | The time, in milliseconds since the Unix epoch, as in `setexat` |
| `zest.json_decode(text)` | The Lua value of a JSON text (see [JSON values](#json-values)); an error if it is not valid JSON |
| `zest.json_encode(value)` | The JSON text of a Lua value |
| `zest.log(message [, level])` / `print(...)` | Writes to the server log. The `level` is `debug`, `info` (default), `warning` or `error`; `print` logs at info. |

A key may not be empty nor hold a space, a tab or a line break (code `201`).

`mode` and `pattern` take the same modes as `getby`: `eq`, `sw`, `ct`, `ew` or `re`.

A failed call (read-only mode, invalid key, value too large, rejected by a trigger...) raises a Lua error whose message is `the command failed with code <code>: <details>`. You can catch it with `pcall`.

When a script stops on an error, the command fails with `600`, `603` or `604`, and `response` holds the error message. For an `error(...)` raised by the script, it starts with the file and line:

```json
{"affectedRows":0,"code":603,"response":"validation.lua:24: invalid email for email:2"}
```

## JSON values

`zest.jget` and `zest.jset` read and change one field of a stored document. To work on a whole one, decode it into a table and encode it back:

```lua
zest.register_function("add_tag", function(key, tag)
    repeat
        local text = zest.get(key)
        local doc = zest.json_decode(text or '{"tags":[]}')
        doc.tags[#doc.tags + 1] = tag
        doc.updated = zest.now()
        local new = zest.json_encode(doc)
        local done = text and zest.cas(key, text, new) or not text and zest.setnx(key, new)
    until done -- false: another client changed the document meanwhile, start over
end)
```

- **`null` is `zest.null`**, since a field with `nil` does not exist in a Lua table. Compare with it: `if doc.email == zest.null then`. `zest.json_encode` writes `nil` alone as `null` too.
- **A table with the items 1 to n is an array, one with strings as keys is an object.** Another kind of key, or a `nil` in a list, is an error.
- **An empty table is an object, `{}`.** An array that was decoded stays one, even once emptied: for a new empty array, use `zest.json_decode("[]")`.
- **The fields are written in alphabetical order**, without spaces, so the same value always gives the same text.
- **Whole numbers stay integers** up to 64 bits, and become floats beyond. Infinite numbers, NaN, functions and strings that are not UTF-8 cannot be encoded.
- **At most 200 levels** of arrays and objects can be nested. The tables count in the [memory limit](#limits-and-sandbox).

## Triggers

| Trigger | Receives | Effect |
| --- | --- | --- |
| `before` `set` | `(key, value)` | Must return the value to store, the original or a changed one. Raising an error rejects the write with code `603`. |
| `before` `del` | `(key)` | Raising an error rejects the delete with code `603`. |
| `after` `set` | `(key, value)` | Runs once the final value is stored. |
| `after` `del` | `(key)` | Runs once the key is deleted. |
| `after` `expire` | `(key)` | Runs once the key has expired (see [expiries](#expiries)). |

Triggers run for these commands:

| Command | `before` | `after` |
| --- | --- | --- |
| `s`, `setex`, `setexat` | ✓ | ✓ |
| `setnx`, `cas`, `getset` | ✓ | ✓ |
| `jset`, `jdel`, `jincr` | ✓ (whole new document; may run again if another client changes the key meanwhile) | ✓ |
| `del`, `delif`, `getdel`, `take` | ✓ | ✓ |
| `setby` / `delby` | ✓ (once per row) | ✓ (once per row) |
| `multi` | ✓ (once per write, as for the command alone) | ✓ (once per write) |
| `zest.set`, `zest.del`, `zest.multi`... from a script | ✓ | ✓ |
| `incr` / `decr` | | ✓ (only `after`, since the value is computed under the shard lock) |
| `expire`, `expireat`, `persist`, `getex` | | |
| A key removed by its TTL | | ✓ (only the triggers of the event `expire`) |

Some behaviours to know:

- **When several triggers match a write**, they run in the order they were registered. Each `before` trigger receives the value returned by the previous one.
- **The value a `before` trigger returns is checked again** like any value: it must fit in `MaxValueSize`, and must be valid JSON when `jsonOnly` is enabled.
- **`setby` / `delby` write and log each key on its own while a trigger is loaded**, which is slower than one operation for all of them. They also do so once a replica or an observer has connected, for a user limited to a key prefix, and with a `lim`.
- **A trigger without `mode` and `pattern`** runs Lua on every write of its event.
- **Each write made by a trigger is logged in the WAL** as its own effect. When the WAL is replayed after a crash, the triggers are not run again.
- **An `after` trigger cannot undo the write.** If it fails, the command returns its error, but the write stays.
- **In a `multi`, the `before` triggers run before anything is checked or written.** An error rejects the whole transaction, but what a trigger wrote itself to other keys stays. An `after` trigger that fails only puts its error in the result of its command.
- **Triggers and `zest.call` that keep firing each other stop after 16 levels**, with code `604`. The count covers both: a function that calls another, whose write fires a trigger, is at level 3.

### Expiries

A trigger with `event = "expire"` runs when the TTL of a key ends, about 0.2 seconds after the date at most, unless other scripts keep the server busy:

```lua
zest.register_trigger{
    name = "session_end", phase = "after", event = "expire", mode = "sw", pattern = "session:",
    fn = function(key)
        zest.incr("stats:sessions:expired")
    end,
}
```

- **The value is already gone.** Keep what the trigger needs under another key, without a TTL, as [`reservations.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/reservations.lua) does. The key itself may exist again, if a client has just written it.
- **It runs once at most for each expiry.** A key that expires while the server is stopped, or just before it stops, runs nothing. When it matters, add a scheduled function that looks for what was missed.
- **No client waits for it.** An error only goes to the server log, and the next expiries still run their triggers.
- **It costs memory** while such a trigger is loaded: about 200 bytes per key that has a TTL, whatever its name, and the last `historySize` writes, as for an [`observe … on expire`](commands.md#observing-keys).

## Scheduled functions

```lua
zest.register_schedule("cleanup", 3600, function() -- every hour
    for _, key in ipairs(zest.keys("sw", "tmp:", 1000)) do
        zest.del(key)
    end
end)
```

- **The runs are at round dates**, within a second: a function runs when the number of seconds since the Unix epoch is a multiple of its period. `3600` runs at the start of every hour and `86400` at midnight UTC. So a restart or a reload does not delay the next run, but a run missed while the server is stopped is not made up for.
- **It is also a function like the others**: `call cleanup` runs it at once, and `script ls` lists it with the functions.
- **The scheduled functions and the `expire` triggers run one after the other**, on a single thread, each with the [limits](#limits-and-sandbox) of a command. One that takes 10 seconds delays the others, and a function still running at its next date skips it.
- **An error only goes to the server log**, and the function runs again at its next date.
- **A replica runs neither**: what they write on the primary reaches it like any other write.

## Limits and sandbox

- **What scripts can use:** `string` (without `string.dump`), `table`, `math` and `utf8`, plus the base functions. They have no `io`, `os`, `package`, `require`, `debug`, `coroutine`, `dofile`, `loadfile` or `collectgarbage`. `load` only accepts text, never bytecode.
- **Instructions:** each command may run about 20 million Lua instructions, shared by every function and trigger it runs, `zest.call` included. The steps of a pattern search (`string.find`, `string.match`, `string.gmatch`, `string.gsub`) count too.
- **Time:** each command may run scripts for 10 seconds, shared in the same way. The limit is checked every 1,000 instructions and at each `zest.*` call: a call that has started always ends.
- **Memory:** each server thread's Lua state may use 64 MB, the arguments of a `call` the value given to a trigger and the decoded JSON included.
- **What happens past a limit:** the script stops with code `604`, and `pcall` cannot go past the instruction and time limits. A `call` with about a million arguments or more fails with code `600`.
- **Global variables** are neither shared between server threads nor kept after a reload. Keep any state in the database.
- **A user limited to a [key prefix](configuration.md#limiting-a-user-to-a-key-prefix) keeps this limit** in the functions it calls: another key raises an error with code `301`. Triggers are not limited.
- **A procedure is not a transaction.** Each `zest.*` call is atomic on its own key, but another client can see the state between two calls, and an error or a crash leaves the writes already done. Group the writes that go together in one [`zest.multi`](#transactions).

## Transactions

`zest.multi` is the [`multi`](commands.md#transactions) command for scripts. It takes a list of commands, applied together or not at all:

```lua
zest.register_function("transfer", function(from, to, amount)
    repeat
        local a, b = zest.get(from), zest.get(to)
        local done = zest.multi({
            { "check", from, a },       -- still the values read above
            { "check", to, b },         -- with nil: the key does not exist
            { "set", from, tostring(a - amount) },
            { "set", to, tostring((b or 0) + amount) },
        })
    until done                          -- nil: another client changed one of them, start over
end)
```

| Command | Result |
| --- | --- |
| `{ "check", key, expected }` | `true`; without `expected`, or with `nil`, the key must not exist |
| `{ "set", key, value [, ttl] }` | `true` |
| `{ "getset", key, value [, ttl] }` | The value it replaced, or `nil` |
| `{ "setnx", key, value [, ttl] }` | `true`; the key must not exist |
| `{ "cas", key, expected, value }` | `true`; the key must hold `expected` |
| `{ "incr", key [, n] }` | The new value, a number |
| `{ "jset", key, pointer, json }` / `{ "jdel", key, pointer }` | `true` |
| `{ "jincr", key, pointer [, n] }` | The new value of the field, a number |
| `{ "expire", key, seconds }` / `{ "persist", key }` | `true` if the key exists |
| `{ "getex", key, seconds }` | The value, or `nil` |
| `{ "del", key }` | `true` if the key existed |
| `{ "getdel", key }` | The deleted value, or `nil` |
| `{ "delif", key, expected }` | `true`; the key must hold `expected` |

- It returns `nil` if a `check`, a `setnx`, a `cas` or a `delif` fails. Nothing was applied: read the values again and retry.
- Any other failure raises an error that names the command by its position, from 1. Nothing was applied, except when an `after` trigger fails: the writes then stay, as with `zest.set`.
- Keys and values are strings: convert a number with `tostring`.
- Only the commands of the list are grouped, not the rest of the script. A complete version is in [`bank.lua`](https://github.com/ZestDB-HQ/ZestDB/blob/main/examples/lua-scripts/bank.lua).

## Return codes

The full list is in [return codes](return-codes.md).

| Code | Name | When |
| ---: | --- | --- |
| 600 | `ScriptError` | Syntax error, invalid `register_*` call, a name already used by another script, or an error raised while running |
| 601 | `ScriptNotFound` | `script del` / `script reload` of an unknown script |
| 602 | `FunctionNotFound` | `call` of an unknown function |
| 603 | `TriggerRejected` | A `before` trigger refused the write |
| 604 | `ScriptLimitExceeded` | The instruction, time, memory or recursion limit was reached |
