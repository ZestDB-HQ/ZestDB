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

Then run the scripts from the repository root. Data left by an earlier script, even deleted, slows down `save`: for comparable figures, start each script on an empty database. `bench_server.py` goes last: once it has opened an `observe`, the server logs each write of a `setby` or `delby` separately until it restarts, which slows the other scripts down.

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
- Client: zestdb-py 0.5.0 on Python 3.14. The time it takes to build the commands and decode the replies is part of the figures, so a single client does not show the limit of the server: in GET-HOT batches of 1,000, about 5 of the 6 µs per command are the client's.
- Server config: `CacheSize: 2000`, `FlushInterval: 10`, `fsyncOnWrite: false`, automatic archiving off.

**Outcome**: 0 errors across every run, and 0 lost increments.

Every script started on an empty database. The figures are the median of six runs, three for the single-key commands on 100,000 keys, and a single run for those on 1 million keys. A gap under 15% between two figures can be noise. Numbers depend on the hardware, so use them to compare runs, not as absolute figures.

### Single-key commands (`bench_kv.py`)

Throughput in ops/s, by batch size (commands per request).

**100,000 keys**

| Mode | 100 | 1,000 | 10,000 | 100,000 |
| --- | ---: | ---: | ---: | ---: |
| SET | 208k | 278k | 272k | 174k |
| GET | 137k | 163k | 157k | 87k |
| GET-HOT | 162k | 189k | 144k | 91k |
| GET-MISS | 250k | 253k | 278k | 192k |
| EXISTS | 283k | 344k | 338k | 221k |
| EXISTS-MISS | 285k | 344k | 334k | 116k |
| SETNX-NEW | 182k | 244k | 249k | 186k |
| SETNX-EXISTING | 244k | 327k | 340k | 215k |
| CHECK-MATCH | 216k | 300k | 316k | 195k |
| CHECK-MISMATCH | 231k | 302k | 326k | 218k |
| CHECK-ABSENT | 239k | 319k | 308k | 203k |
| CAS-MATCH | 158k | 214k | 224k | 156k |
| CAS-MISMATCH | 206k | 273k | 291k | 195k |
| GETSET | 119k | 147k | 153k | 82k |
| INCR-NEW | 181k | 229k | 217k | 109k |
| INCR-EXISTING | 196k | 243k | 236k | 118k |
| DECR | 185k | 235k | 236k | 120k |
| SET-JSON | 112k | 145k | 148k | 121k |
| JGET | 104k | 145k | 147k | 79k |
| JSET | 114k | 146k | 154k | 108k |
| JDEL | 109k | 174k | 175k | 129k |
| SETEX | 136k | 154k | 165k | 179k |
| SETEXAT | 150k | 217k | 218k | 181k |
| TTL | 269k | 267k | 359k | 225k |
| EXPIRE | 158k | 245k | 251k | 184k |
| EXPIREAT | 189k | 210k | 225k | 187k |
| PERSIST | 177k | 269k | 269k | 196k |
| DELIF-MISMATCH | 222k | 222k | 268k | 183k |
| DELIF-MATCH | 166k | 214k | 186k | 169k |
| GETDEL | 116k | 138k | 140k | 82k |
| DEL | 214k | 252k | 281k | 215k |
| DEL-MISS | 227k | 301k | 291k | 247k |

**1,000,000 keys**

| Mode | 100 | 1,000 | 10,000 | 100,000 | 250,000 |
| --- | ---: | ---: | ---: | ---: | ---: |
| SET | 199k | 290k | 265k | 187k | 110k |
| GET | 124k | 168k | 154k | 114k | 80k |
| GET-HOT | 145k | 190k | 165k | 155k | 78k |
| GET-MISS | 225k | 298k | 259k | 182k | 119k |
| EXISTS | 188k | 359k | 302k | 211k | 124k |
| EXISTS-MISS | 232k | 358k | 340k | 123k | 80k |
| SETNX-NEW | 178k | 258k | 225k | 175k | 113k |
| SETNX-EXISTING | 236k | 324k | 311k | 215k | 119k |
| CHECK-MATCH | 215k | 297k | 281k | 189k | 118k |
| CHECK-MISMATCH | 225k | 303k | 276k | 204k | 124k |
| CHECK-ABSENT | 273k | 342k | 316k | 221k | 122k |
| CAS-MATCH | 170k | 209k | 203k | 159k | 105k |
| CAS-MISMATCH | 220k | 261k | 238k | 186k | 114k |
| GETSET | 109k | 130k | 113k | 104k | 76k |
| INCR-NEW | 170k | 233k | 205k | 108k | 68k |
| INCR-EXISTING | 162k | 205k | 206k | 113k | 66k |
| DECR | 168k | 171k | 219k | 106k | 67k |
| SET-JSON | 109k | 137k | 141k | 125k | 83k |
| JGET | 121k | 133k | 137k | 79k | 58k |
| JSET | 111k | 121k | 142k | 120k | 72k |
| JDEL | 101k | 124k | 122k | 110k | 84k |
| SETEX | 169k | 199k | 185k | 185k | 107k |
| SETEXAT | 178k | 203k | 214k | 186k | 110k |
| TTL | 259k | 335k | 308k | 246k | 127k |
| EXPIRE | 198k | 215k | 208k | 195k | 113k |
| EXPIREAT | 212k | 240k | 234k | 196k | 114k |
| PERSIST | 226k | 265k | 230k | 215k | 116k |
| DELIF-MISMATCH | 235k | 255k | 261k | 211k | 120k |
| DELIF-MATCH | 195k | 215k | 212k | 176k | 109k |
| GETDEL | 129k | 137k | 140k | 89k | 59k |
| DEL | 240k | 219k | 259k | 206k | 121k |
| DEL-MISS | 289k | 300k | 308k | 251k | 129k |

**p99 latency per batch (ms), 1,000,000 keys**

| Mode | 100 | 1,000 | 10,000 | 100,000 | 250,000 |
| --- | ---: | ---: | ---: | ---: | ---: |
| SET | 1.1 | 4.2 | 72.5 | 590.5 | 2,078.9 |
| GET | 1.6 | 5.9 | 90.6 | 990.3 | 2,968.8 |
| GET-HOT | 1.4 | 5.6 | 102.1 | 589.3 | 2,871.4 |
| EXISTS | 1.4 | 2.7 | 68.8 | 441.2 | 1,837.9 |
| CAS-MATCH | 1.2 | 5.9 | 82.1 | 603.0 | 2,188.1 |
| INCR-EXISTING | 0.8 | 5.9 | 111.4 | 889.4 | 3,726.3 |
| JSET | 1.4 | 11.7 | 60.6 | 709.4 | 4,698.1 |
| DEL | 0.5 | 8.7 | 83.1 | 523.2 | 1,951.3 |

### Concurrent clients (`bench_concurrency.py`)

50,000 operations per client, batch 100. Throughput in ops/s, with the p99 latency per batch in parentheses.

| Clients | 80% GET / 20% SET | 20% GET / 80% SET | `incr` on 16 shared counters |
| ---: | ---: | ---: | ---: |
| 1 | 135k (1.4 ms) | 167k (1.2 ms) | 205k (1.0 ms) |
| 2 | 252k (1.5 ms) | 283k (1.3 ms) | 333k (1.2 ms) |
| 4 | 323k (2.2 ms) | 406k (1.7 ms) | 417k (1.6 ms) |
| 8 | 470k (2.9 ms) | 517k (2.5 ms) | 472k (5.1 ms) |
| 16 | 473k (7.0 ms) | 435k (15.8 ms) | 526k (6.7 ms) |

All three workloads finished with 0 errors and 0 lost increments.

### Pattern and archive commands (`bench_bulk.py`)

Run on 100,000 keys. Each scenario runs 5 times, except `delby`, `save` and `restore`, which run once.

| Scenario | Command | Rows | Median (ms) | p95 (ms) |
| --- | --- | ---: | ---: | ---: |
| count all | `count` | 100,000 | 0.77 | 1.25 |
| count prefix | `count sw bench_user:` | 50,000 | 0.48 | 0.64 |
| count regex | `count re bench_user:\d*8` | 10,000 | 9.92 | 14.96 |
| count rare prefix | `count sw bench_user:1234` | 6 | 0.45 | 0.61 |
| count no match | `count sw nothing:` | 0 | 0.44 | 0.48 |
| keys prefix, lim 100 | `keys sw bench_user: lim 100` | 100 | 0.61 | 0.65 |
| keys next page, lim 100 | `keys sw bench_user: lim 100 after bench_user:5` | 100 | 0.63 | 0.75 |
| keys all, lim 1000 | `keys lim 1000` | 1,000 | 1.90 | 2.39 |
| keys prefix, all | `keys sw bench_user:` | 50,000 | 22.28 | 23.37 |
| keys regex | `keys re bench_user:\d*8` | 10,000 | 13.22 | 16.22 |
| getby prefix, lim 100 | `gb sw bench_user: lim 100` | 100 | 0.99 | 1.11 |
| getby prefix, all | `gb sw bench_user:` | 50,000 | 145.76 | 156.67 |
| getby exact key | `gb eq bench_user:42` | 1 | 0.42 | 0.82 |
| getby contains | `gb ct :12` | 1,111 | 4.11 | 4.47 |
| getby suffix | `gb ew 99` | 1,000 | 3.53 | 4.10 |
| getby regex | `gb re bench_user:\d*8` | 10,000 | 36.02 | 38.17 |
| getby regex, no match | `gb re (a+)+$` | 0 | 2.07 | 2.45 |
| setby prefix, lim 1000 | `sb sw bench_order: "updated" lim 1000` | 1,000 | 2.94 | 4.02 |
| setby prefix, all | `sb sw bench_order: "updated"` | 50,000 | 6.31 | 11.83 |
| delby prefix, lim 1000 | `db sw bench_order: lim 1000` | 1,000 | 3.14 | — |
| delby prefix, all | `db sw bench_` | 99,000 | 66.41 | — |
| save | `save` | — | 224.47 | — |
| lsaves | `lsaves` | 1 | 0.09 | 0.22 |
| restore | `restore <archive>` | — | 230.57 | — |

### Other commands (`bench_server.py`)

Each scenario runs 20 times, except `script del`, which runs once. Most of the time of the short ones is the round trip to the server.

| Scenario | Median (ms) | p95 (ms) |
| --- | ---: | ---: |
| multi, 1,000 set | 3.69 | 5.73 |
| observe, 1,000 changes | 7.95 | 9.49 |
| info | 0.34 | 0.71 |
| help | 0.08 | 0.18 |
| gcfg | 0.06 | 0.09 |
| scfg | 0.20 | 0.61 |
| reload | 0.16 | 0.25 |
| flush | 0.40 | 34.44 |
| clients | 0.11 | 0.27 |
| clients kill | 0.10 | 0.13 |
| slowlog | 0.04 | 0.09 |
| slowlog clear | 0.04 | 0.10 |
| user add | 0.23 | 0.40 |
| user passwd | 0.32 | 0.49 |
| user role | 0.24 | 0.35 |
| user prefix | 0.32 | 0.59 |
| user ls | 0.09 | 0.16 |
| user del | 0.27 | 0.48 |
| script load | 0.18 | 0.32 |
| script reload | 0.11 | 0.25 |
| script ls | 0.05 | 0.14 |
| call, 1,000 in a batch | 5.30 | 7.11 |
| script del | 0.26 | — |

## Takeaways

**Single-key commands**

- **Use batches of 1,000 to 10,000 commands.**
  - Going from 100 to 1,000 commands adds 10 to 35% of throughput for most commands. 10,000 gives about the same.
  - Beyond that, latency climbs fast: on 1 million keys, the p99 of a SET batch goes from 4 ms at 1,000 to 73 ms at 10,000 and 2 s at 250,000. Throughput falls too, mostly because zestdb-py 0.5.0 decodes the start of a large reply several times: the server itself runs batches of 100,000 as fast as batches of 1,000.
- **Commands that only read the index are the fastest**: `exists`, `ttl`, `setnx` on an existing key and `check … absent` run at 300-360k ops/s in batches of 10,000.
- **The cache makes a read 2.7 times as fast, but a single Python client hides it.** The server alone, sent requests built beforehand on one connection, runs 1.5 million GET-HOT per second, against 570,000 GET, which read the file, and 1.2 million GET-MISS, which only read the in-memory index. zestdb-py 0.5.0 then takes about 2.5 µs to convert each value. In batches of 1,000 or 10,000, GET-HOT is therefore at most 1.2 times as fast as GET, and GET-MISS, which returns no value, 1.6 to 1.8 times.
- **Commands that return the old value or work on JSON are the slowest**: `getset`, `getdel`, `jget`, `jset` and `jdel` run at 110-175k ops/s in batches of 1,000 or 10,000. `incr` runs at 205-245k ops/s, whether the key exists or not.
- **Volume**: going from 100,000 to 1 million keys changes little, 2% for the median command in batches of 1,000 or 10,000.

**Concurrent clients**

- **Throughput grows up to 8 clients**, to about three times that of one client (2.3 times for `incr`), then levels off while latency keeps growing.
- **Write-heavy mixes are faster than read-heavy ones up to 8 clients**, by 10 to 25%, because writes are grouped in the WAL. With 16 clients, the two are close.
- **`incr` on shared counters grows more slowly from 4 clients**: 417k ops/s, then 526k with 16. Every atomic update of a key takes its shard's exclusive lock, so the 16 counters are updated at most 16 at a time. That is the cost of losing no increment.
- The Python clients run on the same cores as the server, so these figures measure the whole setup, not the server alone.

**Pattern commands**

- **Matching is done in memory.** Counting 100,000 keys takes less than 1 ms.
- **For `keys` and `getby`, the cost grows with the number of rows returned.** For 50,000 rows, `count` takes 0.5 ms, `keys` 22 ms, and `getby`, which also reads the values, 146 ms.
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
- **Changing many keys**: `setby` takes 6 ms for 50,000 keys, and `delby` 66 ms for 99,000 keys, under 1 µs per key. Both take longer once a replica or an `observe` has connected.
- **Archives**: a `save` or a `restore` of 100,000 keys takes ~0.2 s. A `save` takes longer just after many writes, because it also archives the old data that the compaction has not removed yet.

**Other commands**

- **`multi` costs no more than a batch**: 1,000 `set` applied together take 4 ms.
- **An observer keeps up**: 1,000 changes are written and received in 8 ms.
- **A Lua `call` costs ~5 µs** in a batch, for a function that returns its argument.
- **Changing the configuration or a user takes less than 1 ms**, the write to `config.yaml` included.
