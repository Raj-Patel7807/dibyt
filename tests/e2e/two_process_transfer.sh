#!/usr/bin/env bash
# End-to-end test with two independent processes:
#   1. `dibyt publish --db` records a folder in the publisher's state database.
#   2. `dibyt-server` (process 1) serves it over TCP on loopback.
#   3. `dibyt fetch --collection` (process 2) downloads it into another folder.
# Passes when every downloaded file has the same SHA-256 as its source.
# Usage: two_process_transfer.sh <path/to/dibyt> <path/to/dibyt-server>
set -euo pipefail

DIBYT="$1"
SERVER="$2"
WORK="$(mktemp -d)"
SERVER_PID=""

cleanup() {
    if [[ -n "$SERVER_PID" ]] && kill -0 "$SERVER_PID" 2>/dev/null; then
        kill -TERM "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT

fail() {
    echo "FAILED: $*" >&2
    exit 1
}

# Source folder: nested folders, an empty file, binary data, a 9 MiB file and Unicode names.
SRC="$WORK/published"
mkdir -p "$SRC/a/b/c" "$SRC/données" "$SRC/large"
printf 'hello\n' > "$SRC/readme.txt"
: > "$SRC/empty.dat"
head -c 70001 /dev/urandom > "$SRC/a/b/c/nested.bin"
head -c 9437191 /dev/urandom > "$SRC/large/big.bin"
printf '\xe2\x9c\x93 unicode\n' > "$SRC/données/日本語 file.txt"

# Publish into the server's state database.
PUBLISH_JSON="$("$DIBYT" publish --path "$SRC" --name demo --db "$WORK/server.db" --json)"
COLLECTION="$(printf '%s\n' "$PUBLISH_JSON" | sed -n 's/.*"collection_id": "\(col_[0-9A-Z]*\)".*/\1/p')"
[[ -n "$COLLECTION" ]] || fail "publish did not report a collection id: $PUBLISH_JSON"

TOKEN_FILE="$WORK/token"
printf 'e2e-test-token-0123456789abcdef\n' > "$TOKEN_FILE"

# Start the server on a free port (retry if the random port is taken).
PORT=""
for _ in $(seq 1 20); do
    candidate=$((20000 + RANDOM % 30000))
    "$SERVER" --port "$candidate" --db "$WORK/server.db" --token-file "$TOKEN_FILE" \
        > "$WORK/server.log" 2>&1 &
    SERVER_PID=$!
    for _ in $(seq 1 50); do
        if grep -q "listening on" "$WORK/server.log"; then
            PORT="$candidate"
            break
        fi
        kill -0 "$SERVER_PID" 2>/dev/null || break
        sleep 0.1
    done
    [[ -n "$PORT" ]] && break
    kill -TERM "$SERVER_PID" 2>/dev/null || true
    wait "$SERVER_PID" 2>/dev/null || true
    SERVER_PID=""
done
[[ -n "$PORT" ]] || fail "dibyt-server did not start: $(cat "$WORK/server.log")"

# A wrong token is refused and nothing is written.
BAD_TOKEN="$WORK/bad-token"
printf 'not-the-right-token-000000\n' > "$BAD_TOKEN"
set +e
"$DIBYT" fetch --collection "$COLLECTION" --dest "$WORK/denied" --host 127.0.0.1 --port "$PORT" \
    --token-file "$BAD_TOKEN" > "$WORK/denied.log" 2>&1
status=$?
set -e
[[ $status -eq 2 ]] || fail "wrong token: expected exit 2, got $status: $(cat "$WORK/denied.log")"
[[ ! -e "$WORK/denied/readme.txt" ]] || fail "wrong token still wrote files"

# Download with the right token.
DEST="$WORK/received"
"$DIBYT" fetch --collection "$COLLECTION" --dest "$DEST" --host 127.0.0.1 --port "$PORT" \
    --token-file "$TOKEN_FILE" --workers 3 --json > "$WORK/fetch.json" \
    || fail "fetch failed: $(cat "$WORK/fetch.json")"
grep -q '"files_transferred": 5' "$WORK/fetch.json" || fail "unexpected fetch output: $(cat "$WORK/fetch.json")"

# Compare SHA-256 of every file (paths relative to each root, staging folder excluded).
hashes() {
    (cd "$1" && find . -path ./.dibyt-staging -prune -o -type f -print0 \
        | LC_ALL=C sort -z | xargs -0 sha256sum)
}
diff <(hashes "$SRC") <(hashes "$DEST") || fail "downloaded files differ from the source"
[[ "$(hashes "$SRC" | wc -l)" -eq 5 ]] || fail "expected 5 source files"

# The server shuts down cleanly on SIGTERM.
kill -TERM "$SERVER_PID"
wait "$SERVER_PID" || fail "dibyt-server exited with an error on SIGTERM"
SERVER_PID=""

echo "[SMOKE_TEST_PASSED] Two-process transfer over TCP: 5 files, SHA-256 identical."
