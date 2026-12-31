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
- Client: zestdb-py 0.5.1 on Python 3.14. The time it takes to build the commands and decode the replies is part of the figures, so a single client does not show the limit of the server: in GET-HOT batches of 1,000, more than three quarters of the time is the client's.
- Server config: `CacheSize: 2000`, `FlushInterval: 10`, `fsyncOnWrite: false`, automatic archiving off.

**Outcome**: 0 errors across every run, and 0 lost increments.

Every script started on an empty database, after a pause to let the CPU cool down (before each command on 1 million keys): under a continuous load, this laptop slows down by 10 to 20%. The figures are the median of six runs, five for the single-key commands on 100,000 keys (each started at a different moment of the flush cycle), and a single run for those on 1 million keys. The last two tables come from a later version of the server than the others. A gap under 15% between two figures can be noise. Numbers depend on the hardware, so use them to compare runs, not as absolute figures.

### Single-key commands (`bench_kv.py`)

Throughput in ops/s, by batch size (commands per request).

The modes run one after the other, in the order of the table. Those that overwrite values, like JSET, JDEL and SETEXAT, leave dead data that the server [compacts](architecture.md#durability-and-background-maintenance) while the next ones run, without slowing them much.

The periodic flush (every 10 seconds here) paused every command while it wrote to the disk in the version measured here: under 0.5 s most of the time on 1 million keys, but up to 2.2 s. It no longer does, but these figures were not measured again. One such pause is enough to lower a figure that comes from a single run: without it, SETEX on 1 million keys runs at about 245k ops/s in batches of 1,000, not 159k.

**100,000 keys**

| Mode | 100 | 1,000 | 10,000 | 100,000 |
| --- | ---: | ---: | ---: | ---: |
| SET | 261k | 313k | 317k | 302k |
| GET | 254k | 280k | 256k | 243k |
| GET-HOT | 318k | 352k | 333k | 301k |
| GET-MISS | 319k | 351k | 327k | 285k |
| EXISTS | 340k | 409k | 412k | 395k |
| EXISTS-MISS | 355k | 425k | 419k | 413k |
| SETNX-NEW | 242k | 288k | 296k | 296k |
| SETNX-EXISTING | 318k | 386k | 391k | 368k |
| CHECK-MATCH | 299k | 350k | 363k | 345k |
| CHECK-MISMATCH | 305k | 357k | 369k | 346k |
| CHECK-ABSENT | 320k | 383k | 390k | 379k |
| CAS-MATCH | 201k | 242k | 248k | 247k |
| CAS-MISMATCH | 276k | 313k | 326k | 301k |
| GETSET | 208k | 234k | 235k | 220k |
| INCR-NEW | 236k | 284k | 293k | 285k |
| INCR-EXISTING | 233k | 278k | 289k | 282k |
| DECR | 227k | 269k | 272k | 287k |
| SET-JSON | 134k | 163k | 168k | 162k |
| JGET | 159k | 188k | 187k | 178k |
| JSET | 133k | 170k | 176k | 174k |
| JDEL | 154k | 189k | 201k | 201k |
| SETEX | 224k | 255k | 264k | 272k |
| SETEXAT | 216k | 266k | 283k | 284k |
| TTL | 344k | 382k | 425k | 398k |
| EXPIRE | 218k | 261k | 281k | 279k |
| EXPIREAT | 239k | 278k | 301k | 294k |
| PERSIST | 243k | 287k | 295k | 308k |
| DELIF-MISMATCH | 247k | 301k | 317k | 311k |
| DELIF-MATCH | 212k | 245k | 254k | 266k |
| GETDEL | 204k | 229k | 232k | 214k |
| DEL | 259k | 310k | 332k | 339k |
| DEL-MISS | 312k | 374k | 380k | 418k |

**1,000,000 keys**

| Mode | 100 | 1,000 | 10,000 | 100,000 | 250,000 |
| --- | ---: | ---: | ---: | ---: | ---: |
| SET | 257k | 312k | 312k | 298k | 293k |
| GET | 232k | 253k | 240k | 222k | 229k |
| GET-HOT | 306k | 322k | 321k | 285k | 286k |
| GET-MISS | 314k | 347k | 335k | 292k | 289k |
| EXISTS | 341k | 409k | 404k | 362k | 355k |
| EXISTS-MISS | 352k | 420k | 423k | 370k | 362k |
| SETNX-NEW | 235k | 281k | 289k | 283k | 284k |
| SETNX-EXISTING | 317k | 369k | 365k | 363k | 357k |
| CHECK-MATCH | 271k | 301k | 317k | 306k | 306k |
| CHECK-MISMATCH | 275k | 322k | 325k | 317k | 318k |
| CHECK-ABSENT | 299k | 385k | 386k | 374k | 370k |
| CAS-MATCH | 194k | 227k | 231k | 233k | 230k |
| CAS-MISMATCH | 251k | 289k | 296k | 282k | 274k |
| GETSET | 181k | 207k | 210k | 191k | 188k |
| INCR-NEW | 221k | 264k | 281k | 278k | 289k |
| INCR-EXISTING | 196k | 234k | 245k | 245k | 246k |
| DECR | 191k | 234k | 238k | 242k | 248k |
| SET-JSON | 127k | 155k | 156k | 159k | 156k |
| JGET | 120k | 177k | 183k | 159k | 171k |
| JSET | 118k | 149k | 154k | 150k | 150k |
| JDEL | 128k | 164k | 172k | 168k | 165k |
| SETEX | 198k | 159k | 245k | 260k | 254k |
| SETEXAT | 205k | 246k | 255k | 256k | 255k |
| TTL | 334k | 381k | 319k | 392k | 379k |
| EXPIRE | 224k | 250k | 273k | 267k | 261k |
| EXPIREAT | 232k | 282k | 288k | 285k | 280k |
| PERSIST | 240k | 284k | 301k | 304k | 304k |
| DELIF-MISMATCH | 256k | 299k | 306k | 309k | 310k |
| DELIF-MATCH | 203k | 246k | 251k | 257k | 255k |
| GETDEL | 196k | 183k | 233k | 186k | 185k |
| DEL | 250k | 310k | 317k | 318k | 323k |
| DEL-MISS | 317k | 377k | 397k | 393k | 380k |

**p99 latency per batch (ms), 1,000,000 keys**

| Mode | 100 | 1,000 | 10,000 | 100,000 | 250,000 |
| --- | ---: | ---: | ---: | ---: | ---: |
| SET | 0.5 | 4.0 | 67.1 | 282.7 | 711.7 |
| GET | 0.6 | 5.0 | 105.0 | 392.6 | 817.5 |
| GET-HOT | 0.4 | 4.1 | 63.8 | 258.0 | 630.1 |
| EXISTS | 0.4 | 3.5 | 64.1 | 242.2 | 598.5 |
| CAS-MATCH | 0.6 | 5.3 | 79.8 | 362.9 | 924.8 |
| INCR-EXISTING | 1.1 | 6.1 | 80.3 | 400.2 | 993.1 |
| JSET | 1.0 | 7.7 | 74.2 | 648.0 | 1,375.9 |
| DEL | 0.6 | 4.3 | 82.4 | 291.5 | 704.4 |

### Concurrent clients (`bench_concurrency.py`)

50,000 operations per client, batch 100. Throughput in ops/s, with the p99 latency per batch in parentheses.

| Clients | 80% GET / 20% SET | 20% GET / 80% SET | `incr` on 16 shared counters |
| ---: | ---: | ---: | ---: |
| 1 | 251k (0.7 ms) | 247k (0.5 ms) | 266k (0.6 ms) |
| 2 | 399k (0.6 ms) | 381k (0.8 ms) | 379k (0.7 ms) |
| 4 | 497k (1.2 ms) | 521k (1.1 ms) | 489k (1.2 ms) |
| 8 | 651k (1.8 ms) | 636k (1.8 ms) | 547k (2.2 ms) |
| 16 | 704k (4.3 ms) | 616k (5.0 ms) | 603k (4.7 ms) |

All three workloads finished with 0 errors and 0 lost increments.

### Pattern and archive commands (`bench_bulk.py`)

Run on 100,000 keys. Each scenario runs 5 times, except `delby`, `save` and `restore`, which run once.

| Scenario | Command | Rows | Median (ms) | p95 (ms) |
| --- | --- | ---: | ---: | ---: |
| count all | `count` | 100,000 | 0.76 | 0.96 |
| count prefix | `count sw bench_user:` | 50,000 | 0.53 | 0.76 |
| count regex | `count re bench_user:\d*8` | 10,000 | 11.55 | 18.58 |
| count rare prefix | `count sw bench_user:1234` | 6 | 0.49 | 0.71 |
| count no match | `count sw nothing:` | 0 | 0.42 | 0.48 |
| keys prefix, lim 100 | `keys sw bench_user: lim 100` | 100 | 0.60 | 0.70 |
| keys next page, lim 100 | `keys sw bench_user: lim 100 after bench_user:5` | 100 | 0.66 | 0.73 |
| keys all, lim 1000 | `keys lim 1000` | 1,000 | 1.89 | 2.24 |
| keys prefix, all | `keys sw bench_user:` | 50,000 | 16.12 | 17.29 |
| keys regex | `keys re bench_user:\d*8` | 10,000 | 13.24 | 14.65 |
| getby prefix, lim 100 | `gb sw bench_user: lim 100` | 100 | 0.66 | 0.87 |
| getby prefix, all | `gb sw bench_user:` | 50,000 | 42.17 | 45.56 |
| getby exact key | `gb eq bench_user:42` | 1 | 0.53 | 0.78 |
| getby contains | `gb ct :12` | 1,111 | 1.65 | 1.80 |
| getby suffix | `gb ew 99` | 1,000 | 1.40 | 1.67 |
| getby regex | `gb re bench_user:\d*8` | 10,000 | 16.78 | 17.50 |
| getby regex, no match | `gb re (a+)+$` | 0 | 4.91 | 5.15 |
| setby prefix, lim 1000 | `sb sw bench_order: "updated" lim 1000` | 1,000 | 3.02 | 3.88 |
| setby prefix, all | `sb sw bench_order: "updated"` | 50,000 | 6.33 | 10.50 |
| delby prefix, lim 1000 | `db sw bench_order: lim 1000` | 1,000 | 3.49 | — |
| delby prefix, all | `db sw bench_` | 99,000 | 64.65 | — |
| save | `save` | — | 259.07 | — |
| lsaves | `lsaves` | 1 | 0.16 | 0.21 |
| restore | `restore <archive>` | — | 365.83 | — |

### Other commands (`bench_server.py`)

Each scenario runs 20 times, except `script del`, which runs once. Most of the time of the short ones is the round trip to the server.

| Scenario | Median (ms) | p95 (ms) |
| --- | ---: | ---: |
| multi, 1,000 set | 3.39 | 4.56 |
| observe, 1,000 changes | 5.28 | 6.19 |
| info | 0.40 | 0.71 |
| help | 0.08 | 0.14 |
| gcfg | 0.06 | 0.15 |
| scfg | 2.69 | 3.79 |
| reload | 0.18 | 0.35 |
| flush | 0.51 | 80.69 |
| clients | 0.12 | 0.21 |
| clients kill | 0.10 | 0.14 |
| slowlog | 0.04 | 0.09 |
| slowlog clear | 0.04 | 0.08 |
| user add | 141.20 | 150.09 |
| user passwd | 142.81 | 179.59 |
| user role | 2.69 | 4.22 |
| user prefix | 2.84 | 3.67 |
| user ls | 0.09 | 0.20 |
| user del | 2.72 | 5.23 |
| script load | 0.29 | 0.47 |
| script reload | 0.14 | 0.26 |
| script ls | 0.06 | 0.17 |
| call, 1,000 in a batch | 3.15 | 5.20 |
| script del | 0.31 | — |

## Takeaways

**Single-key commands**

- **Use batches of about 1,000 commands.**
  - Going from 100 to 1,000 commands adds 15 to 20% of throughput for most commands. Larger batches give about the same.
  - Latency climbs fast: on 1 million keys, the p99 of a SET batch goes from 4 ms at 1,000 to 67 ms at 10,000 and 0.7 s at 250,000.
- **Commands that only read the index are the fastest**: `exists`, `ttl`, `setnx` on an existing key and `check … absent` run at 370-425k ops/s in batches of 1,000.
- **The cache makes a read 2.7 times as fast, but a single Python client hides most of it.** The server alone, sent requests built beforehand on one connection, runs 1.7 million GET-HOT per second, against 610,000 GET, which read the file, and 1.2 million GET-MISS, which only read the in-memory index. zestdb-py adds more than 2 µs to each read, so in these tables GET-HOT and GET-MISS are only 1.2 to 1.4 times as fast as GET.
- **Commands that work on JSON are the slowest**: `jget`, `jset`, `jdel` and a `set` of an object run at 150-200k ops/s in batches of 1,000 or 10,000. `getset` and `getdel`, which return the old value, run at 185-235k ops/s, and `incr` at 235-295k, whether the key exists or not.
- **Volume**: going from 100,000 to 1 million keys changes little, 5% for the median command in batches of 1,000 or 10,000.

**Concurrent clients**

- **Throughput grows up to 8 clients**, to 2.6 times that of one client (twice for `incr`), then levels off while latency keeps growing.
- **Read-heavy and write-heavy mixes run at the same speed up to 8 clients**, within 5%. With 16, the write-heavy one is 12% slower.
- **`incr` on shared counters grows more slowly from 4 clients**: 489k ops/s, then 603k with 16. Every atomic update of a key takes its shard's exclusive lock, so the 16 counters are updated at most 16 at a time. That is the cost of losing no increment.
- The Python clients run on the same cores as the server, so these figures measure the whole setup, not the server alone.

**Pattern commands**

- **Matching is done in memory.** Counting 100,000 keys takes less than 1 ms.
- **For `keys` and `getby`, the cost grows with the number of rows returned.** For 50,000 rows, `count` takes 0.5 ms, `keys` 16 ms, and `getby`, which also reads the values, 42 ms.
- **A regex costs about 20× a prefix** (`std::regex`): 12 ms against 0.5 ms for a `count`. The catastrophic-backtracking pattern `(a+)+$` takes 5 ms: it does not blow up.
- **A prefix or a page does not read the other keys**, because the index is [sorted by key](architecture.md#in-memory-index). On 1 million keys, against the hash table it replaced (median, ms):

    | Command | Hash table | Sorted index |
    | --- | ---: | ---: |
    | `count sw bench_user:1234` (111 rows) | 17 | 0.7 |
    | `keys sw bench_user: lim 100` | 26 | 0.7 |
    | `getby sw bench_user: lim 100` | 24 | 1.8 |
    | `count` | 18 | 4.3 |
    | `delby sw bench_` (999,000 rows) | 1,423 | 130 |

    A regex, or a `getby` that returns 500,000 rows, takes the same time with both.
- **Changing many keys**: `setby` takes 6 ms for 50,000 keys, and `delby` 65 ms for 99,000 keys, under 1 µs per key. With a `lim`, which writes each key on its own, they take 3 to 4 µs per key. Both also take longer once a replica or an `observe` has connected.
- **Archives**: on 100,000 keys, a `save` takes about 0.25 s, and a `restore` 0.4 s. A `save` takes longer just after many writes, because it also archives the old data that the compaction has not removed yet.

**Other commands**

- **`multi` costs no more than a batch**: 1,000 `set` applied together take 3 ms.
- **An observer keeps up**: 1,000 changes are written and received in 5 ms.
- **A Lua `call` costs ~3 µs** in a batch, for a function that returns its argument.
- **Changing the configuration or a user takes about 3 ms**, the write to `config.yaml` included. `user add` and `user passwd` take 0.14 s: they compute a [password hash](configuration.md#password-hashes) that is slow on purpose.
