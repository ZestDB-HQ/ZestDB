# Examples

| Folder | What it shows |
| --- | --- |
| [`lua-scripts/`](lua-scripts/) | Lua functions and triggers for real cases: validation, audit, secondary index, bank transfers, stock reservations, rate limits, sessions, locks, and an API built from them with `zest.call` |
| [`app/`](app/) | A FastAPI web app on ZestDB (a link shortener), with its Docker Compose file |
| [`observe/`](observe/) | Two short Python scripts on `observe`: print the changes of some keys, and keep a local copy of them up to date |
| [`recipes/`](recipes/) | Short Python scripts, one per need: a lock, a job queue, JSON fields, an export page by page, several applications on one server |
| [`transactions/`](transactions/) | A short Python script: several customers book seats side by side at the same time, each booking entirely or not at all |
| [`monitoring/`](monitoring/) | ZestDB scraped by Prometheus, with a ready-made Grafana dashboard |
| [`replication/`](replication/) | One primary and two replicas |
| [`tls/`](tls/) | ZestDB over TLS with a self-signed certificate, and a client that checks it |
| [`full/`](full/) | All of it together: a shop that uses almost every command, an admin panel that watches and queries the replicas, Prometheus and Grafana |

## Where to find each feature

| Feature | Lua | Python and Compose |
| --- | --- | --- |
| Values, TTL, counters (`set`, `setex`, `expire`, `incr`...) | [`getting_started.lua`](lua-scripts/getting_started.lua), [`sessions.lua`](lua-scripts/sessions.lua) | [`app/`](app/), [`full/`](full/) |
| Locks (`setnx` with a TTL, `delif`) | [`locks.lua`](lua-scripts/locks.lua) | [`recipes/locks.py`](recipes/locks.py) |
| Values used once, queues (`getdel`, `getset`) | [`tokens.lua`](lua-scripts/tokens.lua) | [`recipes/jobs.py`](recipes/jobs.py) |
| Compare and swap (`cas`) | [`bank.lua`](lua-scripts/bank.lua) | the prices of [`full/`](full/) |
| Transactions (`multi`, `check`) | [`bank.lua`](lua-scripts/bank.lua), [`maintenance.lua`](lua-scripts/maintenance.lua), [`shop.lua`](full/app/shop.lua) | [`transactions/`](transactions/), [`app/`](app/), [`full/`](full/) |
| JSON fields (`jget`, `jset`, `jdel`) | [`profiles.lua`](lua-scripts/profiles.lua) | [`recipes/json_fields.py`](recipes/json_fields.py) |
| Patterns (`getby`, `setby`, `delby`, `count`, `keys`) | [`maintenance.lua`](lua-scripts/maintenance.lua) | [`full/`](full/) |
| Reading page by page (`lim`, `after`) | | [`recipes/export.py`](recipes/export.py) |
| Following changes (`observe`) | | [`observe/`](observe/), the live feed of [`full/`](full/) |
| Functions and triggers | [`lua-scripts/`](lua-scripts/) | [`shop.lua`](full/app/shop.lua), called by [`full/`](full/) |
| Users, roles, key prefixes | [`validation.lua`](lua-scripts/validation.lua) reads the caller | [`recipes/tenants.py`](recipes/tenants.py), the admin panel of [`full/`](full/) |
| Rate limits | [`rate_limit.lua`](lua-scripts/rate_limit.lua), for your own clients | [`full/config/primary.yaml`](full/config/primary.yaml) |
| Connections, slow commands, audit log (`clients`, `slowlog`) | | [`recipes/tenants.py`](recipes/tenants.py), the admin panel of [`full/`](full/) |
| Archives and settings (`save`, `restore`, `scfg`...) | | the admin panel of [`full/`](full/) |
| Replication | | [`replication/`](replication/), [`full/`](full/) |
| Health checks (`/health`, `/ready`) | | [`replication/docker-compose.yml`](replication/docker-compose.yml) |
| Prometheus and Grafana | | [`monitoring/`](monitoring/) |
| TLS | | [`tls/`](tls/) |

Each Compose example runs the image published on Docker Hub, `benahmedadam/zestdb`. With `--build`, it builds the server from this repository instead (`build: ../..`), to run the code you have checked out, and tags it with the same name. Run it from its folder:

```bash
docker compose up                # pulls the image; Ctrl+C stops it
docker compose up --build        # builds the image from this repository
docker compose down -v           # removes the containers and their data
```

`docker compose attach <service>` opens the server's REPL, where commands run as admin (`Ctrl+P` `Ctrl+Q` detaches). The accounts are for local tests only: replace them before publishing a port.

Each `config.yaml` is mounted read-only, except on the primary of [`full/`](#full). The server then refuses the `user` commands (code `502`), and warns at each start that it cannot replace the [password hashes](../docs/configuration.md#password-hashes).

## app

A link shortener: `link:<code>` holds the URL, `clicks:<code>` counts the redirects (`incr`). A transaction writes both keys at once, only if the code is free, so a link never exists without its counter; they share the same TTL.

- http://localhost:8000: the web page.
- http://localhost:8000/docs: the JSON API (`POST /api/links`, `GET /api/links/{code}`, `DELETE ...`, `GET /api/stats` for `info`).
- It talks to ZestDB through the official Python client, [zestdb-py](https://github.com/ZestDB-HQ/zestdb-py): one connection, typed commands, pipelines and transactions.

To run the app without Docker, against a server on `127.0.0.1:7321` with the user of [`app/zestdb.yaml`](app/zestdb.yaml) (Python 3.11+):

```bash
cd app
pip install -r requirements.txt
uvicorn main:app --reload        # ZEST_HOST, ZEST_PORT, ZEST_USER and ZEST_PASSWORD override the defaults
```

## observe

Python scripts (3.11+) for `observe`, through [zestdb-py](https://github.com/ZestDB-HQ/zestdb-py). They need ZestDB 1.0.0 or later, on `127.0.0.1:7321` with the user `bob`/`bob` of the repository's [`config.yaml`](../config.yaml) (`ZEST_HOST`, `ZEST_PORT`, `ZEST_USER` and `ZEST_PASSWORD` override them).

```bash
cd observe
pip install -r requirements.txt
python watch.py sw config:       # prints each change of the keys starting with config:
python mirror.py                 # answers from a local copy of the config: keys
```

Then change some keys from the server's REPL, such as `s config:theme "dark"`.

- [`watch.py`](observe/watch.py): the basic loop. `--on` chooses the events, among `set`, `del` and `expire` (the end of a TTL).
- [`mirror.py`](observe/mirror.py): a thread keeps a `dict` up to date, so reads cost no round trip. It observes before it reads the keys, so that it misses no change, and does both again after a lost connection. For a large copy, `resume` asks for the changes made meanwhile instead (see [the guide of the client](https://zestdb-hq.github.io/zestdb-py/guide/#following-changes)).

The admin panel of [`full/`](#full) shows the same thing in a web app.

## recipes

Short Python scripts (3.11+), with the same server and variables as [observe](#observe):

```bash
cd recipes
pip install -r requirements.txt
python locks.py
```

- [`locks.py`](recipes/locks.py): four workers share a lock that expires by itself if its holder crashes.
- [`jobs.py`](recipes/jobs.py): three workers empty a queue, and each job is done once.
- [`json_fields.py`](recipes/json_fields.py): reads and changes the fields of a JSON value, from two clients at once.
- [`export.py`](recipes/export.py): writes the keys, their values and their TTL as JSON lines, page by page.
- [`tenants.py`](recipes/tenants.py): two users limited to their own keys, then the list of connections, a `clients kill` and the slow commands. It needs an admin user and rewrites the server's `config.yaml`: run it on a test server.

## transactions

A Python script (3.11+) for transactions (`multi`), with the same server and variables as [observe](#observe).

```bash
cd transactions
pip install -r requirements.txt
python seats.py                  # six customers book seats at the same time
```

[`seats.py`](transactions/seats.py) shows the usual loop: read, prepare the writes, `check` that what was read is still true, and start over on a `TransactionConflictError`. Other uses: [`app/`](#app) writes a link and its counter together, the admin panel of [`full/`](#full) a product with its price and stock, and its checkout does the same from Lua with `zest.multi`.

## monitoring

- Grafana: http://localhost:3000, with the ZestDB dashboard as its home page. It shows keys, connections, cache hit ratio, requests and p99 latency by operation, disk use, rate limits and compactions.
- Prometheus: http://localhost:9090. It scrapes `zestdb:1237/metrics` every 5 seconds.

To put some load on it, from the repository root (user `demo`/`demo`):

```bash
pip install -r benchmark/requirements.txt
```
```bash
python benchmark/bench_kv.py --user demo --password demo --entries 100000 --batches 1000
```

The metrics are described in [operations](../docs/operations.md#prometheus-metrics).

## replication

| Service | DBPort | WebPort |
| --- | --- | --- |
| `primary` | 7321 | 1237 |
| `replica1` | 7322 | 1238 |
| `replica2` | 7323 | 1239 |

The replicas log in as `repl` (role `replica`) and get a full sync on their first link. Then try:

```bash
docker compose attach primary    # s hello "world", then Ctrl+P Ctrl+Q
docker compose attach replica1   # g hello gives "world"; s x "y" is refused with code 312
docker compose restart primary   # new history: each replica gets a full sync again
docker compose stop replica2     # write on the primary, then start it again: it resumes the stream
```

`info` shows the replication state on each side, and `/metrics` shows `zestdb_replication_next_seq` (http://localhost:1237/metrics against http://localhost:1238/metrics). The replicas connect without TLS here. See [replication](../docs/configuration.md#replication) for `useSSL` and `primaryCA`.

Each container has a health check on `/ready`: `docker compose ps` shows a replica as healthy once it is linked to its primary.

## tls

The first start makes a self-signed certificate in `tls/certs/`. The client then checks the server against it:

```bash
cd tls
docker compose up --build
```
```bash
pip install -r requirements.txt
python client.py                 # from the same folder, in another terminal
```

The HTTP port uses TLS too: `curl --cacert certs/cert.pem https://localhost:1237/health`. For a replica, `primaryCA` plays the part of `cert` (see [replication](../docs/configuration.md#replication)).

## full

A coffee gear shop on one primary and two replicas, with Prometheus and Grafana.

| Service | Address |
| --- | --- |
| `shop` | http://localhost:8000 (shop admin account: `admin` / `admin`) |
| `primary` | DBPort 7321, WebPort 1237 |
| `replica1`, `replica2` | DBPorts 7322 and 7323, WebPorts 1238 and 1239 |
| `grafana` | http://localhost:3000, home dashboard: the cluster |
| `prometheus` | http://localhost:9090 |

The shop writes to the primary as `shop` (role `write`) and reads its catalog from a replica as `reader` (role `read`), in turn. It uses [zestdb-py](https://github.com/ZestDB-HQ/zestdb-py), and [`zest.py`](full/app/zest.py) records each of its calls: each page ends with the list of calls it made, with the node, the code and the time of each.

- **Shop:** accounts (`setnx`), sessions renewed on every page (`expire`), a cart of counters (`incr`, `decr`, `persist`, `delby`), sales that expire (`setex`, `ttl`). Orders go through [`shop.lua`](full/app/shop.lua): `call checkout` takes the stock, writes the order and empties the cart in one transaction (`zest.multi`), and its triggers check prices and sales, delete a product's keys with it, and audit each order.
- **Admin panel** (`/admin`):
  - Replication: the state of each node, refreshed every second (role, link, `nextSeq`, lag). A test writes 1, 1000 or 10000 keys on the primary (or 1 key 20 times), then shows how long each replica took to catch up.
  - A live feed of every change of the products, prices, stocks, sales (their end included) and orders: one `observe` on the primary, sent on to each open page as server-sent events.
  - A console that sends any command to any node, as admin. A write on a replica gives code `312`.
  - A key browser by node and prefix (`keys`, `count`), with values and TTLs.
  - The connections (`clients`, `clients kill`) and the slow commands (`slowlog`) of the primary, which also writes an audit log.
  - Products (a transaction to add one with its price and stock, `cas` on the price, `setexat`, `expireat`), orders (`setby`, `delby`), the database (`save`, `lsaves`, `restore`, `flush`, `reload`, `readOnly` through `scfg`), users (`user add`, `passwd`, `role`, `prefix`, `del`) and the script (`script load`, `unload`).

The accounts of the servers are in [`full/config/`](full/config/): `shop`, `reader`, `admin` and `repl`, with the passwords `<name>-secret`.
