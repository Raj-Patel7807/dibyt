#!/usr/bin/env bash
# Validation and performance run with the real programs over TCP (DFP/1 inside TLS 1.3):
#   A. one large file           (DIBYT_PERF_LARGE_MIB, default 512 MiB)
#   B. many small files         (DIBYT_PERF_SMALL_COUNT x 4 KiB, default 5000)
#   C. edge cases: empty files, binary, Unicode names, a 40-level deep tree
#   D. the same large set with network delay and loss on loopback (needs tc + NET_ADMIN;
#      reported as skipped otherwise)
#   E. a source file changed after publishing: the fetch must fail and must not leave that
#      file complete in the destination
# Every finished download is compared with its source by SHA-256. For each run it prints
# wall time, throughput, receiver CPU time and peak memory, and sender peak memory.
# Usage: validate_perf.sh <dibyt> <dibyt-server>     (Linux; needs GNU time at /usr/bin/time)
set -euo pipefail

DIBYT="$1"
SERVER="$2"
LARGE_MIB="${DIBYT_PERF_LARGE_MIB:-512}"
SMALL_COUNT="${DIBYT_PERF_SMALL_COUNT:-5000}"
WORK="$(mktemp -d)"
SERVER_PID=""
NETEM=0

cleanup() {
    stop_server
    [ "$NETEM" = 0 ] || tc qdisc del dev lo root 2> /dev/null || true
    rm -rf "$WORK"
}
fail() { echo "FAILED: $*" >&2; exit 1; }
trap cleanup EXIT

printf 'perf-test-token-0123456789abcdef\n' > "$WORK/token"

stop_server() {
    if [ -n "$SERVER_PID" ] && kill -0 "$SERVER_PID" 2> /dev/null; then
        SERVER_HWM="$(awk '/VmHWM/ {print $2}' "/proc/$SERVER_PID/status")"
        kill -TERM "$SERVER_PID"
        wait "$SERVER_PID" 2> /dev/null || true
    fi
    SERVER_PID=""
}

# serve <name> <source dir>: publishes into a fresh database and starts the server; sets COLLECTION, PORT
serve() {
    local db="$WORK/$1.db"
    COLLECTION="$("$DIBYT" publish --path "$2" --name "$1" --db "$db" --json |
        sed -n 's/.*"collection_id": "\(col_[0-9A-Z]*\)".*/\1/p')"
    [ -n "$COLLECTION" ] || fail "publish $1"
    PORT=$((20000 + RANDOM % 30000))
    "$SERVER" --port "$PORT" --db "$db" --token-file "$WORK/token" --no-api > "$WORK/$1.server.log" 2>&1 &
    SERVER_PID=$!
    for _ in $(seq 1 100); do
        grep -q "listening on" "$WORK/$1.server.log" && return 0
        kill -0 "$SERVER_PID" 2> /dev/null || break
        sleep 0.1
    done
    fail "server for $1 did not start: $(cat "$WORK/$1.server.log")"
}

hashes() {
    (cd "$1" && find . -path ./.dibyt-staging -prune -o -type f -print0 | LC_ALL=C sort -z | xargs -0 -r sha256sum)
}

# run <name> <source dir>: download, check hashes, print one result line
run() {
    serve "$1" "$2"
    local dest="$WORK/$1.out" bytes
    bytes="$(du -sb --apparent-size "$2" | cut -f1)"
    /usr/bin/time -f '%e %U %S %M' -o "$WORK/$1.time" \
        "$DIBYT" fetch --collection "$COLLECTION" --dest "$dest" --host 127.0.0.1 --port "$PORT" \
        --token-file "$WORK/token" > "$WORK/$1.fetch.log" 2>&1 || fail "$1 fetch: $(tail -5 "$WORK/$1.fetch.log")"
    stop_server
    diff <(hashes "$2") <(hashes "$dest") > /dev/null || fail "$1: downloaded files differ from the source"
    read -r wall user sys rss < "$WORK/$1.time"
    awk -v n="$1" -v b="$bytes" -v w="$wall" -v u="$user" -v s="$sys" -v r="$rss" -v h="$SERVER_HWM" \
        -v f="$(hashes "$2" | wc -l)" 'BEGIN {
        printf "%-10s files=%-6d bytes=%-11d wall=%6.2fs  %7.1f MiB/s  recv_cpu=%5.2fs  recv_rss=%4d MiB  send_rss=%4d MiB  sha256=OK\n",
            n, f, b, w, (w > 0 ? b / 1048576 / w : 0), u + s, r / 1024, h / 1024 }'
}

echo "environment: $(uname -srm); $(nproc) CPUs; $(awk '/MemTotal/ {printf "%d MiB", $2/1024}' /proc/meminfo); $("$DIBYT" --version | head -n 1)"

# A. Large file.
mkdir -p "$WORK/large"
head -c "$((LARGE_MIB * 1048576))" /dev/urandom > "$WORK/large/big.bin"
run large "$WORK/large"

# B. Many small files in 50 folders.
mkdir -p "$WORK/small"
for d in $(seq 1 50); do mkdir -p "$WORK/small/d$d"; done
head -c "$((SMALL_COUNT * 4096))" /dev/urandom | split -b 4096 -a 5 - "$WORK/small/f"
i=0
for f in "$WORK"/small/f*; do mv "$f" "$WORK/small/d$((i % 50 + 1))/"; i=$((i + 1)); done
run small "$WORK/small"

# C. Edge cases.
E="$WORK/edge"
deep="$E/deep"; for i in $(seq 1 40); do deep="$deep/l$i"; done
mkdir -p "$deep" "$E/données/日本語" "$E/empty-dir-sibling"
: > "$E/empty.dat"; : > "$deep/empty-deep.txt"
printf 'deep\n' > "$deep/leaf.txt"
head -c 1000003 /dev/urandom > "$E/données/日本語/binary é.bin"
printf '\x00\xff\x00binary\n' > "$E/empty-dir-sibling/nul.bin"
printf 'spaces\n' > "$E/name with  spaces.txt"
run edge "$E"

# D. Network delay and loss on loopback.
if command -v tc > /dev/null && tc qdisc add dev lo root netem delay 20ms 5ms loss 1% 2> /dev/null; then
    NETEM=1
    rm -f "$WORK/large/big.bin"
    head -c "$((64 * 1048576))" /dev/urandom > "$WORK/large/big.bin"
    run netem "$WORK/large"
    tc qdisc del dev lo root; NETEM=0
else
    echo "netem      SKIPPED (needs tc and CAP_NET_ADMIN)"
fi

# E. Source changed after publishing (same size, same mtime: only the hash differs).
M="$WORK/mutate"
mkdir -p "$M"
head -c 3000000 /dev/urandom > "$M/changing.bin"
printf 'stable\n' > "$M/stable.txt"
serve mutate "$M"
stamp="$(stat -c %y "$M/changing.bin")"
printf 'X' | dd of="$M/changing.bin" bs=1 seek=2999990 conv=notrunc status=none
touch -d "$stamp" "$M/changing.bin"
set +e
"$DIBYT" fetch --collection "$COLLECTION" --dest "$WORK/mutate.out" --host 127.0.0.1 --port "$PORT" \
    --token-file "$WORK/token" > "$WORK/mutate.fetch.log" 2>&1
status=$?
set -e
stop_server
[ "$status" -ne 0 ] || fail "fetch of a changed source reported success"
[ ! -e "$WORK/mutate.out/changing.bin" ] || fail "changed file was finalized in the destination"
echo "mutate     changed source refused (exit $status); no incomplete file marked complete"

echo "validate_perf passed"
