# Building and testing

## Requirements

- A C++20 compiler: GCC or Clang on Linux/macOS, MSVC (Visual Studio 2022 or 2026) or MinGW on Windows.
- CMake 3.25+, `make` for the Makefile shortcuts (Linux/macOS), and Perl 5 when OpenSSL has to be built (plus NASM with MSVC).

No library has to be installed: on the first build, CMake (`FetchContent`) downloads and builds pinned versions of the dependencies. OpenSSL is the exception: an installed OpenSSL 3 (e.g. `libssl-dev`) is used when found, otherwise it is built from source.

| Library | Version | Used for |
| --- | --- | --- |
| OpenSSL | system 3.x, else 3.5.9 (via openssl-cmake 4.1.0) | TLS, SHA-256, scrypt password hashes |
| Asio (standalone) | 1.38.2 | TCP/SSL server |
| libzip + zlib | 1.12.1 + 1.3.2 | archives; zlib also computes the CRC-32 checksums |
| libzippp | 7.1-1.10.1 | archives (C++ wrapper) |
| zstd | 1.5.7 | value compression |
| Lua | 5.4.8 | scripting (compiled as C++, so Lua errors unwind as C++ exceptions, and with `lstrlib.c` patched so that pattern searches count in the limits of a script) |
| sol2 | 3.5.0 | C++ binding for Lua |
| Catch2 | 3.16.1 | test suite |

The vendored headers in `src/lib/` (httplib, nlohmann/json, fkyaml) are part of the repository. The first build takes about a minute, or two when OpenSSL is built from source; the dependencies are kept in `build/<Release|Debug>/_deps` and reused by later builds (`make clean` removes them).

## Compile

```bash
make
```
The resulting binary is placed in `bin/zestdb`. `make` is a thin wrapper around CMake; the equivalent direct commands are:
```bash
cmake -S . -B build/Release -DCMAKE_BUILD_TYPE=Release
cmake --build build/Release --parallel 6
```

`make` compiles 6 files at a time, each taking up to 1.5 GB of memory: set another number with `make JOBS=12`. When [ccache](https://ccache.dev) is installed, CMake uses it (except with MSVC), so a file that did not change is not compiled again after a `make clean` or a branch switch. If you install it later, configure again: `cmake -S . -B build/Release`.

In WSL, when the project is on a Windows disk (`/mnt/c/...`), `make` builds in `~/.cache/zestdb-build/<path of the project>/Release` instead of `build/Release`: the Windows disks are slow there, and a full build takes about 3 minutes instead of 13. `bin/zestdb` stays in the project, `make clean` removes both folders, and `make BUILD_DIR=build/Release` keeps the build in the project.

Debug build:
```bash
make DEBUG=1
```

### Windows

Use CMake directly (the Makefile relies on Unix tools), from a PowerShell where the **x64** MSVC environment is loaded (the default "Developer PowerShell" is x86):
```powershell
& "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\Tools\Launch-VsDevShell.ps1" -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
cmake -S . -B build\msvc -G Ninja -DCMAKE_BUILD_TYPE=Release -DOPENSSL_ROOT_DIR="C:/Program Files/OpenSSL-Win64"
cmake --build build\msvc --parallel
$env:PATH = "C:\Program Files\OpenSSL-Win64\bin;$env:PATH"   # the OpenSSL DLLs, needed to run zestdb.exe and the tests
ctest --test-dir build\msvc --output-on-failure
```
OpenSSL 3 and 4 both work. Building OpenSSL from source there needs Strawberry Perl and NASM; installing OpenSSL 3 beforehand (and setting `OPENSSL_ROOT_DIR` if CMake does not find it) avoids that step.

## Tests

The project ships a test suite built with Catch2, covering every subsystem:

| Area | File |
| --- | --- |
| Data segments | `tests/test_DataSegment.cpp` |
| Index manager | `tests/test_IndexManager.cpp` |
| Key tree | `tests/test_KeyTree.cpp` |
| Storage manager | `tests/test_StorageManager.cpp` |
| Shard | `tests/test_Shard.cpp` |
| Shard manager | `tests/test_ShardManager.cpp` |
| WAL | `tests/test_WAL.cpp` |
| LRU cache | `tests/test_LRUCache.cpp` |
| JSON Pointer | `tests/test_JsonPointer.cpp` |
| Thread pool | `tests/test_ThreadPool.cpp` |
| Rate limiter | `tests/test_RateLimiter.cpp` |
| Replication log | `tests/test_ReplicationLog.cpp` |
| Expiry queue | `tests/test_ExpiryQueue.cpp` |
| Replication, end to end (primary and replicas in one process) | `tests/test_Replication.cpp` |
| Performance monitoring | `tests/test_PerfMonitoring.cpp` |
| Logger | `tests/test_Logger.cpp` |
| Server protocol | `tests/test_Server_Protocol.cpp` |
| Server sessions (auth, limits, the primary's replication stream, `observe`) | `tests/test_Server_Session.cpp` |
| ZestDB commands | `tests/test_ZestDB_Commands.cpp` |
| ZestDB utilities | `tests/test_ZestDB_Utils.cpp` |
| ZestDB validation | `tests/test_ZestDB_Validation.cpp` |
| Lua scripting, including every file of `examples/lua-scripts/` | `tests/test_ScriptEngine.cpp` |
| `zestdb --version` | `CMakeLists.txt` (test `version`) |
| Stopping the real server: `SIGTERM`, `quit`, end of input (not on Windows) | `tests/shutdown.sh` |

```bash
make tests
```
All the C++ test files are compiled into a single executable, `build/Release/zestdb_tests` (`build/Debug/` with `DEBUG=1`, or the folder above in WSL), and `make tests` runs each test case in its own process through `ctest`, `JOBS` (6) at a time. A new test that starts a server therefore needs a port no other test uses: take `testPort()`, from `tests/testPort.hpp`. To run a subset directly, use Catch2 tags or names:
```bash
./build/Release/zestdb_tests "[shard]"
```

## Code quality checks

Every one of these runs in CI; the commands below run them locally (Linux, GCC or Clang).

### Warnings

GCC builds with `-Wall -Wextra -Wpedantic -Wsign-conversion -Wshadow -Werror`, MSVC with `/W4 /WX`: a warning fails the build. To list every warning in one go instead of stopping at the first, configure with `-DZESTDB_WARNINGS_AS_ERRORS=OFF`.

### Formatting

```bash
make format
```
Formats the code with `clang-format` and the provided `.clang-format`. CI checks `src/` and `tests/` with clang-format 21 (`pip install clang-format==21.1.8`); another version may format some lines differently.

### Static analysis

`.clang-tidy` enables the `bugprone-*`, `performance-*` and `modernize-*` checks, minus a few that only restate a style choice. Any finding fails the CI job. Locally, after a configure (which writes `compile_commands.json`):
```bash
clang-tidy -p build/Release --extra-arg=-Wno-unknown-warning-option src/*.cpp
```

### Sanitizers

`ZESTDB_SANITIZE` builds everything, dependencies included, with the given sanitizers; the first error stops the test run.
```bash
cmake -S . -B build/asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DZESTDB_SANITIZE=address,undefined
cmake --build build/asan --parallel 6 && ./build/asan/zestdb_tests
```
```bash
cmake -S . -B build/tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DZESTDB_SANITIZE=thread
cmake --build build/tsan --parallel 6 && TSAN_OPTIONS=halt_on_error=1 ./build/tsan/zestdb_tests
```
On a recent kernel, TSan may stop with `unexpected memory mapping`: run `sudo sysctl vm.mmap_rnd_bits=28` first.

### Coverage

```bash
cmake -S . -B build/coverage -DCMAKE_BUILD_TYPE=Debug -DZESTDB_COVERAGE=ON
cmake --build build/coverage --parallel 6 && (cd build/coverage && ./zestdb_tests)
gcovr --root . --filter src/ --exclude src/lib/ --gcov-ignore-errors=no_working_dir_found --gcov-ignore-parse-errors=negative_hits.warn_once_per_file --html-details coverage/index.html build/coverage
```
In CI, the summary is shown on the run's page and the HTML report is attached as the `coverage` artifact. There is no minimum.

## Continuous integration

- `c-cpp.yml` (workflow `CI`) runs on every pull request into `main` and `dev`. It does not run again after the merge: the rulesets of both branches only accept a pull request whose checks passed, with the branch up to date, so the merge commit holds code already tested.
  - The jobs `build` and `build-windows` build and test on Linux and on Windows (MSVC).
  - `format`, `clang-tidy`, `sanitize-asan`, `sanitize-tsan` and `coverage` run the [code quality checks](#code-quality-checks).
  - The job `docker` then checks that the image builds.
  - A new push to a pull request cancels the run of its previous commit.
  - The Linux builds keep their ccache between the pushes of a pull request, so only its first run compiles everything.
- `docs.yml` runs when the documentation changes: it builds [the site](#documentation-site) on a pull request, and publishes it from `main`. It needs *Settings > Pages > Source* set to *GitHub Actions*.
- `docker.yml` runs on each push to `main` or `dev` (a merged pull request), builds the image and pushes it to Docker Hub:
  - from `main`: `latest`, `<version>` and `sha-<commit>`;
  - from `dev`: `dev` and `dev-sha-<commit>`.

  It needs the `DOCKERHUB_USERNAME` and `DOCKERHUB_TOKEN` repository secrets.

### Version

`zestdb --version` prints the version. Each push to `main` takes the next one: `docker.yml` adds one to the last number published (`1.0.0`, `1.0.1`...), puts the git tag `v<version>` on the commit, then builds the image with this version. Nothing has to be edited.

For a new minor or major version, change `project(ZestDB VERSION 1.0 ...)` in `CMakeLists.txt` in a pull request: the last number starts again at 0.

The other builds print `1.0-dev`, and the image of `dev` prints `1.0-dev-<commit>`. To build a given version yourself: `cmake -DZESTDB_VERSION=1.0.0 ...`, or `docker build --build-arg VERSION=1.0.0 .`

## Documentation site

The pages of `docs/` are published on <https://zestdb-hq.github.io/ZestDB/> by [Zensical](https://zensical.org), configured in `mkdocs.yml`. To preview it on <http://localhost:8000>:
```bash
pip install -r requirements-docs.txt
zensical serve
```

`zensical build --strict` fails on a broken link. Two differences with GitHub when you write a page:

- a list needs an empty line before it, or the site shows it as plain text;
- a link to a file outside `docs/` must be a full GitHub URL.

## Branches

| Branch | Role | Receives pull requests from |
| --- | --- | --- |
| `main` | Released code; each merge publishes `latest` | `release/*` and `hotfix/*` branches (or `dev`) |
| `dev` | Integration of the next release; each merge publishes `dev` | feature branches, and `main` after a hotfix |
| anything else | Work in progress, no rules | |

`main` and `dev` are protected by two repository rulesets:

- no direct push: every change goes through a pull request (no approval required);
- the checks must pass: `build`, `build-windows` and `docker` on both, plus `format`, `clang-tidy`, `sanitize-asan` and `sanitize-tsan` on `dev` (`coverage` is informative);
- review threads must be resolved;
- no force-push, no deletion.

The branch must be up to date with its target, and only merge commits are allowed. This keeps `main` and `dev` sharing their history, which squashing would break.

## Project structure

```
├── CMakeLists.txt                # build definition, fetches the dependencies
├── Makefile                      # build / test / run / format targets (wraps CMake)
├── config.yaml                   # runtime configuration
├── Dockerfile                    # multi-stage image build
├── docker/config.yaml            # default configuration of the image
├── .github/workflows/            # CI, Docker Hub and documentation pipelines
├── docs/                         # documentation
├── mkdocs.yml                    # documentation site (with requirements-docs.txt)
├── src/                          # C++ source
│   ├── ZestDB.{hpp,cpp}          # main facade, data operations, WAL
│   ├── Commands.cpp              # command parsing and the name → handler table
│   ├── Config.cpp                # loading, reloading and changing the configuration
│   ├── Archive.cpp               # archive creation, restore and listing
│   ├── Auth.cpp                  # tokens, roles, lockout, address filter
│   ├── Metrics.cpp               # Prometheus metrics served at /metrics
│   ├── RateLimiter.{hpp,cpp}     # per-user token buckets (rate and bandwidth limits)
│   ├── ReplicationLog.{hpp,cpp}  # in-memory history of writes for the replicas and observers
│   ├── ExpiryQueue.hpp           # expiry dates in order, for `observe ... on expire`
│   ├── Replicator.{hpp,cpp}      # replica: link to the primary, full sync, stream
│   ├── ScriptEngine.{hpp,cpp}    # Lua scripts, functions and triggers
│   ├── Server.{hpp,cpp}          # Asio TCP/SSL server, protocol and observers
│   ├── Settings.hpp              # settings, result codes, validation rules
│   ├── ShardManager.{hpp,cpp}    # shard routing and parallel bulk ops
│   ├── Shard.{hpp,cpp}           # per-shard storage engine + compactor
│   ├── IndexManager.{hpp,cpp}    # key index, in memory and in the INDEX file
│   ├── KeyHash.hpp               # hashes that give a key its shard
│   ├── KeyTree.{hpp,cpp}         # B+tree of the keys, used by the index
│   ├── StorageManager.{hpp,cpp}  # segment lifecycle management
│   ├── DataSegment.{hpp,cpp}     # append-only value segments
│   ├── LRUCache.{hpp,cpp}        # per-shard LRU cache
│   ├── WAL.{hpp,cpp}             # write-ahead log
│   ├── JsonPointer.{hpp,cpp}     # reads and changes one part of a JSON text
│   ├── PerfMonitoring.{hpp,cpp}  # statistics counters
│   ├── ThreadPool.{hpp,cpp}      # parallel task execution
│   ├── Logger.{hpp,cpp}          # multi-level colored logging
│   ├── File.hpp                  # open, lock and fsync helpers
│   ├── Checksum.hpp              # CRC-32 helper (zlib)
│   ├── main.cpp                  # entry point, REPL, signal handling
│   └── lib/                      # vendored third-party headers
├── tests/                        # Catch2 tests, and shutdown.sh for the real server
├── examples/                     # Lua scripts, Python scripts (recipes, transactions, observe), Docker Compose examples (app, full, monitoring, replication, tls)
└── benchmark/                    # Python benchmark scripts
```
