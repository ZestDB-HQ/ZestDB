#!/bin/bash
# Runs the real server ($1) and checks that it exits by itself, with its data on disk, on SIGTERM and on `quit`.
set -u
bin=$(realpath "$1")
dir=$(mktemp -d)
cd "$dir" || exit 1
trap 'kill -9 $pid 2>/dev/null; rm -rf "$dir"' EXIT
printf 'DbPath: ./db\nDBPort: 18331\nWebPort: 18332\nAutoArchiveSaving: false\n' > config.yaml
mkfifo in

fail() { echo "FAILED: $1"; cat log; exit 1; }

start() {
    "$bin" < in > log 2>&1 & pid=$!
    exec 3> in # keeps stdin open
    for _ in $(seq 300); do
        (exec 4<> /dev/tcp/127.0.0.1/18332) 2>/dev/null && return
        sleep 0.1
    done
    fail "the server did not start"
}

wait_log() {
    for _ in $(seq 100); do grep -q "$1" log && return; sleep 0.1; done
    fail "no '$1' in the output"
}

expect_exit() {
    for _ in $(seq 300); do
        if ! kill -0 $pid 2>/dev/null; then
            wait $pid; code=$?
            [ $code = 0 ] || fail "$1: exit code $code"
            [ -f db/shards/CLEAN ] || fail "$1: the stop was not clean"
            exec 3>&-
            return
        fi
        sleep 0.1
    done
    fail "$1: still running after 30 s"
}

start
echo 's key "kept"' >&3
wait_log '"code":0'
if [ -r /proc/$pid/limits ]; then # started with fewer files than the system allows
    read -r soft hard < <(awk '/open files/ { print $4, $5 }' /proc/$pid/limits)
    [ "$soft" = "$hard" ] || fail "the limit of open files is $soft, not $hard"
fi
kill -TERM $pid
expect_exit "SIGTERM with stdin open"

start
echo 'g key' >&3
wait_log 'kept'
echo 'quit' >&3
expect_exit "quit"

start
exec 3>&- # end of input: the console ends, the server keeps running
sleep 0.5
kill -0 $pid 2>/dev/null || fail "the end of input stopped the server"
kill -TERM $pid
expect_exit "SIGTERM after the end of input"

grep -q $'\x1b' log && fail "colors in a log that is not a terminal"

echo quit > early # read before the HTTP server listens
"$bin" < early > log 2>&1 & pid=$!
expect_exit "quit at startup"
echo "ok"
