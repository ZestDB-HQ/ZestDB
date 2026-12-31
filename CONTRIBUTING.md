# Contributing

Bug reports, ideas and pull requests are welcome.

- **A bug:** open an [issue](https://github.com/ZestDB-HQ/ZestDB/issues) with the version (`zestdb --version`), your system, the steps to reproduce it and the server's log.
- **An idea or a question:** start a [discussion](https://github.com/ZestDB-HQ/ZestDB/discussions). Do it before writing a large change too, so that no work is lost.
- **A vulnerability:** do not open an issue, follow the [security policy](SECURITY.md).

## Sending a change

1. Fork the repository, and create a branch from `dev`.
2. Build and test it with `make` and `make tests`. [Building and testing](docs/building.md) lists the requirements and the Windows commands.
3. Format the code with `make format` (clang-format 21).
4. Open a pull request into `dev`: GitHub suggests `main`, which only receives the releases, so change the base branch.

A maintainer has to approve the CI run of a pull request that comes from a fork. The CI builds and tests on Linux and Windows, then checks the format, clang-tidy and the sanitizers. Every check must pass, and every review comment must be resolved, before the merge.

## What to include

- **One subject per pull request.** A small one is reviewed faster.
- **A test** for new behaviour, or one that fails without the fix. A test that starts a server takes its port from `testPort()`, as the tests run at the same time.
- **The documentation** in `docs/`, when a command, a setting, a return code or a file format changes.
- **Commit messages** in English: one sentence that says what the change does, such as `Keep damaged WALs`. They become the notes of the next release.
- **No version number to change:** the release takes the next one by itself.

A database written by an older version must still open. If your change touches the files on disk, the network protocol or the replication, say so in the pull request.

By contributing, you agree that your work is published under the [MIT license](LICENSE).
