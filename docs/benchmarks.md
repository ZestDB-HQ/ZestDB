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

Then run the scripts from the repository root. `bench_server.py` goes last: once it has opened an `observe`, the server logs each write of a `setby` or `delby` separately until it restarts, which slows the other scripts down.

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
- Client: zestdb-py 0.5.0 on Python 3.14. The time it takes to build the commands and decode the replies is part of the figures, so a single client does not show the limit of the server.
- Server config: `CacheSize: 2000`, `FlushInterval: 10`, `fsyncOnWrite: false`, automatic archiving off.

**Outcome**: 0 errors across every run, and 0 lost increments.

Each benchmark ran once, except the concurrent clients: the median of three runs. Two runs of `bench_kv.py` typically differ by 10%, and by more than 25% for one figure in ten. Numbers depend on the hardware, so use them to compare runs, not as absolute figures.

### Single-key commands (`bench_kv.py`)

Throughput in ops/s, by batch size (commands per request).

**100,000 keys**

| Mode | 100 | 1,000 | 10,000 | 100,000 |
| --- | ---: | ---: | ---: | ---: |
| SET | 162k | 230k | 243k | 96k |
| GET | 79k | 109k | 110k | 44k |
| GET-HOT | 141k | 137k | 124k | 73k |
| GET-MISS | 211k | 238k | 205k | 134k |
| EXISTS | 241k | 253k | 305k | 155k |
| EXISTS-MISS | 250k | 276k | 327k | 99k |
| SETNX-NEW | 130k | 191k | 209k | 149k |
| SETNX-EXISTING | 190k | 280k | 297k | 192k |
| CHECK-MATCH | 186k | 217k | 241k | 155k |
| CHECK-MISMATCH | 173k | 232k | 175k | 177k |
| CHECK-ABSENT | 178k | 251k | 281k | 170k |
| CAS-MATCH | 99k | 168k | 172k | 133k |
| CAS-MISMATCH | 143k | 224k | 202k | 159k |
| GETSET | 79k | 121k | 101k | 63k |
| INCR-NEW | 147k | 212k | 141k | 102k |
| INCR-EXISTING | 101k | 140k | 145k | 89k |
| DECR | 107k | 130k | 147k | 85k |
| SET-JSON | 88k | 106k | 119k | 97k |
| JGET | 81k | 107k | 87k | 53k |
| JSET | 89k | 87k | 112k | 94k |
| JDEL | 90k | 65k | 104k | 93k |
| SETEX | 100k | 162k | 165k | 87k |
| SETEXAT | 56k | 148k | 208k | 122k |
| TTL | 231k | 280k | 235k | 200k |
| EXPIRE | 76k | 157k | 218k | 160k |
| EXPIREAT | 82k | 196k | 172k | 161k |
| PERSIST | 128k | 186k | 227k | 160k |
| DELIF-MISMATCH | 140k | 187k | 123k | 156k |
| DELIF-MATCH | 110k | 99k | 131k | 133k |
| GETDEL | 81k | 82k | 88k | 57k |
| DEL | 150k | 224k | 138k | 180k |
| DEL-MISS | 192k | 233k | 202k | 202k |

**1,000,000 keys**

| Mode | 100 | 1,000 | 10,000 | 100,000 | 250,000 |
| --- | ---: | ---: | ---: | ---: | ---: |
| SET | 174k | 178k | 192k | 161k | 84k |
| GET | 81k | 100k | 107k | 92k | 56k |
| GET-HOT | 114k | 117k | 134k | 148k | 58k |
| GET-MISS | 168k | 187k | 199k | 159k | 84k |
| EXISTS | 214k | 245k | 279k | 192k | 102k |
| EXISTS-MISS | 207k | 254k | 271k | 113k | 67k |
| SETNX-NEW | 114k | 163k | 202k | 143k | 98k |
| SETNX-EXISTING | 180k | 248k | 254k | 176k | 113k |
| CHECK-MATCH | 127k | 142k | 176k | 130k | 94k |
| CHECK-MISMATCH | 130k | 155k | 185k | 135k | 97k |
| CHECK-ABSENT | 195k | 234k | 246k | 173k | 105k |
| CAS-MATCH | 102k | 120k | 152k | 107k | 80k |
| CAS-MISMATCH | 134k | 127k | 187k | 129k | 82k |
| GETSET | 67k | 69k | 75k | 71k | 50k |
| INCR-NEW | 104k | 169k | 192k | 103k | 59k |
| INCR-EXISTING | 90k | 114k | 137k | 75k | 49k |
| DECR | 90k | 104k | 112k | 80k | 50k |
| SET-JSON | 75k | 81k | 119k | 98k | 65k |
| JGET | 71k | 87k | 112k | 42k | 46k |
| JSET | 50k | 69k | 74k | 57k | 60k |
| JDEL | 47k | 59k | 52k | 54k | 48k |
| SETEX | 138k | 108k | 168k | 133k | 94k |
| SETEXAT | 146k | 148k | 179k | 128k | 92k |
| TTL | 235k | 241k | 275k | 186k | 98k |
| EXPIRE | 146k | 164k | 190k | 144k | 77k |
| EXPIREAT | 147k | 171k | 192k | 146k | 88k |
| PERSIST | 148k | 160k | 202k | 146k | 93k |
| DELIF-MISMATCH | 138k | 154k | 166k | 121k | 87k |
| DELIF-MATCH | 108k | 127k | 135k | 116k | 74k |
| GETDEL | 81k | 86k | 101k | 65k | 46k |
| DEL | 159k | 192k | 202k | 168k | 108k |
| DEL-MISS | 192k | 220k | 220k | 167k | 116k |

**p99 latency per batch (ms), 1,000,000 keys**

| Mode | 100 | 1,000 | 10,000 | 100,000 | 250,000 |
| --- | ---: | ---: | ---: | ---: | ---: |
| SET | 1.2 | 26.1 | 128.0 | 866.9 | 3,019.5 |
| GET | 3.2 | 14.2 | 163.3 | 1,238.5 | 4,414.6 |
| GET-HOT | 2.2 | 13.2 | 125.8 | 620.9 | 4,393.6 |
| EXISTS | 1.1 | 5.7 | 78.6 | 492.3 | 2,287.2 |
| CAS-MATCH | 2.1 | 29.1 | 101.7 | 926.1 | 3,056.9 |
| INCR-EXISTING | 2.7 | 55.6 | 142.2 | 1,577.3 | 5,187.0 |
| JSET | 6.1 | 29.1 | 546.3 | 2,036.1 | 4,076.2 |
| DEL | 1.7 | 7.8 | 114.9 | 595.0 | 2,203.9 |

### Concurrent clients (`bench_concurrency.py`)

50,000 operations per client, batch 100. Throughput in ops/s, with the p99 latency per batch in parentheses.

| Clients | 80% GET / 20% SET | 20% GET / 80% SET | `incr` on 16 shared counters |
| ---: | ---: | ---: | ---: |
| 1 | 92k (3.1 ms) | 126k (1.6 ms) | 123k (6.0 ms) |
| 2 | 168k (2.5 ms) | 225k (2.0 ms) | 184k (3.0 ms) |
| 4 | 178k (5.4 ms) | 244k (11.4 ms) | 239k (3.3 ms) |
| 8 | 306k (4.8 ms) | 348k (10.2 ms) | 253k (7.5 ms) |
| 16 | 310k (10.3 ms) | 341k (9.5 ms) | 281k (11.8 ms) |

All three workloads finished with 0 errors and 0 lost increments.

### Pattern and archive commands (`bench_bulk.py`)

Run on 100,000 keys. Each scenario runs 5 times, except `delby`, `save` and `restore`, which run once.

| Scenario | Command | Rows | Median (ms) | p95 (ms) |
| --- | --- | ---: | ---: | ---: |
| count all | `count` | 100,000 | 0.67 | 1.37 |
| count prefix | `count sw bench_user:` | 50,000 | 0.60 | 0.87 |
| count regex | `count re bench_user:\d*8` | 10,000 | 11.39 | 19.46 |
| count rare prefix | `count sw bench_user:1234` | 6 | 0.55 | 0.73 |
| count no match | `count sw nothing:` | 0 | 0.45 | 0.58 |
| keys prefix, lim 100 | `keys sw bench_user: lim 100` | 100 | 0.62 | 2.25 |
| keys next page, lim 100 | `keys sw bench_user: lim 100 after bench_user:5` | 100 | 0.65 | 0.86 |
| keys all, lim 1000 | `keys lim 1000` | 1,000 | 2.24 | 2.97 |
| keys prefix, all | `keys sw bench_user:` | 50,000 | 26.45 | 29.14 |
| keys regex | `keys re bench_user:\d*8` | 10,000 | 15.26 | 15.34 |
| getby prefix, lim 100 | `gb sw bench_user: lim 100` | 100 | 1.19 | 1.62 |
| getby prefix, all | `gb sw bench_user:` | 50,000 | 191.82 | 240.38 |
| getby exact key | `gb eq bench_user:42` | 1 | 0.51 | 1.12 |
| getby contains | `gb ct :12` | 1,111 | 6.09 | 6.21 |
| getby suffix | `gb ew 99` | 1,000 | 4.36 | 5.18 |
| getby regex | `gb re bench_user:\d*8` | 10,000 | 45.08 | 49.40 |
| getby regex, no match | `gb re (a+)+$` | 0 | 2.77 | 3.27 |
| setby prefix, lim 1000 | `sb sw bench_order: "updated" lim 1000` | 1,000 | 4.12 | 6.74 |
| setby prefix, all | `sb sw bench_order: "updated"` | 50,000 | 13.21 | 16.10 |
| delby prefix, lim 1000 | `db sw bench_order: lim 1000` | 1,000 | 6.76 | — |
| delby prefix, all | `db sw bench_` | 99,000 | 89.92 | — |
| save | `save` | — | 4,275.39 | — |
| lsaves | `lsaves` | 1 | 0.27 | 0.31 |
| restore | `restore <archive>` | — | 388.47 | — |

### Other commands (`bench_server.py`)

Each scenario runs 20 times, except `script del`, which runs once. Most of the time of the short ones is the round trip to the server.

| Scenario | Median (ms) | p95 (ms) |
| --- | ---: | ---: |
| multi, 1,000 set | 4.12 | 5.77 |
| observe, 1,000 changes | 9.54 | 11.98 |
| info | 0.45 | 4.13 |
| help | 0.12 | 0.63 |
| gcfg | 0.18 | 0.50 |
| scfg | 0.31 | 3.90 |
| reload | 0.18 | 0.43 |
| flush | 0.55 | 46.31 |
| clients | 0.20 | 0.46 |
| clients kill | 0.16 | 0.37 |
| slowlog | 0.37 | 0.52 |
| slowlog clear | 0.05 | 0.15 |
| user add | 0.34 | 2.02 |
| user passwd | 0.38 | 0.53 |
| user role | 0.31 | 0.75 |
| user prefix | 0.42 | 0.90 |
| user ls | 0.16 | 0.24 |
| user del | 0.40 | 0.84 |
| script load | 0.51 | 8.92 |
| script reload | 0.19 | 1.14 |
| script ls | 0.12 | 0.41 |
| call, 1,000 in a batch | 5.83 | 9.63 |
| script del | 0.26 | — |

## Takeaways

**Single-key commands**

- **Use batches of 1,000 to 10,000 commands.**
  - Going from 100 to 1,000 commands adds 15 to 35% of throughput for most commands. 10,000 gives a little more, at best.
  - Beyond that, throughput falls while latency climbs fast: on 1 million keys, the p99 of a SET batch goes from 26 ms at 1,000 to 128 ms at 10,000 and 3 s at 250,000.
- **Commands that only read the index are the fastest**: `exists`, `ttl`, `setnx` on an existing key and `check … absent` run at 235-330k ops/s in batches of 10,000.
- **A cold read pays for the disk.** GET-MISS, which only looks up the in-memory index, is about twice as fast as GET. GET-HOT, mostly served by the cache, is up to 1.8 times as fast.
- **Commands that read a value, then write, are the slowest**: `getset`, `getdel`, `jset`, `jdel` and `incr` on an existing key run at 50-145k ops/s in batches of 1,000 or 10,000. `incr` on a new key, which needs no read, is faster.
- **Volume**: from 100,000 to 1 million keys, most commands lose 5-15%.

**Concurrent clients**

- **Throughput grows up to 8 clients**, to about three times that of one client, then levels off while latency keeps growing.
- **Write-heavy mixes are faster than read-heavy ones**, because writes are grouped in the WAL while cold reads hit the disk.
- **`incr` on shared counters levels off from 4 clients**, around 240-280k ops/s. Every atomic update of a key takes its shard's exclusive lock, so the 16 counters are updated at most 16 at a time. That is the cost of losing no increment.
- The Python clients run on the same cores as the server, so these figures measure the whole setup, not the server alone.

**Pattern commands**

- **Matching is done in memory.** Counting 100,000 keys takes less than 1 ms.
- **For `keys` and `getby`, the cost grows with the number of rows returned.** For 50,000 rows, `count` takes 0.6 ms, `keys` 26 ms, and `getby`, which also reads the values, 192 ms.
- **A regex costs about 20× a prefix** (`std::regex`): 11 ms against 0.6 ms for a `count`. The catastrophic-backtracking pattern `(a+)+$` takes 3 ms: it does not blow up.
- **A prefix or a page does not read the other keys**, because the index is [sorted by key](architecture.md#in-memory-index). On 1 million keys, against the hash table it replaced (median, ms):

    | Command | Hash table | Sorted index |
    | --- | ---: | ---: |
    | `count sw bench_user:1234` (111 rows) | 17 | 0.7 |
    | `keys sw bench_user: lim 100` | 26 | 0.7 |
    | `getby sw bench_user: lim 100` | 24 | 1.8 |
    | `count` | 18 | 4.3 |
    | `delby sw bench_` (999,000 rows) | 1,423 | 130 |

    A regex, or a `getby` that returns 500,000 rows, takes the same time with both.
- **Changing many keys**: `setby` takes 13 ms for 50,000 keys, and `delby` 90 ms for 99,000 keys, about 1 µs per key. Both take longer once a replica or an `observe` has connected.
- **Archives**: a `save` of 100,000 keys takes ~4.3 s and a `restore` ~0.4 s.

**Other commands**

- **`multi` costs no more than a batch**: 1,000 `set` applied together take 4 ms.
- **An observer keeps up**: 1,000 changes are written and received in 10 ms.
- **A Lua `call` costs ~6 µs** in a batch, for a function that returns its argument.
- **Changing the configuration or a user takes less than 1 ms**, the write to `config.yaml` included.
