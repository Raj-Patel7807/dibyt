#!/usr/bin/env bash
# Self-hosted local mode with no cloud account, using only the real binaries:
# init -> config -> publish -> collections -> dibyt-server (data plane + local API)
# -> status -> local API queries and security checks -> fetch -> transfers/status
# -> controls on a finished transfer -> port conflict -> clean shutdown.
# Usage: local_mode.sh <path/to/dibyt> <path/to/dibyt-server>
set -euo pipefail

DIBYT="$1"
SERVER="$2"
WORK="$(mktemp -d)"
H="$WORK/home"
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

expect_exit() { # <code> <command...>
    local want="$1"
    shift
    set +e
    "$@" > "$WORK/last.out" 2>&1
    local got=$?
    set -e
    [[ $got -eq $want ]] || fail "expected exit $want, got $got: $* :: $(cat "$WORK/last.out")"
}

# Raw HTTP/1.1 over bash /dev/tcp: http <method> <path> [extra header lines...]
http() {
    local method="$1" path="$2"
    shift 2
    exec 3<>"/dev/tcp/127.0.0.1/$API_PORT"
    {
        printf '%s %s HTTP/1.1\r\n' "$method" "$path"
        for h in "$@"; do printf '%s\r\n' "$h"; done
        printf 'Content-Length: 0\r\n\r\n'
    } >&3
    cat <&3
    exec 3>&-
}

SRC="$WORK/published"
mkdir -p "$SRC/sub"
head -c 2000003 /dev/urandom > "$SRC/data.bin"
printf 'hello\n' > "$SRC/sub/note.txt"

# 1. init creates the home once; the token file is owner-only.
"$DIBYT" init --home "$H" --json > "$WORK/init.json"
grep -q '"created":true' "$WORK/init.json" || fail "first init: $(cat "$WORK/init.json")"
"$DIBYT" init --home "$H" --json | grep -q '"created":false' || fail "second init changed something"
[[ "$(stat -c %a "$H/token")" == "600" ]] || fail "token file mode is $(stat -c %a "$H/token")"
TOKEN="$(head -n 1 "$H/token")"

# 2. config: pick free-looking ports; invalid values are rejected.
DATA_PORT=$((20000 + RANDOM % 20000))
API_PORT=$((DATA_PORT + 1))
"$DIBYT" config set data_port "$DATA_PORT" --home "$H" > /dev/null
"$DIBYT" config set api_port "$API_PORT" --home "$H" > /dev/null
"$DIBYT" config show --home "$H" --json | grep -q "\"api_port\":\"$API_PORT\"" || fail "config show"
expect_exit 1 "$DIBYT" config set api_origins '*' --home "$H"
expect_exit 1 "$DIBYT" config set data_port 0 --home "$H"
expect_exit 1 "$DIBYT" collections list --home "$WORK/missing-home"

# 3. publish is local: it records the collection in the agent database.
"$DIBYT" publish --path "$SRC" --name demo --home "$H" --json > "$WORK/publish.json"
COLLECTION="$(sed -n 's/.*"collection_id": "\(col_[0-9A-Z]*\)".*/\1/p' "$WORK/publish.json")"
[[ -n "$COLLECTION" ]] || fail "publish: $(cat "$WORK/publish.json")"
"$DIBYT" collections list --home "$H" | grep -q "$COLLECTION" || fail "collections list"
"$DIBYT" collections show "$COLLECTION" --home "$H" --json | grep -q '"path":"sub/note.txt"' \
    || fail "collections show"

# 4. status before the server runs.
"$DIBYT" status --home "$H" --json > "$WORK/status0.json"
grep -q '"collections":1' "$WORK/status0.json" || fail "status count: $(cat "$WORK/status0.json")"
grep -q '"reachable":false' "$WORK/status0.json" || fail "data plane reported up before start"

# 5. dibyt-server with the home: data plane + local API.
expect_exit 1 "$SERVER" --home "$WORK/missing-home"
"$SERVER" --home "$H" > "$WORK/server.log" 2>&1 &
SERVER_PID=$!
for _ in $(seq 1 50); do
    grep -q "local API on" "$WORK/server.log" && break
    kill -0 "$SERVER_PID" 2>/dev/null || fail "server exited: $(cat "$WORK/server.log")"
    sleep 0.1
done
grep -q "local API on http://127.0.0.1:$API_PORT" "$WORK/server.log" || fail "server: $(cat "$WORK/server.log")"
"$DIBYT" status --home "$H" --json > "$WORK/status1.json"
grep -q '"reachable":true' "$WORK/status1.json" && grep -q '"healthy":true' "$WORK/status1.json" \
    || fail "status with server running: $(cat "$WORK/status1.json")"

# 6. Local API: real data, auth, Host and Origin checks, no publishing route.
http GET /api/v1/status "Host: 127.0.0.1" "Authorization: Bearer $TOKEN" > "$WORK/api.txt"
head -n 1 "$WORK/api.txt" | grep -q "200 OK" && grep -q '"collections":1' "$WORK/api.txt" \
    || fail "api status: $(cat "$WORK/api.txt")"
http GET "/api/v1/collections/$COLLECTION" "Host: localhost" "Authorization: Bearer $TOKEN" \
    | grep -q '"path":"data.bin"' || fail "api collection detail"
http GET /api/v1/status "Host: 127.0.0.1" | head -n 1 | grep -q " 401 " || fail "api without token"
http GET /api/v1/status "Host: attacker.example" "Authorization: Bearer $TOKEN" | head -n 1 | grep -q " 403 " \
    || fail "api with foreign Host"
http GET /api/v1/status "Host: 127.0.0.1" "Origin: https://attacker.example" "Authorization: Bearer $TOKEN" \
    | head -n 1 | grep -q " 403 " || fail "api with foreign Origin"
http GET /api/v1/status "Host: 127.0.0.1" "Origin: http://localhost:3000" "Authorization: Bearer $TOKEN" \
    | grep -q "Access-Control-Allow-Origin: http://localhost:3000" || fail "api CORS for allowed origin"
http POST /api/v1/collections "Host: 127.0.0.1" "Authorization: Bearer $TOKEN" | head -n 1 | grep -q " 405 " \
    || fail "api publish route must not exist"

# 7. fetch from the self-hosted server over TLS; the transfer is listed afterwards.
#    A wrong --fingerprint is refused before the token is sent.
FP="$(sed -n 's/^TLS fingerprint sha256:\([0-9a-f]\{64\}\).*/\1/p' "$WORK/server.log")"
[[ ${#FP} -eq 64 ]] || fail "server did not print its TLS fingerprint: $(cat "$WORK/server.log")"
[[ "$(stat -c %a "$H/tls/server.key")" == "600" ]] || fail "TLS key mode is $(stat -c %a "$H/tls/server.key")"
if "$DIBYT" fetch --collection "$COLLECTION" --dest "$WORK/wrong_pin" --port "$DATA_PORT" --token-file "$H/token" \
        --fingerprint "$(printf '0%.0s' $(seq 1 64))" --home "$H" > "$WORK/pin.out" 2>&1; then
    fail "a wrong TLS fingerprint must be refused"
fi
grep -q "does not match the expected fingerprint" "$WORK/pin.out" || fail "pin error: $(cat "$WORK/pin.out")"
DEST="$WORK/received"
"$DIBYT" fetch --collection "$COLLECTION" --dest "$DEST" --port "$DATA_PORT" --token-file "$H/token" \
    --fingerprint "sha256:$FP" --home "$H" --json > "$WORK/fetch.json" 2> "$WORK/fetch.log" || fail "fetch: $(cat "$WORK/fetch.log")"
cmp "$SRC/data.bin" "$DEST/data.bin" || fail "fetched file differs"
ID="$(sed -n 's/.*"transfer_id": "\(trf_[0-9A-Z]*\)".*/\1/p' "$WORK/fetch.json")"
[[ -n "$ID" ]] || fail "no transfer id: $(cat "$WORK/fetch.json")"
"$DIBYT" transfers list --home "$H" | grep -q "$ID  completed" || fail "transfers list"
"$DIBYT" status --transfer "$ID" --home "$H" --json | grep -q '"files_verified":2' || fail "transfer status"
http GET /api/v1/transfers "Host: 127.0.0.1" "Authorization: Bearer $TOKEN" | grep -q "\"id\":\"$ID\"" \
    || fail "api transfers"

# 8. Controls on a finished transfer are refused; --dest is looked up from the home.
http POST "/api/v1/transfers/$ID/pause" "Host: 127.0.0.1" "Authorization: Bearer $TOKEN" | head -n 1 \
    | grep -q " 409 " || fail "api pause of a completed transfer"
expect_exit 1 "$DIBYT" retry --transfer "$ID" --home "$H"
grep -q "only a failed transfer can be retried" "$WORK/last.out" || fail "retry message: $(cat "$WORK/last.out")"
expect_exit 1 "$DIBYT" cancel --transfer "$ID" --home "$H"
expect_exit 1 "$DIBYT" pause --transfer trf_01JUNKNOWN0000000000000000 --home "$H"

# 9. A second server on the same ports fails cleanly; SIGTERM stops the first.
expect_exit 2 "$SERVER" --home "$H"
kill -TERM "$SERVER_PID"
wait "$SERVER_PID" || fail "dibyt-server exited with an error on SIGTERM"
SERVER_PID=""
"$DIBYT" status --home "$H" | grep -q "not running" || fail "status after stop"

echo "[SMOKE_TEST_PASSED] Local mode: init, config, publish, server + local API, fetch, transfers."
