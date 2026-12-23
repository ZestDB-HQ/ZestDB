# ZestDB Benchmarks

The scripts in [`benchmark/`](https://github.com/ZestDB-HQ/ZestDB/tree/main/benchmark) (Python 3.11+) measure a running ZestDB server through the official Python client, [zestdb-py](https://github.com/ZestDB-HQ/zestdb-py). Install it with `pip install -r benchmark/requirements.txt`.

- [Scripts](#scripts)
- [Running a full benchmark](#running-a-full-benchmark)
- [Results](#results)
  - [Single-key commands](#single-key-commands-bench_kvpy)
  - [Concurrent clients](#concurrent-clients-bench_concurrencypy)
  - [Pattern and archive commands](#pattern-and-archive-commands-bench_bulkpy)
  - [Other commands](#other-commands-bench_serverpy)
- [Takeaways](#takeaways)

## Scripts

| Script | Measures |
| --- | --- |
| `bench_kv.py` | Throughput and latency (avg, median, p95, p99) per batch and per command of every command that works on one key, for several volumes and batch sizes. |
| `bench_bulk.py` | Latency of `count`, `keys`, `getby`, `setby` and `delby` for each mode (`sw`, `eq`, `ct`, `ew`, `re`) and with `lim`, over a populated database. With `--archive`, it also measures `save`, `lsaves` and `restore`. |
| `bench_concurrency.py` | Aggregate throughput with 1 to N clients in parallel (one process each). The workload is either a GET/SET mix (`--workload getset`) or every client incrementing the same counters (`--workload incr`). |
| `bench_server.py` | Latency of the other commands: `multi`, `observe`, `call`, and the administration (`info`, configuration, connections, slow commands, users, scripts). Needs an admin user. |
| `common.py` | Shared options, connection, measurement and statistics. |

`bench_kv.py` runs these modes in order, each on the state the previous ones left. Pass `--modes set,get,incr-new` to run only some of them.

| Mode | Call | Case | Expected result |
| --- | --- | --- | ---: |
| `set` | `set(k, "v")` | new key | `None` |
| `get` / `get-miss` | `get(k)` | key present / absent | the value / `None` |
| `get-hot` | `get(k)` | as many reads as `get`, cycling over 1% of the keys (the case a cache is for) | the value |
| `exists` / `exists-miss` | `exists(k)` | key present / absent | `True` / `False` |
| `setnx-new` / `setnx-existing` | `setnx(k, "v")` | key absent / present | `True` / `False` |
| `check-match` / `check-mismatch` / `check-absent` | `check(k, "v")`, `check(k, "x")`, `check(k, None)` | value equal / different / key absent | `True` / `False` / `True` |
| `cas-match` / `cas-mismatch` | `cas(k, "v", "w")` | value equal / different | `True` / `False` |
| `getset` | `getset(k, "v")` | key present | the previous value |
| `incr-new` / `incr-existing` / `decr` | `incr(k)`, `incr(k, 5)`, `decr(k)` | key absent / present | `1` / `6` / `5` |
| `set-json` | `set(k, {...})` | new key, with a small JSON object | `None` |
| `jget` / `jset` / `jdel` | `jget(k, "/address/city")`, `jset(k, "/address/city", "Lyon")`, `jdel(k, "/address/city")` | key present, on the values of `set-json` | `"Paris"` / `True` / `True` |
| `setex` / `setexat` | `set(k, "v", ttl=3600)`, `set(k, "v", expire_at=...)` | new key / key present | `None` |
| `ttl` / `expire` / `expireat` / `persist` | `ttl(k)`, `expire(k, 3600)`, `expireat(k, ...)`, `persist(k)` | key present | the TTL / `True` / `True` / `True` |
| `delif-mismatch` / `delif-match` | `delete_if(k, "x")`, `delete_if(k, "v")` | value different / equal | `False` / `True` |
| `getdel` | `getdel(k)` | key present | the value |
| `del` / `del-miss` | `delete(k)` | key present / absent | `True` / `False` |

The commands of a batch go through one pipeline (`client.pipeline()`), sent in one frame. A command counts as an error when it fails or its result differs from the expected one, so the refusals above (`False`, `None`) are not errors. With `--workload incr`, `bench_concurrency.py` also checks that no increment was lost: the `lost` column must stay at `0`.

Options of each script:

| Script | Option | Default | Meaning |
| --- | --- | --- | --- |
| `bench_kv.py` | `--entries` | `100000,1000000` | Comma-separated numbers of keys |
| | `--batches` | `1,100,1000,10000,100000,250000` | Comma-separated batch sizes (commands per request) |
| | `--modes` | all, in the order of the table above | Comma-separated modes to run |
| | `--prefix` | `tk_` | Key prefix |
| | `--cleanup` | off | Delete the benchmark keys at the end |
| `bench_bulk.py` | `--entries` | `100000` | Keys to populate |
| | `--repeat` | `5` | Runs per scenario (`delby`, `save` and `restore` run once) |
| | `--archive` | off | Also measure `save`, `lsaves` and `restore` |
| `bench_server.py` | `--repeat` | `20` | Runs per scenario (`script del` runs once) |
| `bench_concurrency.py` | `--clients` | `1,2,4,8,16` | Comma-separated client counts |
| | `--ops` | `50000` | Operations per client |
| | `--batch` | `100` | Commands per request |
| | `--workload` | `getset` | `getset` or `incr` |
| | `--read-pct` | `80` | `getset` only: percentage of GETs, the rest are SETs |
| | `--hot-keys` | `16` | `incr` only: number of shared counters |

Every script also accepts these options:

- `--host` and `--port`;
- `--user` and `--password` (default `bob` / `bob`);
- `--ssl`, to connect over TLS to a server started with `useSSL: true`. The certificate is not verified, so a self-signed `cert.pem` works as is;
- `--json <file>`, to save the results for comparison.

The scripts write keys under these prefixes:

| Prefix | Script | Cleanup |
| --- | --- | --- |
| `tk_` | `bench_kv.py` | removed with `--cleanup` |
| `bench_user:` and `bench_order:` | `bench_bulk.py` | removed at the end |
| `bench_conc_` | `bench_concurrency.py` | removed at the end |
| `bench_srv:` | `bench_server.py` | removed at the end |

Run the scripts on a test database: the default `bench_kv.py` run writes 1 million keys, and `bench_bulk.py --archive` replaces the database with the archive it just took. `bench_server.py` adds users (`bench_0`, `bench_1`...) and a script to the server, then removes them; its `reload` applies the current `config.yaml`, and `slowlog clear` empties the list of slow commands.

## Running a full benchmark

Build in Release, then start a fresh server in another terminal. Make sure no other `zestdb` process is running.

```bash
cmake -S . -B build/Release -DCMAKE_BUILD_TYPE=Release && cmake --build build/Release -j
```
```bash
./bin/zestdb
```

Then run the scripts from the repository root. Data left by an earlier script, even deleted, slows down `save`: for comparable figures, start each script on an empty database, and let a laptop cool down between two scripts. `bench_server.py` goes last: once it has opened an `observe`, the server logs each write of a `setby` or `delby` separately until it restarts, which slows the other scripts down.

```bash
pip install -r benchmark/requirements.txt
```

```bash
mkdir -p benchmark/results
```
```bash
python3 benchmark/bench_kv.py --batches 100,1000,10000,100000,250000 --cleanup --json benchmark/results/bench_kv.json
```
```bash
python3 benchmark/bench_concurrency.py --json benchmark/results/conc_read80.json
```
```bash
python3 benchmark/bench_concurrency.py --read-pct 20 --json benchmark/results/conc_read20.json
```
```bash
python3 benchmark/bench_concurrency.py --workload incr --json benchmark/results/conc_incr.json
```
```bash
python3 benchmark/bench_bulk.py --entries 100000 --archive --json benchmark/results/bulk.json
```
```bash
python3 benchmark/bench_server.py --json benchmark/results/server.json
```

The per-command statistics are visible on `http://localhost:1237` while the scripts run.

## Results

**Setup**

- December 2026, on a laptop: Intel Core i5-1335U (12 threads), client and server on the same machine (WSL2 Ubuntu, localhost).
- Client: zestdb-py 0.5.1 on Python 3.14. The time it takes to build the commands and decode the replies is part of the figures, so a single client does not show the limit of the server: in GET-HOT batches of 1,000, about 2.4 of the 3.1 µs per command are the client's.
- Server config: `CacheSize: 2000`, `FlushInterval: 10`, `fsyncOnWrite: false`, automatic archiving off.

**Outcome**: 0 errors across every run, and 0 lost increments.

Every script started on an empty database, after a pause to let the CPU cool down (before each command on 1 million keys): under a continuous load, this laptop slows down by 10 to 20%. The figures are the median of six runs, five for the single-key commands on 100,000 keys, and a single run for those on 1 million keys. A gap under 15% between two figures can be noise. Numbers depend on the hardware, so use them to compare runs, not as absolute figures.

### Single-key commands (`bench_kv.py`)

Throughput in ops/s, by batch size (commands per request).

The modes run one after the other, in the order of the table. Those that overwrite values, like JSET, JDEL and SETEXAT, leave dead data that the server [compacts](architecture.md#durability-and-background-maintenance) while the next ones run. SETEX, SETEXAT, EXPIRE and PERSIST therefore look slower than they are, up to twice as slow on 1 million keys: without this dead data, `expire` runs at about 275k ops/s and `setex` at about 250k in batches of 1,000.

**100,000 keys**

| Mode | 100 | 1,000 | 10,000 | 100,000 |
| --- | ---: | ---: | ---: | ---: |
| SET | 238k | 294k | 289k | 278k |
| GET | 222k | 254k | 221k | 223k |
| GET-HOT | 284k | 322k | 310k | 281k |
| GET-MISS | 283k | 321k | 276k | 262k |
| EXISTS | 309k | 390k | 347k | 367k |
| EXISTS-MISS | 324k | 400k | 371k | 385k |
| SETNX-NEW | 211k | 267k | 274k | 273k |
| SETNX-EXISTING | 293k | 365k | 364k | 340k |
| CHECK-MATCH | 255k | 323k | 328k | 313k |
| CHECK-MISMATCH | 269k | 329k | 333k | 322k |
| CHECK-ABSENT | 276k | 348k | 357k | 352k |
| CAS-MATCH | 178k | 218k | 226k | 223k |
| CAS-MISMATCH | 237k | 297k | 306k | 287k |
| GETSET | 181k | 217k | 218k | 200k |
| INCR-NEW | 210k | 266k | 271k | 265k |
| INCR-EXISTING | 209k | 258k | 269k | 265k |
| DECR | 201k | 246k | 256k | 264k |
| SET-JSON | 121k | 154k | 157k | 152k |
| JGET | 144k | 171k | 171k | 162k |
| JSET | 106k | 146k | 147k | 155k |
| JDEL | 113k | 175k | 160k | 186k |
| SETEX | 161k | 194k | 203k | 199k |
| SETEXAT | 167k | 248k | 234k | 263k |
| TTL | 288k | 387k | 379k | 372k |
| EXPIRE | 163k | 169k | 181k | 210k |
| EXPIREAT | 198k | 258k | 268k | 271k |
| PERSIST | 196k | 232k | 234k | 227k |
| DELIF-MISMATCH | 231k | 279k | 296k | 286k |
| DELIF-MATCH | 172k | 191k | 246k | 237k |
| GETDEL | 170k | 212k | 185k | 192k |
| DEL | 205k | 266k | 307k | 313k |
| DEL-MISS | 262k | 333k | 352k | 346k |

**1,000,000 keys**

| Mode | 100 | 1,000 | 10,000 | 100,000 | 250,000 |
| --- | ---: | ---: | ---: | ---: | ---: |
| SET | 232k | 291k | 287k | 284k | 281k |
| GET | 204k | 234k | 223k | 213k | 216k |
| GET-HOT | 274k | 307k | 301k | 269k | 267k |
| GET-MISS | 274k | 314k | 304k | 275k | 265k |
| EXISTS | 307k | 372k | 363k | 342k | 353k |
| EXISTS-MISS | 322k | 388k | 350k | 351k | 350k |
| SETNX-NEW | 205k | 257k | 268k | 261k | 258k |
| SETNX-EXISTING | 287k | 340k | 353k | 343k | 341k |
| CHECK-MATCH | 233k | 281k | 294k | 286k | 287k |
| CHECK-MISMATCH | 240k | 296k | 303k | 293k | 296k |
| CHECK-ABSENT | 278k | 352k | 348k | 345k | 354k |
| CAS-MATCH | 167k | 211k | 221k | 215k | 214k |
| CAS-MISMATCH | 213k | 257k | 264k | 255k | 267k |
| GETSET | 149k | 177k | 183k | 177k | 169k |
| INCR-NEW | 178k | 218k | 219k | 248k | 258k |
| INCR-EXISTING | 171k | 205k | 204k | 212k | 233k |
| DECR | 175k | 213k | 225k | 218k | 225k |
| SET-JSON | 117k | 141k | 155k | 150k | 148k |
| JGET | 133k | 166k | 170k | 157k | 159k |
| JSET | 109k | 136k | 145k | 143k | 144k |
| JDEL | 110k | 130k | 135k | 147k | 145k |
| SETEX | 165k | 147k | 226k | 121k | 221k |
| SETEXAT | 171k | 120k | 173k | 245k | 245k |
| TTL | 288k | 346k | 363k | 389k | 328k |
| EXPIRE | 196k | 231k | 256k | 257k | 254k |
| EXPIREAT | 205k | 255k | 269k | 269k | 262k |
| PERSIST | 212k | 266k | 284k | 288k | 279k |
| DELIF-MISMATCH | 231k | 274k | 294k | 294k | 286k |
| DELIF-MATCH | 183k | 227k | 240k | 240k | 234k |
| GETDEL | 174k | 209k | 215k | 194k | 192k |
| DEL | 225k | 278k | 294k | 299k | 291k |
| DEL-MISS | 287k | 353k | 335k | 360k | 358k |

**p99 latency per batch (ms), 1,000,000 keys**

| Mode | 100 | 1,000 | 10,000 | 100,000 | 250,000 |
| --- | ---: | ---: | ---: | ---: | ---: |
| SET | 0.7 | 4.4 | 73.8 | 296.1 | 733.2 |
| GET | 0.8 | 5.4 | 96.4 | 442.1 | 863.3 |
| GET-HOT | 0.6 | 4.2 | 71.5 | 287.9 | 668.1 |
| EXISTS | 0.5 | 4.0 | 63.8 | 246.3 | 563.4 |
| CAS-MATCH | 0.9 | 5.8 | 42.8 | 409.2 | 997.8 |
| INCR-EXISTING | 0.9 | 5.7 | 152.5 | 504.3 | 964.3 |
| JSET | 1.2 | 7.8 | 122.8 | 592.6 | 1,437.4 |
| DEL | 0.7 | 4.7 | 77.1 | 316.3 | 791.0 |

### Concurrent clients (`bench_concurrency.py`)

50,000 operations per client, batch 100. Throughput in ops/s, with the p99 latency per batch in parentheses.

| Clients | 80% GET / 20% SET | 20% GET / 80% SET | `incr` on 16 shared counters |
| ---: | ---: | ---: | ---: |
| 1 | 223k (0.8 ms) | 222k (0.7 ms) | 244k (0.7 ms) |
| 2 | 368k (0.8 ms) | 354k (0.9 ms) | 376k (0.9 ms) |
| 4 | 462k (1.3 ms) | 484k (1.2 ms) | 463k (1.4 ms) |
| 8 | 596k (1.9 ms) | 596k (1.9 ms) | 497k (4.9 ms) |
| 16 | 648k (4.7 ms) | 550k (9.8 ms) | 555k (6.3 ms) |

All three workloads finished with 0 errors and 0 lost increments.

### Pattern and archive commands (`bench_bulk.py`)

Run on 100,000 keys. Each scenario runs 5 times, except `delby`, `save` and `restore`, which run once.

| Scenario | Command | Rows | Median (ms) | p95 (ms) |
| --- | --- | ---: | ---: | ---: |
| count all | `count` | 100,000 | 0.79 | 0.92 |
| count prefix | `count sw bench_user:` | 50,000 | 0.51 | 0.60 |
| count regex | `count re bench_user:\d*8` | 10,000 | 10.13 | 16.55 |
| count rare prefix | `count sw bench_user:1234` | 6 | 0.47 | 0.54 |
| count no match | `count sw nothing:` | 0 | 0.46 | 0.55 |
| keys prefix, lim 100 | `keys sw bench_user: lim 100` | 100 | 0.62 | 0.74 |
| keys next page, lim 100 | `keys sw bench_user: lim 100 after bench_user:5` | 100 | 0.60 | 0.68 |
| keys all, lim 1000 | `keys lim 1000` | 1,000 | 2.10 | 2.43 |
| keys prefix, all | `keys sw bench_user:` | 50,000 | 22.12 | 43.14 |
| keys regex | `keys re bench_user:\d*8` | 10,000 | 12.67 | 16.56 |
| getby prefix, lim 100 | `gb sw bench_user: lim 100` | 100 | 0.72 | 0.87 |
| getby prefix, all | `gb sw bench_user:` | 50,000 | 44.79 | 46.36 |
| getby exact key | `gb eq bench_user:42` | 1 | 0.56 | 0.77 |
| getby contains | `gb ct :12` | 1,111 | 1.72 | 1.90 |
| getby suffix | `gb ew 99` | 1,000 | 1.46 | 1.64 |
| getby regex | `gb re bench_user:\d*8` | 10,000 | 16.34 | 18.02 |
| getby regex, no match | `gb re (a+)+$` | 0 | 1.97 | 2.21 |
| setby prefix, lim 1000 | `sb sw bench_order: "updated" lim 1000` | 1,000 | 2.75 | 3.68 |
| setby prefix, all | `sb sw bench_order: "updated"` | 50,000 | 5.85 | 12.02 |
| delby prefix, lim 1000 | `db sw bench_order: lim 1000` | 1,000 | 3.13 | — |
| delby prefix, all | `db sw bench_` | 99,000 | 72.81 | — |
| save | `save` | — | 217.90 | — |
| lsaves | `lsaves` | 1 | 0.06 | 0.19 |
| restore | `restore <archive>` | — | 221.95 | — |

### Other commands (`bench_server.py`)

Each scenario runs 20 times, except `script del`, which runs once. Most of the time of the short ones is the round trip to the server.

| Scenario | Median (ms) | p95 (ms) |
| --- | ---: | ---: |
| multi, 1,000 set | 3.33 | 4.96 |
| observe, 1,000 changes | 5.31 | 6.91 |
| info | 0.34 | 0.63 |
| help | 0.08 | 0.13 |
| gcfg | 0.06 | 0.13 |
| scfg | 0.20 | 0.64 |
| reload | 0.16 | 0.29 |
| flush | 0.38 | 31.66 |
| clients | 0.11 | 0.20 |
| clients kill | 0.09 | 0.13 |
| slowlog | 0.04 | 0.09 |
| slowlog clear | 0.04 | 0.09 |
| user add | 0.24 | 0.48 |
| user passwd | 0.31 | 0.41 |
| user role | 0.25 | 0.40 |
| user prefix | 0.30 | 0.43 |
| user ls | 0.09 | 0.18 |
| user del | 0.24 | 0.50 |
| script load | 0.22 | 0.33 |
| script reload | 0.12 | 0.26 |
| script ls | 0.05 | 0.14 |
| call, 1,000 in a batch | 2.93 | 3.30 |
| script del | 0.21 | — |

## Takeaways

**Single-key commands**

- **Use batches of about 1,000 commands.**
  - Going from 100 to 1,000 commands adds 15 to 25% of throughput for most commands. Larger batches give about the same.
  - Latency climbs fast: on 1 million keys, the p99 of a SET batch goes from 4 ms at 1,000 to 74 ms at 10,000 and 0.7 s at 250,000.
- **Commands that only read the index are the fastest**: `exists`, `ttl`, `setnx` on an existing key and `check … absent` run at 350-380k ops/s in batches of 10,000.
- **The cache makes a read 2.7 times as fast, but a single Python client hides most of it.** The server alone, sent requests built beforehand on one connection, runs 1.7 million GET-HOT per second, against 610,000 GET, which read the file, and 1.2 million GET-MISS, which only read the in-memory index. zestdb-py adds about 2.4 µs to each read, so in these tables GET-HOT and GET-MISS are only 1.2 to 1.4 times as fast as GET.
- **Commands that work on JSON are the slowest**: `jget`, `jset`, `jdel` and a `set` of an object run at 130-175k ops/s in batches of 1,000 or 10,000. `getset` and `getdel`, which return the old value, run at 175-220k ops/s, and `incr` at 205-270k, whether the key exists or not.
- **Volume**: going from 100,000 to 1 million keys changes little, 3% for the median command in batches of 1,000 or 10,000.

**Concurrent clients**

- **Throughput grows up to 8 clients**, to 2.7 times that of one client (twice for `incr`), then levels off while latency keeps growing.
- **Read-heavy and write-heavy mixes run at the same speed up to 8 clients**, within 5%. With 16, the write-heavy one is 15% slower and its p99 is twice as high.
- **`incr` on shared counters grows more slowly from 4 clients**: 463k ops/s, then 555k with 16. Every atomic update of a key takes its shard's exclusive lock, so the 16 counters are updated at most 16 at a time. That is the cost of losing no increment.
- The Python clients run on the same cores as the server, so these figures measure the whole setup, not the server alone.

**Pattern commands**

- **Matching is done in memory.** Counting 100,000 keys takes less than 1 ms.
- **For `keys` and `getby`, the cost grows with the number of rows returned.** For 50,000 rows, `count` takes 0.5 ms, `keys` 22 ms, and `getby`, which also reads the values, 45 ms.
- **A regex costs about 20× a prefix** (`std::regex`): 10 ms against 0.5 ms for a `count`. The catastrophic-backtracking pattern `(a+)+$` takes 2 ms: it does not blow up.
- **A prefix or a page does not read the other keys**, because the index is [sorted by key](architecture.md#in-memory-index). On 1 million keys, against the hash table it replaced (median, ms):

    | Command | Hash table | Sorted index |
    | --- | ---: | ---: |
    | `count sw bench_user:1234` (111 rows) | 17 | 0.7 |
    | `keys sw bench_user: lim 100` | 26 | 0.7 |
    | `getby sw bench_user: lim 100` | 24 | 1.8 |
    | `count` | 18 | 4.3 |
    | `delby sw bench_` (999,000 rows) | 1,423 | 130 |

    A regex, or a `getby` that returns 500,000 rows, takes the same time with both.
- **Changing many keys**: `setby` takes 6 ms for 50,000 keys, and `delby` 73 ms for 99,000 keys, under 1 µs per key. Both take longer once a replica or an `observe` has connected.
- **Archives**: a `save` or a `restore` of 100,000 keys takes ~0.2 s. A `save` takes longer just after many writes, because it also archives the old data that the compaction has not removed yet.

**Other commands**

- **`multi` costs no more than a batch**: 1,000 `set` applied together take 3 ms.
- **An observer keeps up**: 1,000 changes are written and received in 5 ms.
- **A Lua `call` costs ~3 µs** in a batch, for a function that returns its argument.
- **Changing the configuration or a user takes less than 1 ms**, the write to `config.yaml` included.
