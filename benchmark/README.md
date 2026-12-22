# Benchmarks

Python scripts (3.11+) that measure a running ZestDB server through the official client, [zestdb-py](https://github.com/ZestDB-HQ/zestdb-py).

| Script | Measures |
| --- | --- |
| `bench_kv.py` | Every command that works on one key, for several volumes and batch sizes |
| `bench_bulk.py` | The pattern commands, and with `--archive` `save` / `lsaves` / `restore` |
| `bench_concurrency.py` | Parallel clients, on a GET/SET mix or on shared counters |
| `bench_server.py` | The other commands: `multi`, `observe`, `call`, and the administration (needs an admin user) |
| `common.py` | Shared options, connection, measurement and statistics |

Start a server on a test database, then, from the repository root:

```bash
pip install -r benchmark/requirements.txt
```
```bash
python3 benchmark/bench_kv.py --cleanup
```

Every script accepts `--host`, `--port`, `--user`, `--password`, `--ssl` and `--json <file>`. The scripts write many keys, and `bench_bulk.py --archive` replaces the database; `bench_server.py` adds and removes users and a script: never run them against real data.

The scripts are typed: `mypy --strict .` passes when run from `benchmark/` with zestdb-py installed.

**[Full guide, results and analysis ->](../docs/benchmarks.md)**
