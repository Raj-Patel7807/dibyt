#!/usr/bin/env bash
# Crash and recovery with real processes:
#   1. The receiver (`dibyt fetch`) is killed with SIGKILL mid-transfer;
#      `dibyt resume` finishes from the verified blocks.
#   2. Ctrl+C (SIGINT) pauses a fetch (exit 5); `dibyt cancel` deletes partials;
#      a second cancel is harmless and resume is refused.
#   3. The sender (`dibyt-server`) is killed with SIGKILL mid-transfer; after it
#      restarts on the same port, `dibyt resume` finishes the transfer.
#   4. Disk full (only when DIBYT_E2E_SMALL_DIR points at a small filesystem):
#      fetch fails with a storage error (the free-space check runs before any write)
#      and publishes nothing.
# Usage: crash_resume.sh <path/to/dibyt> <path/to/dibyt-server>
set -euo pipefail

DIBYT="$1"
SERVER="$2"
WORK="$(mktemp -d)"
SERVER_PID=""
FETCH_PID=""

cleanup() {
    for pid in "$FETCH_PID" "$SERVER_PID"; do
        if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
            kill -KILL "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
        fi
    done
    rm -rf "$WORK"
}
trap cleanup EXIT

fail() {
    echo "FAILED: $*" >&2
    exit 1
}

SRC="$WORK/published"
mkdir -p "$SRC/sub"
head -c 201326599 /dev/urandom > "$SRC/big.bin" # 192 MiB + 7 bytes
head -c 300001 /dev/urandom > "$SRC/sub/small.bin"

PUBLISH_JSON="$("$DIBYT" publish --path "$SRC" --name crash --db "$WORK/server.db" --json)"
COLLECTION="$(printf '%s\n' "$PUBLISH_JSON" | sed -n 's/.*"collection_id": "\(col_[0-9A-Z]*\)".*/\1/p')"
[[ -n "$COLLECTION" ]] || fail "publish did not report a collection id: $PUBLISH_JSON"
TOKEN_FILE="$WORK/token"
printf 'crash-test-token-0123456789abcdef\n' > "$TOKEN_FILE"

# Starts dibyt-server on $1 (or a free random port when empty); sets PORT.
start_server() {
    local wanted="${1:-}"
    PORT=""
    for _ in $(seq 1 20); do
        local candidate="${wanted:-$((20000 + RANDOM % 30000))}"
        : > "$WORK/server.log"
        "$SERVER" --port "$candidate" --db "$WORK/server.db" --token-file "$TOKEN_FILE" \
            >> "$WORK/server.log" 2>&1 &
        SERVER_PID=$!
        for _ in $(seq 1 50); do
            if grep -q "listening on" "$WORK/server.log"; then
                PORT="$candidate"
                return 0
            fi
            kill -0 "$SERVER_PID" 2>/dev/null || break
            sleep 0.1
        done
        kill -KILL "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
        SERVER_PID=""
        [[ -n "$wanted" ]] && sleep 0.5
    done
    fail "dibyt-server did not start: $(cat "$WORK/server.log")"
}

# Starts a fetch into $1 in the background; logs go to $1.log.
start_fetch() {
    "$DIBYT" fetch --collection "$COLLECTION" --dest "$1" --host 127.0.0.1 --port "$PORT" \
        --token-file "$TOKEN_FILE" --workers 2 > "$1.out" 2> "$1.log" &
    FETCH_PID=$!
}

# Waits until a staged .part file in $1 holds at least 16 MiB.
wait_for_progress() {
    for _ in $(seq 1 1000); do
        local biggest
        # The staging folder may not exist yet; that is not an error here.
        biggest="$(find "$1/.dibyt-staging" -name '*.part' -size +16M 2>/dev/null | head -n 1 || true)"
        [[ -n "$biggest" ]] && return 0
        kill -0 "$FETCH_PID" 2>/dev/null || fail "fetch ended before it could be interrupted: $(cat "$1.log")"
        sleep 0.01
    done
    fail "fetch made no progress: $(cat "$1.log")"
}

transfer_id_of() {
    sed -n 's/^Transfer \(trf_[0-9A-Z]*\) started.*/\1/p' "$1.log" | head -n 1
}

hashes() {
    (cd "$1" && find . -path ./.dibyt-staging -prune -o -type f -print0 \
        | LC_ALL=C sort -z | xargs -0 sha256sum)
}

start_server ""

# 1. Receiver killed mid-transfer, then resumed.
DEST="$WORK/recv_kill"
start_fetch "$DEST"
wait_for_progress "$DEST"
kill -KILL "$FETCH_PID"
wait "$FETCH_PID" 2>/dev/null || true
FETCH_PID=""
ID="$(transfer_id_of "$DEST")"
[[ -n "$ID" ]] || fail "no transfer id printed: $(cat "$DEST.log")"
[[ ! -e "$DEST/big.bin" ]] || fail "unfinished file was published before the crash"
"$DIBYT" resume --transfer "$ID" --dest "$DEST" --token-file "$TOKEN_FILE" --json > "$DEST.resume" 2>&1 \
    || fail "resume after receiver crash: $(cat "$DEST.resume")"
diff <(hashes "$SRC") <(hashes "$DEST") || fail "files differ after receiver crash + resume"
DOWNLOADED="$(sed -n 's/.*"bytes_downloaded": \([0-9]*\).*/\1/p' "$DEST.resume")"
[[ -n "$DOWNLOADED" && "$DOWNLOADED" -lt 201626600 ]] || fail "resume downloaded everything again: $DOWNLOADED"
[[ -z "$(find "$DEST/.dibyt-staging" -name '*.part')" ]] || fail "partial files left after completion"
echo "receiver crash: resumed, ${DOWNLOADED} bytes fetched again"

# 2. Ctrl+C pauses; cancel cleans up; commands are idempotent.
DEST="$WORK/recv_int"
start_fetch "$DEST"
wait_for_progress "$DEST"
kill -INT "$FETCH_PID"
set +e
wait "$FETCH_PID"
status=$?
set -e
FETCH_PID=""
[[ $status -eq 5 ]] || fail "Ctrl+C: expected exit 5 (paused), got $status: $(cat "$DEST.log")"
ID="$(transfer_id_of "$DEST")"
"$DIBYT" pause --transfer "$ID" --dest "$DEST" | grep -q "already paused" || fail "second pause"
"$DIBYT" cancel --transfer "$ID" --dest "$DEST" > /dev/null || fail "cancel paused transfer"
[[ -z "$(find "$DEST/.dibyt-staging" -name '*.part')" ]] || fail "cancel left partial files"
"$DIBYT" cancel --transfer "$ID" --dest "$DEST" | grep -q "already canceled" || fail "second cancel"
set +e
"$DIBYT" resume --transfer "$ID" --dest "$DEST" --token-file "$TOKEN_FILE" > /dev/null 2>&1
status=$?
set -e
[[ $status -eq 1 ]] || fail "resume after cancel: expected exit 1, got $status"
echo "ctrl+c: paused (exit 5), canceled, repeated commands are no-ops"

# 3. Sender killed mid-transfer, restarted, then resumed.
DEST="$WORK/recv_sender"
start_fetch "$DEST"
wait_for_progress "$DEST"
kill -KILL "$SERVER_PID"
wait "$SERVER_PID" 2>/dev/null || true
SERVER_PID=""
set +e
wait "$FETCH_PID"
status=$?
set -e
FETCH_PID=""
[[ $status -eq 2 ]] || fail "sender crash: expected exit 2 (network), got $status: $(cat "$DEST.log")"
ID="$(transfer_id_of "$DEST")"
OLD_PORT="$PORT"
start_server "$OLD_PORT"
"$DIBYT" resume --transfer "$ID" --dest "$DEST" --token-file "$TOKEN_FILE" > "$DEST.resume" 2>&1 \
    || fail "resume after sender restart: $(cat "$DEST.resume")"
diff <(hashes "$SRC") <(hashes "$DEST") || fail "files differ after sender crash + resume"
echo "sender crash: resumed after restart"

# 4. Disk full.
if [[ -n "${DIBYT_E2E_SMALL_DIR:-}" ]]; then
    DEST="$DIBYT_E2E_SMALL_DIR/recv_full"
    set +e
    "$DIBYT" fetch --collection "$COLLECTION" --dest "$DEST" --host 127.0.0.1 --port "$PORT" \
        --token-file "$TOKEN_FILE" > "$WORK/full.log" 2>&1
    status=$?
    set -e
    [[ $status -eq 4 ]] || fail "disk full: expected exit 4 (storage), got $status: $(cat "$WORK/full.log")"
    [[ ! -e "$DEST/big.bin" ]] || fail "disk full: a partial file was published"
    rm -rf "$DEST"
    echo "disk full: storage error, nothing published"
else
    echo "disk full: skipped (set DIBYT_E2E_SMALL_DIR to a small filesystem)"
fi

kill -TERM "$SERVER_PID"
wait "$SERVER_PID" || fail "dibyt-server exited with an error on SIGTERM"
SERVER_PID=""
echo "[SMOKE_TEST_PASSED] Crash, pause and cancel recovery across processes."
