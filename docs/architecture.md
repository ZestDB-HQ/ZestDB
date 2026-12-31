# Architecture

ZestDB follows a layered design where each layer is independently testable:

```
                    +---------------------+
   TCP/SSL Server   |  Server / Session   |
                    +---------------------+
                            |
                    +---------------------+
       Command layer        |  ZestDB (execCmd)  --  ScriptEngine (Lua)
                    +---------------------+
                            |
                    +---------------------+
                    |    ShardManager     |   routing + parallel bulk
                    +---------------------+
          +---------------+-----+---------------+
          | Shard 0       | ... | Shard N-1      |
          +---------------+-----+---------------+
          | IndexManager  |  cache-free reads   |
          | StorageManager|  append-only segs   |
          | LRUCache      |  in-memory hot data |
          | WAL           |  durability log     |
          | PerfMonitoring|  metrics            |
          +---------------+-----+---------------+
```

- `ZestDB` is the main facade: it parses commands, applies validation rules, and coordinates shards. It also owns the HTTP server and the background flush/archive threads. Its code is split by concern: `Commands.cpp` (parsing, and a table that maps each command name to its handler, required role and locking), `Config.cpp`, `Archive.cpp`, `Auth.cpp` and `Metrics.cpp`.
- `ScriptEngine` holds the Lua scripts, their functions and triggers, with one Lua state per thread that runs them (see [scripting](scripting.md)).
- `ShardManager` routes each key to a shard by hash and parallelizes bulk operations over the thread pool.
- Each `Shard` owns a self-contained storage engine (index, segments, cache, WAL) and a background compactor thread.

## Threading model

- Main thread: runs the HTTP stats server, which has its own worker threads.
- Console thread: reads the commands typed in the interactive REPL.
- Asio IO threads (one `io_context` per CPU core): each TCP/SSL session stays on one thread, which reads its requests, runs its quick commands and sends its replies. One more thread only accepts the connections.
- Slow command threads (one per CPU core): they run `getby`, `take`, `jfind`, `setby`, `delby`, `count`, `keys`, `flush`, `save`, `restore`, `user`, `script`, the `call` of a function whose last run took 5 ms or more (or that has not run yet), the writes to a key watched by such a trigger, and `multi` with `fsyncOnWrite`. They also read the TTLs for an `observe … on expire`, and archive the database for a new replica. The other sessions of the IO thread go on meanwhile, while the rest of the batch waits for its turn. A function or a trigger that was quick and becomes slow still holds the IO thread once.
- WAL sync threads (64), with `fsyncOnWrite`: they sync the WALs at the end of a request that writes, so that the IO threads never wait for the disk.
- Per-shard compactor threads: index and segment compaction.
- Global flush thread: periodic disk synchronization.
- Global archive (save) thread: periodic database zipping.
- Thread pool: parallel execution of the pattern commands (`getby`, `setby`, `delby`, `count`, `keys`), one task per shard. A flush starts its own four threads, so that these commands do not wait for the disk.
- Script thread, except on a replica: every 100 ms, it runs the `expire` triggers of the keys that have expired, then the scheduled functions that are due.
- Replicator thread, on a replica only: the link to the primary (see [replication](#replication)).
- Shared-mutex (`shared_mutex`) per shard allows concurrent reads while serializing writes.

## Sharding

- Data is partitioned over 32 shards using a hash of the key (`src/KeyHash.hpp`), the same on every system. The versions before 1.0.1 used the `std::hash` of their compiler: on startup and after a `restore`, the server compares the keys with their shard to find which hash the database uses, and keeps it.
- The number of shards is fixed at compile time (`NUM_SHARDS` in `src/Settings.hpp`). Changing it makes an existing database unreadable, since keys would map to other shards, and the server does not always notice it: from 32 to 16, it starts without an error and half of the keys are missing.
- Each shard owns its own index, storage segments, LRU cache, WAL and performance counters, allowing independent background maintenance.
- Parallel bulk operations are dispatched through an internal thread pool sized to the number of hardware threads.

## Log-structured storage

- Values are appended to fixed-size, append-only data segments (`*.seg`).
- A value is stored zstd-compressed (level 3, with a checksum) when that makes it smaller; incompressible values and those under 64 bytes are stored as is. The LRU cache keeps decompressed values.
- Small writes are grouped in memory, up to 8 KB per segment, before they go to the file; the WAL covers them until the next flush. A read takes its value from there if it is not in the file yet. Otherwise it reads the file at the value's offset, without a lock, so several threads can read the same segment at once.
- When a segment reaches the configured capacity (`SegSize`), a new segment is automatically created (segment rotation).
- Deletes are implemented as tombstones rather than physical removal, keeping the append-only model.
- Unused (fully obsolete) segments are physically removed during compaction. One that cannot be deleted (on Windows, another program may be reading it) stays until the next compaction.

## In-memory index

- An index file maps every key to its location (segment id, offset, size) on disk.
- Every live entry (segment, offset, size) is kept in memory, in a B+tree sorted by key: lookups and pattern commands never read the index file.
- The tree stores the keys and their entries side by side in 2 KB pages. The prefix shared by the keys of a page is stored once, and the entries take only the bytes they need: a key like `user:123456` costs about 25 bytes in all, and a key with an expiry about 9 more.
- A prefix (`sw`), an exact key (`eq`), `after` and a user's key prefix are ranges of the tree: a command goes straight to its first key and stops after the last one. The other modes (`ct`, `ew`, `re`) test each key of that range, or every key without one.
- A `lim` stops each shard after that many matching keys.
- The index file is an append-only log: a set appends the new entry, a delete appends a tombstone, and loading replays the log in order (the last record for a key wins). Writes are sequential and buffered, with no seek.
- The new records stay in memory, up to about 1 MiB for each shard, until the WAL is synced. With `fsyncOnWrite`, the index file is thus never ahead of the WAL on disk: after a power cut, the replay could otherwise give the expiry of an old value to a newer one that the WAL has lost.
- Periodic compaction rewrites the index file, dropping tombstones, expired keys and unreachable entries. A write that finds `IndexMemory` reached also drops the expired keys, from memory only. Commands go on meanwhile: what they change is added to the new file before it replaces the old one. It also rebuilds the tree when most of its keys are gone, to free their memory.
- The index file starts with a versioned header (`ZIDX`), and every record carries a CRC-32 of its content, plus the CRC-32 of the value bytes it points to. A record that fails its checksum is skipped up to the next valid one (its key is lost, the others are kept), and a value that fails its checksum is reported as a read error instead of being returned wrong.

## LRU cache

- A per-shard LRU (Least Recently Used) cache stores recently read key-value pairs in memory. Writes only refresh keys already cached, so they do not evict the hot keys.
- Once the cache is full, a new key enters it at its second read, not at its first: keys read only once evict nothing, and reading them costs less.
- On startup, the cache is pre-filled (warm-up) with entries of the index, until a limit is reached.
- Two limits apply: `CacheSize`, the number of values per shard, and `CacheMemory`, the memory of all the caches together (each shard gets 1/32 of it).
- The cache reports cache-miss ratio per operation type for monitoring.

## JSON indexes

- For each entry of `JsonIndexes`, a shard keeps in memory a hash of the field of each of its keys, sorted by hash then by key. Nothing is on disk: it is built when the shard opens.
- It changes with the key index, under the same lock. Expired keys leave it at the next compaction.
- `jfind` asks every shard for the first keys that have the hash of the value, then reads these values and drops those whose field differs: two values with the same hash, or a key changed meanwhile.

## Write-ahead log (WAL)

- Every successful write is appended to a WAL file, which guarantees durability across unexpected shutdowns.
- Writes are journaled as their effect, not as the command: `setex` / `expire` as an absolute date (`setexat` / `expireat`), and `incr`, `setnx`, `cas`, `getset`, `jset`, `jdel`, `jincr` and values changed by a script trigger as the value they wrote (with its expiry date), `getex` as an `expireat`, and `delif` and `getdel` as a `del`. A `take` is a `multi` of these. A `multi` is one record holding the effects of all its writes, in the WAL of one of its shards, so a replay applies all of them or none. Replaying the WAL therefore gives the same state, without running any trigger again.
- Optional `fsyncOnWrite` to force a synchronous fsync after every write. The commands of a batch share one fsync per shard, and these run at the same time. So do the clients: the writes go on during an fsync, and the next one covers all those made meanwhile, so 16 clients that write to the same shard get about 8 times the throughput of one. A request that writes waits for every shard changed since its last sync, by any client: its write may depend on a value it has read, which must not be lost alone. `call` always counts as a write. A request that only reads does not wait: it can show a value that another client has just written and that a power cut would still lose.
- Each shard has a write order lock, held from a write until its record is appended. So the records of one key are numbered in the order its writes were applied, even when they come from several threads. A `setby` / `delby` holds the locks of every shard and is logged as one record (or key by key, when a `lim`, a trigger, a replica, an observer or a user's key prefix needs it), and a `multi` those of its shards, always taken in the same order. A `multi` also syncs its record before it changes the index, as the other shards do not sync that WAL before they write their index file: a crash cannot leave a part of it without the record that completes it. Triggers run after the lock is released.
- On startup, WAL entries are collected, sorted by sequence number, and replayed to rebuild the in-memory state, after which the WAL is cleared. If a value cannot be written during the replay (full disk), the server refuses to start and keeps the WAL: nothing is lost, start it again once there is space.
- A flush first moves the WAL of every shard to `shards/flushing/`, and the next writes go to new files. It then syncs the segments and the index, and deletes the moved files. If a step fails, they stay there until a flush succeeds; after a crash, they are replayed before the current ones.
- The WALs are all moved at the same moment, under every write order lock, and deleted by a single rename (to `shards/flushed/`): a `multi` is logged in one shard only, so keeping a part of the older records could bring back an old value of another shard's key.
- The records are kept in memory until they are written to the file. If a write fails (full disk), the next one first cuts what the failed one left, then writes them all again.
- The WAL file starts with a versioned header (`ZWAL`), and every record carries a CRC-32. The replay of a shard's WAL stops at the first record that is cut short or fails its checksum, since the records after it may depend on it. If whole records follow the damage, the file is first copied to `damaged/`.
- Once the replay is over, the rest of that file is cut before anything else is written: a later replay would stop there again and miss the new records. If the file was already in `shards/flushing/`, the server refuses to start until a flush can delete it.

## Replication

- **Primary side.**
  - The writes go to a `ReplicationLog`, an in-memory circular buffer of `historySize` WAL records, fewer if they take more than 256 MB. Each record carries its WAL sequence number.
  - The log stays off until a replica or an observer connects, and stops once none has been connected for an hour. While it is on, every write is pushed to it in `appendToWAL`, under the write order lock, so the log keeps the WAL's order.
  - Each replica's session sends the records from its own cursor and is woken after each push. A slow replica only delays itself. A replica that falls out of the buffer is disconnected.
  - Pushing a record never waits for the network.
- **Full sync.** A new or lagging replica gets a fresh archive, made like `save`, along with the sequence number of the first write it does not hold. The stream then starts from that number.
- **History id.** Each run of the primary, and each `restore`, draws a random `historyId`. A replica whose id differs gets a full sync, since sequence numbers restart once the WAL is cleared.
- **Replica side.**
  - The `Replicator` thread applies each received record as the WAL replay does: no trigger, and no check of the value or of read-only mode. It still logs the record in its own WAL. If the disk refuses a record, the replica closes the link and asks for it again after a second, so it stays behind rather than skip a write.
  - Once no more frames are waiting on the link, or after 4096 records, the replicator syncs the WAL, then writes its position to `replication.state`. Under load the primary sends many small frames, and one sync then covers them all.
  - Writes from the replica's own clients are refused.
- The wire format is in [the protocol](protocol.md#replication-handshake).

## Observers

- `observe` reads the same `ReplicationLog`, on a primary or a replica. Each IO thread has one `ObserverHub` for all of its observers: it reads each write once, builds its JSON line once, and gives it to the observers whose rule matches.
- An observer that resumes from an old number first reads the log on its own, one group of events after the other as its socket takes them. It joins the hub once it has caught up.
- **Expiries.** The first `observe … on expire`, or an `expire` trigger, fills an `ExpiryQueue`, the keys that have a TTL sorted by date, which every logged write then keeps up to date under the log's lock. A timer thread looks at it every 50 ms and adds an `expired <key>` event to the log for each date that has passed. That event takes a sequence number but is not in the WAL. A write that finds an expired key adds the event itself, before its own. The key stays in the index until the next compaction. A replica runs its own timer: it gets the events of its primary as an `exists`, which only moves its position.
- A writer wakes a hub at most once every 5 ms under load, so the cost of a write hardly depends on the number of observers. Matching runs on the IO threads: many `re` observers slow the sessions that share them.

## Durability and background maintenance

- A flush thread periodically syncs in-memory changes (index and segments) to disk at a configurable `FlushInterval`. The commands go on during the syncs: the writes only wait while the WALs are moved, which takes a few milliseconds (more with `fsyncOnWrite`, as their last records must be synced first). The commands that need the server for themselves (`reload`, `scfg`, `user`, `save` and `restore`, the last three only for a part of their work) wait for the flush to end, and the others go on meanwhile.
- A compactor thread per shard checks every second how much of its segment data is dead (overwritten or deleted values). It compacts the index and the segments once half of the data is dead, or after `CompactingInterval` seconds at most, which also drops the expired keys. Only one shard compacts at a time, to spare the disk. Its commands go on meanwhile: they only wait for short steps in memory, a few milliseconds each on 1 million keys, and never for its disk syncs (with `fsyncOnWrite`, the writes wait once for the sync of the last WAL records). A slow disk that these syncs keep busy can still delay their own writes.
- On boot, an index record whose value did not reach the disk before a crash is ignored: its key keeps its previous value, then the WAL replays the writes it holds. The record is also replaced in the file, in place, so that this works on a full disk too: it could otherwise point to another value later. A file that exists but cannot be opened stops the server instead, as its keys would be dropped for good. So does a missing `INDEX` whose shard still holds values.
- A graceful stop leaves everything on disk, then creates the file `CLEAN`. The next start deletes it once every shard is open. While it is there, no crash can explain a missing or cut `INDEX` or segment: it stops the server too, before the `INDEX` is rewritten without its keys.

## Data storage model

The database directory (`DbPath`) is organized as follows:

```
<DbPath>/
  LOCK               # empty, locked by the server that uses the folder
  damaged/           # copies of the WALs that could not be replayed to the end
  replication.state  # on a replica: its position in the primary's writes
  .snapshot/         # during an archive: hard links to the files it reads
  scripts/
    <name>.lua     # Lua scripts, loaded at startup
  shards/
    CLEAN          # there from a graceful stop to the next start
    <shard_id>/
      INDEX        # binary index of key -> (segment, offset, size)
      WAL          # write-ahead log of mutating commands
      seg/
        <id>.seg   # append-only value segments
    flushing/      # the WALs of the flush in progress
```

### On-disk formats

- **Index**: the header `ZIDX` and a version byte, then an append-only log of records, each a packed header (`crc`, `klen`, `offset`, `segmentId`, `size`, `flags`, `expiresAt`, `valueCrc`) followed by the key bytes. `crc` is the CRC-32 of the rest of the record, `valueCrc` the CRC-32 of the value bytes in the segment, and `flags` marks tombstones. The last record of a key wins.
- **Segments**: concatenated values, each a zstd frame or the raw value, referenced by offset and size from the index.
- **WAL**: the header `ZWAL` and a version byte, then records made of a length, a CRC-32 (of the length, the command and the sequence number), the command and its sequence number. The records of every shard are sorted by sequence number on replay.

### Lifecycle

1. A `set` appends the value to the current segment, appends an index record, refreshes the cache if the key is in it and appends a WAL record.
2. A repeated `set` on the same key appends a new index record, which replaces the previous one; nothing is rewritten in place.
3. A `del` appends a tombstone record to the index and evicts the key from the cache.
4. Compaction copies the live values out of the mostly dead segments, rewrites the index (without tombstones and expired keys), then deletes the segments nothing points to. Each step is on disk before the next one, so a crash in the middle loses nothing that was on disk. If the disk is full, the dead segments are deleted first, to make room for the new index.
5. Flushing moves the WAL away, fsyncs the segments and the index, then deletes the moved WAL.
