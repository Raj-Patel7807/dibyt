#!/usr/bin/env bash
# Agent + cloud end to end, with the real binaries, the real cloud service and PostgreSQL:
#   publish -> cloud link -> dibyt-server syncs (outbound only) -> the cloud shows
#   the collection (totals, no file names) and a paused download -> a website
#   "resume" command is delivered, acknowledged and completed by the agent ->
#   the download finishes byte-exact -> a share link is downloaded by a second agent
#   that has no account (whole collection and selected files, directly from the
#   publisher) -> revoking the link stops new and resumed downloads -> revoking the
#   device stops the sync.
#
# Usage: cloud_sync.sh <dibyt> <dibyt-server> <apps/cloud folder>
# Needs Node.js 22.18+ and DIBYT_CLOUD_E2E_DATABASE_URL (a PostgreSQL user that may
# create databases). Without them the test is skipped (exit 77).
set -euo pipefail

DIBYT="$1"
SERVER="$2"
CLOUD_DIR="$3"
if [[ -z "${DIBYT_CLOUD_E2E_DATABASE_URL:-}" ]] || ! command -v node > /dev/null; then
    echo "skipped: set DIBYT_CLOUD_E2E_DATABASE_URL and install Node.js to run this test"
    exit 77
fi

WORK="$(mktemp -d)"
CLOUD_PID=""
SERVER_PID=""
FETCH_PID=""
cleanup() {
    for pid in "$FETCH_PID" "$SERVER_PID" "$CLOUD_PID"; do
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
    for log in cloud.log server.log; do
        [[ -f "$WORK/$log" ]] && { echo "--- $log" >&2; tail -n 30 "$WORK/$log" >&2; }
    done
    exit 1
}

# api METHOD PATH [TOKEN] [JSON] -> prints "<status> <body>"
cat > "$WORK/api.mjs" <<'EOF'
const [method, path, token, body] = process.argv.slice(2);
const headers = { 'Content-Type': 'application/json' };
if (token) headers.Authorization = `Bearer ${token}`;
const res = await fetch(process.env.CLOUD + path, { method, headers, body: body || undefined });
console.log(res.status, await res.text());
EOF
api() { CLOUD="$CLOUD_URL" node "$WORK/api.mjs" "$@"; }
field() { node -e 'let v=JSON.parse(process.argv[1]);for(const k of process.argv[2].split("."))v=v?.[k];console.log(v??"")' "$1" "$2"; }

# Wait until "$@" prints something containing $PATTERN (up to $SECONDS_LEFT seconds).
wait_for() {
    local pattern="$1" seconds="$2"
    shift 2
    for _ in $(seq 1 $((seconds * 4))); do
        local out
        out="$("$@" 2>&1 || true)"
        [[ "$out" == *"$pattern"* ]] && return 0
        sleep 0.25
    done
    fail "timed out waiting for '$pattern' from: $* (last: ${out:-})"
}

# 1. Cloud service on a fresh database.
DB_NAME="dibyt_e2e_$RANDOM$RANDOM"
cat > "$WORK/create-db.mjs" <<SCRIPT
import pg from '$CLOUD_DIR/node_modules/pg/lib/index.js';
const client = new pg.Client({ connectionString: process.argv[2] });
await client.connect();
await client.query('CREATE DATABASE $DB_NAME');
await client.end();
SCRIPT
node "$WORK/create-db.mjs" "$DIBYT_CLOUD_E2E_DATABASE_URL" || fail "cannot create the test database"
CLOUD_PORT=$((20000 + RANDOM % 30000))
CLOUD_URL="http://127.0.0.1:$CLOUD_PORT"
DATABASE_URL="${DIBYT_CLOUD_E2E_DATABASE_URL%/*}/$DB_NAME" PORT="$CLOUD_PORT" HOST=127.0.0.1 \
    node "$CLOUD_DIR/src/main.ts" > "$WORK/cloud.log" 2>&1 &
CLOUD_PID=$!
wait_for '200 {"status":"ok"}' 20 api GET /health

read -r status body < <(api POST /api/v1/auth/register "" '{"email":"e2e@example.com","password":"a long e2e password"}')
[[ "$status" == 201 ]] || fail "register: $status $body"
read -r status body < <(api POST /api/v1/auth/login "" '{"email":"e2e@example.com","password":"a long e2e password"}')
ACCESS="$(field "$body" access_token)"
read -r status body < <(api POST /api/v1/devices "$ACCESS" '{"name":"e2e-agent","platform":"linux","agent_version":"0.0.0"}')
[[ "$status" == 201 ]] || fail "device: $status $body"
DEVICE="$(field "$body" device.id)"
field "$body" credential > "$WORK/credential"
chmod 600 "$WORK/credential"

# 2. Agent home: publish, link (checked with a heartbeat), and allow resumes from our own server.
H="$WORK/home"
"$DIBYT" init --home "$H" > /dev/null
DATA_PORT=$((20000 + RANDOM % 30000))
"$DIBYT" config set data_port "$DATA_PORT" --home "$H" > /dev/null
"$DIBYT" config set api_port $((DATA_PORT + 1)) --home "$H" > /dev/null
"$DIBYT" config set source_token_file "$H/token" --home "$H" > /dev/null
"$DIBYT" config set advertise_endpoint "127.0.0.1:$DATA_PORT" --home "$H" > /dev/null
SRC="$WORK/published"
mkdir -p "$SRC/private-folder"
head -c 201326599 /dev/urandom > "$SRC/big.bin"
head -c 300001 /dev/urandom > "$SRC/private-folder/secret-name.txt"
COLLECTION="$("$DIBYT" publish --path "$SRC" --name e2e --home "$H" --json \
    | sed -n 's/.*"collection_id": "\(col_[0-9A-Z]*\)".*/\1/p')"
[[ -n "$COLLECTION" ]] || fail "publish"

if "$DIBYT" cloud link --home "$H" --url "$CLOUD_URL" --device "$DEVICE" --credential-file "$WORK/home/token" \
        > /dev/null 2>&1; then
    fail "a wrong credential was accepted"
fi
"$DIBYT" cloud link --home "$H" --url "$CLOUD_URL" --device "$DEVICE" --credential-file "$WORK/credential" \
    > "$WORK/link.out" || fail "cloud link: $(cat "$WORK/link.out")"
[[ "$(stat -c %a "$H/cloud_credential")" == 600 ]] || fail "credential file is not owner-only"

DIBYT_CLOUD_POLL_SECONDS=2 "$SERVER" --home "$H" > "$WORK/server.log" 2>&1 &
SERVER_PID=$!
wait_for "cloud sync with" 10 cat "$WORK/server.log"

# 3. The cloud sees the collection: totals only, no file names.
wait_for "$COLLECTION" 20 api GET /api/v1/collections "$ACCESS"
read -r status body < <(api GET "/api/v1/collections/$COLLECTION" "$ACCESS")
[[ "$body" != *"secret-name"* && "$body" != *"big.bin"* && "$body" != *"private-folder"* ]] \
    || fail "file names reached the cloud: $body"
[[ "$body" == *'"total_bytes":201626600'* ]] || fail "collection totals: $body"

# 4. A download, paused with Ctrl+C, shows up in the cloud as paused.
DEST="$WORK/download"
"$DIBYT" fetch --home "$H" --collection "$COLLECTION" --dest "$DEST" --port "$DATA_PORT" \
    --token-file "$H/token" --workers 2 > "$WORK/fetch.out" 2> "$WORK/fetch.log" &
FETCH_PID=$!
for _ in $(seq 1 1000); do
    [[ -n "$(find "$DEST/.dibyt-staging" -name '*.part' -size +16M 2>/dev/null | head -n 1 || true)" ]] && break
    kill -0 "$FETCH_PID" 2>/dev/null || fail "fetch ended before it could be paused: $(cat "$WORK/fetch.log")"
    sleep 0.01
done
kill -INT "$FETCH_PID"
set +e
wait "$FETCH_PID"
rc=$?
set -e
FETCH_PID=""
[[ $rc -eq 5 ]] || fail "fetch should exit 5 (paused), got $rc"
TRANSFER="$(sed -n 's/^Transfer \(trf_[0-9A-Z]*\) started.*/\1/p' "$WORK/fetch.log" | head -n 1)"
wait_for '"state":"paused"' 20 api GET "/api/v1/transfers/$TRANSFER" "$ACCESS"

# 5. "Resume" from the website: pending until the agent confirms, then completed.
read -r status body < <(api POST "/api/v1/transfers/$TRANSFER/commands" "$ACCESS" '{"type":"resume"}')
[[ "$status" == 201 && "$body" == *'"state":"pending"'* ]] || fail "create command: $status $body"
COMMAND="$(field "$body" id)"
wait_for '"state":"completed"' 30 api GET "/api/v1/commands/$COMMAND" "$ACCESS"
wait_for '"state":"completed"' 60 api GET "/api/v1/transfers/$TRANSFER" "$ACCESS"
cmp "$SRC/big.bin" "$DEST/big.bin" || fail "resumed file differs"
cmp "$SRC/private-folder/secret-name.txt" "$DEST/private-folder/secret-name.txt" || fail "small file differs"

read -r status body < <(api GET /api/v1/events "$ACCESS")
for type in device.online collection.published transfer.created transfer.state_changed command.state_changed; do
    [[ "$body" == *"\"$type\""* ]] || fail "event $type missing: $body"
done
"$DIBYT" cloud status --home "$H" --json | grep -q '"last_error":""' || fail "cloud status shows an error"

# 6. Share link: a receiver agent without any account downloads directly from the publisher.
read -r status body < <(api POST "/api/v1/collections/$COLLECTION/shares" "$ACCESS" '{"max_downloads":5}')
[[ "$status" == 201 ]] || fail "create share: $status $body"
SHARE="$(field "$body" token)"
SHARE_ID="$(field "$body" share.id)"
read -r status body < <(api POST /api/v1/public/shares/lookup "" "{\"token\":\"$SHARE\"}")
[[ "$status" == 200 ]] || fail "lookup: $status $body"
[[ "$body" != *"127.0.0.1"* && "$body" != *"secret-name"* && "$body" != *"$WORK"* ]] \
    || fail "public lookup reveals an address or path: $body"
read -r status body < <(CLOUD="$CLOUD_URL" node -e 'const r=await fetch(process.env.CLOUD+"/share");console.log(r.status,r.headers.get("content-security-policy"))' --input-type=module)
[[ "$status" == 200 && "$body" == *"frame-ancestors 'none'"* ]] || fail "share page: $status $body"

R="$WORK/receiver"
"$DIBYT" init --home "$R" > /dev/null
"$DIBYT" fetch --home "$R" --share "$CLOUD_URL/share#$SHARE" --cloud "$CLOUD_URL" --dest "$WORK/shared_all" \
    > "$WORK/share1.out" 2>&1 || fail "share download: $(cat "$WORK/share1.out")"
cmp "$SRC/big.bin" "$WORK/shared_all/big.bin" || fail "shared big file differs"
# The receiver pinned the TLS certificate the publisher agent reported to the cloud.
FP="$(sed -n 's/^TLS fingerprint sha256:\([0-9a-f]\{64\}\).*/\1/p' "$WORK/server.log")"
read -r status body < <(api GET "/api/v1/devices/$DEVICE" "$ACCESS")
[[ ${#FP} -eq 64 && "$(field "$body" data_fingerprint)" == "$FP" ]] \
    || fail "the cloud should hold the publisher's TLS fingerprint ($FP): $body"
cmp "$SRC/private-folder/secret-name.txt" "$WORK/shared_all/private-folder/secret-name.txt" || fail "shared small file differs"

"$DIBYT" fetch --home "$R" --share "$SHARE" --cloud "$CLOUD_URL" --dest "$WORK/shared_some" --files private-folder/ \
    > "$WORK/share2.out" 2>&1 || fail "selected share download: $(cat "$WORK/share2.out")"
[[ -f "$WORK/shared_some/private-folder/secret-name.txt" && ! -e "$WORK/shared_some/big.bin" ]] \
    || fail "selection downloaded the wrong files"
if "$DIBYT" fetch --home "$R" --share "$SHARE" --cloud "$CLOUD_URL" --dest "$WORK/shared_bad" --files ../etc/passwd \
        > "$WORK/share3.out" 2>&1; then
    fail "a path outside the manifest was accepted"
fi

# A share download paused part way, then the link is revoked: resume is refused by the publisher.
DEST2="$WORK/shared_paused"
"$DIBYT" fetch --home "$R" --share "$SHARE" --cloud "$CLOUD_URL" --dest "$DEST2" --workers 2 \
    > "$WORK/share4.out" 2> "$WORK/share4.log" &
FETCH_PID=$!
for _ in $(seq 1 1000); do
    [[ -n "$(find "$DEST2/.dibyt-staging" -name '*.part' -size +16M 2>/dev/null | head -n 1 || true)" ]] && break
    kill -0 "$FETCH_PID" 2>/dev/null || fail "share fetch ended before it could be paused: $(cat "$WORK/share4.log")"
    sleep 0.01
done
kill -INT "$FETCH_PID"
set +e
wait "$FETCH_PID"
rc=$?
set -e
FETCH_PID=""
[[ $rc -eq 5 ]] || fail "share fetch should exit 5 (paused), got $rc"
SHARED_TRANSFER="$(sed -n 's/^Transfer \(trf_[0-9A-Z]*\) started.*/\1/p' "$WORK/share4.log" | head -n 1)"
read -r status body < <(api POST "/api/v1/shares/$SHARE_ID/revoke" "$ACCESS")
[[ "$status" == 200 ]] || fail "revoke share: $status $body"
if "$DIBYT" resume --home "$R" --transfer "$SHARED_TRANSFER" > "$WORK/share5.out" 2>&1; then
    fail "resume worked after the link was revoked"
fi
if "$DIBYT" fetch --home "$R" --share "$SHARE" --cloud "$CLOUD_URL" --dest "$WORK/shared_late" > "$WORK/share6.out" 2>&1; then
    fail "a revoked link was accepted"
fi
grep -q "revoked" "$WORK/share6.out" || fail "revoked link message: $(cat "$WORK/share6.out")"

# 7. Revoking the device stops the sync; the agent keeps working locally.
read -r status body < <(api POST "/api/v1/devices/$DEVICE/revoke" "$ACCESS")
[[ "$status" == 200 ]] || fail "revoke: $status $body"
wait_for "cloud_unauthorized" 20 cat "$WORK/server.log"
kill -0 "$SERVER_PID" || fail "dibyt-server stopped after the revoke"
"$DIBYT" cloud status --home "$H" | grep -q "rejected" || fail "cloud status does not show the rejected credential"

kill -TERM "$SERVER_PID"
wait "$SERVER_PID" || fail "dibyt-server did not shut down cleanly"
SERVER_PID=""
echo "[SMOKE_TEST_PASSED] Agent synced with the cloud and ran a website command."
