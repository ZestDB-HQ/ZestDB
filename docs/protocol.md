# Network protocol

Clients talk to the TCP server (`DBPort`, default `7321`) using a length-prefixed, big-endian framing. The official clients, [zestdb-py](https://github.com/ZestDB-HQ/zestdb-py) for Python and [zestdb-js](https://github.com/ZestDB-HQ/zestdb-js) for JavaScript, implement it.

## Server

- Custom asynchronous TCP server built on Asio, listening on IPv6 and IPv4 (IPv4 only where IPv6 is disabled), with one `io_context` per CPU core: each session stays on one thread, and only its slow commands and its disk syncs run on another one (see [threading model](architecture.md#threading-model)). The commands of a batch run in order, and are acknowledged after a single WAL write (group commit).
- Optional TLS (`useSSL`), version 1.2 or later, for both the TCP server and the HTTP stats server.
- Configurable IP allow-listing using a regular expression (`NetworkValidation`), applied to both servers. A refused TCP client gets the plain text `unauthorized`, not a JSON response, and the connection is closed.
- Connection limits: `MaxConnections` simultaneous sessions (past it, a new connection is closed without a reply), `AuthTimeout` to finish the TLS handshake and authenticate, `IdleTimeout` for authenticated sessions.
- Optional per-user rate limits (commands per second, request bytes per second); a refused command is answered with code `304` (see [rate limits](configuration.md#rate-limits)).

## Frame format

```
4 bytes      payload length (network byte order)
N bytes      concatenated commands
```
Each command within the payload is itself length-prefixed:
```
4 bytes      command length (network byte order)
M bytes      command string
```
A single request can therefore carry several commands, with one JSON response per command.

Before authentication a request payload is limited to 1 MiB, and to 64 MiB afterwards; a larger size closes the connection.

## Authentication

A session must first send:
```
Authorization: <username>.<sha256(username+password)>
```
The server replies with `{"code":0,...}` on success; on failure it replies with code `300` and closes the connection. Any other command sent before authentication gets the same answer: code `300`, then the connection is closed. With no user in `config.yaml`, no client can authenticate. Each user has a role, checked on every command (see [users and roles](configuration.md#users-and-roles)). Deleting a user, or changing its password or its key prefix (`user del`, `user passwd`, `user prefix`, or a `reload`), closes its open connections: an idle one at once, a busy one after its current command. If the user is gone or its password changed, the rest of the batch is answered with code `302`.

A user is locked out for 60 seconds after 5 failed authentications in a row from the same address. The lock only holds for that user from that address: someone who knows a user name cannot lock its owner out, unless they share an address. Failures for a user name that does not exist are not counted.

- IPv6 addresses are counted by `/64` network, since a client can usually take any address of its own.
- Behind a proxy or a NAT (ngrok, some Docker setups), every client comes from the same address, so they share the lock.
- An attacker with many addresses gets 5 attempts a minute from each: use long random passwords, and restrict the addresses with `NetworkValidation` where you can.

Without `useSSL` the token travels in clear and a captured token can be replayed, so enable SSL outside a trusted network.

## Size of the replies

- **A client that sends several requests ahead must read the replies meanwhile.** Past 16 MiB of replies waiting to be read, the server stops reading its requests until it catches up. If it reads nothing, the connection ends with `IdleTimeout`.
- **The replies of one request stop at about 64 MiB.** The commands that follow are not run, and each is answered with code `111`. The connection stays open, unless a million commands are refused this way. A `getby`, a `keys` or a `multi` whose own reply would be larger gets this code too, and changes nothing: [read page by page](commands.md#reading-page-by-page).

## Replication handshake

A replica opens an ordinary session, authenticates as a user that has the `replica` role, then sends:
```
replicate <historyId> <fromSeq>
```

- `historyId` is the history the replica last synced with (`-` for none), and `fromSeq` the sequence number of the first write it still needs.
- The primary refuses the replica with code `310` if its address does not match `allowedReplicas`, and with code `311` if it is itself a replica. Any other user gets code `301`.
- On success, the response is `{"mode":"stream"|"fullsync","historyId":"...","nextSeq":N}`:
  - `stream` when the primary still holds every write of that history from `fromSeq` on.
  - `fullsync` otherwise: a new replica, a primary that restarted (each run has a new `historyId`, since the sequence numbers start over once the WAL is cleared), or a replica that fell too far behind (`historySize`) or came back after an hour without any replica or observer connected.
- The session then stays open for the replication stream, and the idle timeout no longer applies to it. The replica sends nothing more on it: any request closes the link.

The `replica` role runs no other command (code `301`).

## Replication stream

In `stream` mode, the primary pushes frames on the link, right after the handshake response (a JSON line ending with `\n`). A frame has the request framing:
```
4 bytes      frame length (network byte order)
N bytes      events, each a 4-byte length followed by `<seq> <command>`
```

- The events come in sequence order, from `fromSeq` on, up to 1024 or about 16 MiB per frame. The sequence numbers may skip a number, taken by a write whose WAL append failed.
- The commands are the WAL records: the effect of each write (`s`, `setexat`, `expireat`, `persist`, `d`), with one record per key for `setby` / `delby`, and a single one for a `multi`: the word `multi`, then one effect per line. A replica too old to know a record logs an error and misses its writes: upgrade the replicas before the primary. This is the case of a `multi` for the oldest ones, and of an `expireat` or a `persist` inside a `multi`, or an empty value, up to 1.0. An expiry of the primary, seen once an `observe` asked for them, comes as `exists <key>`, which changes nothing.
- An empty frame (length `0`) is a heartbeat, sent every second when there is nothing else: a replica that gets nothing for a few seconds can take the link as dead.
- An event is sent once it is in the primary's WAL buffer, possibly before the batch's WAL sync. If the primary crashes in between, the replica may hold a write the primary lost; the primary's next run has a new `historyId`, so the replica then gets a full sync.
- A replica that falls more than `historySize` writes (or 256 MB of them) behind is disconnected; at its next handshake it gets `fullsync`.

## Full sync

In `fullsync` mode, the primary first archives its database, as `save` does (a flush, then a zip, while writes wait), into `<ArchiveStoragePath>/.replication/`. It then sends:

1. A frame holding one item, `<seq> snapshot <bytes>`: the archive's size, and the sequence number of the first write it does not hold.
2. The `<bytes>` of the zip archive, raw, without framing.
3. The replication stream from `<seq>` on, as in `stream` mode.

The archive file is deleted once it is sent, or when the link closes. If another archive or a restore is in progress, the primary closes the link and the replica retries later. A `restore` on the primary draws a new `historyId` and closes every replication link, so each replica gets a full sync at its next handshake.

## Replica side

An instance with `replication: role: replica` runs this client on its own thread. It restores the snapshot of a full sync in place of its database. Then it applies each frame's writes. Once no more frames are waiting (or after 4096 writes), it syncs its WAL and saves its position (`<historyId> <nextSeq>`) in `<DbPath>/replication.state`, so a restart resumes the stream. A link that fails, or stays silent for 5 seconds, is closed and retried after 1 second, then 2, up to 30. A replica refuses every write, `call` and `restore` from its own clients with code `312`. Reads are served from its local copy. With `useSSL`, the primary's certificate is checked against `primaryCA`. If `primaryCA` is not set, the certificate is not checked and a warning is logged.

## Observe stream

After a successful `observe` (see [observing keys](commands.md#observing-keys)), the server pushes one JSON object per line, each ending with `\n`, right after the reply. The response is `{"historyId":"...","nextSeq":N}`, `N` being the number of the next write, to [resume](commands.md#resuming-after-a-disconnection) later:
```json
{"event":"set","key":"sensor:12","seq":1042,"value":"21.5"}
{"event":"del","key":"sensor:12","seq":1043}
{"event":"expire","key":"sensor:12","seq":1044}
```

- `expire` is only sent to an `observe` with `on expire`.
- `seq` grows with each write or expiry, with gaps for those that do not match. The events of one `multi` share the same number. It starts over when the server restarts.
- `value` is always a string, even when it holds JSON (unlike the response of `get`). The only exception is a value that is not valid UTF-8, sent as `{"base64":"..."}`.
- An empty line is a heartbeat, sent every second when there is nothing else: a client that gets nothing for a few seconds can take the link as dead.
- The idle timeout no longer applies. The client may send other `observe` commands, in the same batch or later; any other command sent later closes the link. The reply to a later one comes between two lines of events: it is the line that has a `code`, and no `event`. A refused `observe` leaves the others as they are.
- With `from`, the events of the past come first, as fast as the client reads them. On a connection that has other `observe`, only the new one gets them.
- The server closes the link when events would be missing: the client has more than 16 MiB of events to read, the server itself fell more than `historySize` writes (or 256 MB of them) behind, or a `restore` (on a replica, a full sync) replaced the data. It closes it too when the user is deleted, or its password or key prefix changes, and on a `clients kill`.
- Under load, events are sent in groups, every 5 ms. As for replication, an event may be sent just before its write is synced to disk.

## Response format

Each command yields one JSON object:
```json
{"affectedRows":1,"code":0,"response":"Bob"}
```

- `code`: `0` on success, otherwise the error code. Every code is listed in [return codes](return-codes.md).
- `response`: the data returned by the command (a string, or a JSON array/object for bulk operations); empty when the command returns no data, and on errors, with [two exceptions](return-codes.md): script errors, and a `multi` that a command stopped.
- `affectedRows`: number of affected entries.
- `encoding`: only there, with `"base64"`, when the value is not valid UTF-8: `response` is then its bytes in base64. In the rows of `getby`, `take` and `jfind`, such a value is `{"base64":"..."}` instead of a string.

Multiple commands in one request are answered with responses separated by `\r\n\r\n` and terminated by a trailing newline.
