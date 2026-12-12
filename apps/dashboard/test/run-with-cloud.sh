#!/usr/bin/env bash
# Builds the dashboard, starts the real cloud service (serving that build) with a
# throwaway PostgreSQL 16 container, checks the served page, and runs the dashboard
# client tests against it (src/cloud.it.test.ts).
set -euo pipefail
cd "$(dirname "$0")/.."
DASH="$(pwd)"
npm run build > /dev/null

PG_PORT=$((40000 + RANDOM % 10000))
CLOUD_PORT=$((50000 + RANDOM % 10000))
NAME="dibyt-dashboard-test-$PG_PORT"
docker run -d --rm --name "$NAME" -e POSTGRES_PASSWORD=test -p "127.0.0.1:$PG_PORT:5432" postgres:16-alpine > /dev/null
CLOUD_PID=""
cleanup() {
    [ -n "$CLOUD_PID" ] && kill "$CLOUD_PID" 2> /dev/null || true
    docker stop "$NAME" > /dev/null
}
trap cleanup EXIT
for _ in $(seq 1 60); do
    docker exec "$NAME" pg_isready -U postgres -h 127.0.0.1 > /dev/null 2>&1 && break
    sleep 0.5
done
sleep 1

(cd ../cloud && DATABASE_URL="postgres://postgres:test@127.0.0.1:$PG_PORT/postgres" PORT=$CLOUD_PORT \
    DASHBOARD_DIR="$DASH/dist" AUTH_RATE_LIMIT=1000 node src/main.ts) &
CLOUD_PID=$!
URL="http://127.0.0.1:$CLOUD_PORT"
for _ in $(seq 1 60); do
    curl -fs "$URL/health" > /dev/null 2>&1 && break
    sleep 0.5
done

# The cloud serves the built page for app routes, with its strict CSP.
PAGE=$(curl -fsi "$URL/transfers")
grep -qi "content-security-policy: default-src 'none'; script-src 'self'" <<< "$PAGE"
grep -q '<div id="root">' <<< "$PAGE"
SCRIPT=$(grep -o '/assets/[^"]*\.js' <<< "$PAGE" | head -1)
grep -qi 'cache-control: public, max-age=31536000, immutable' <<< "$(curl -fs -D - -o /dev/null "$URL$SCRIPT")"
echo "dashboard served by the cloud: ok"

DIBYT_CLOUD_TEST_URL="$URL" npx vitest run src/cloud.it.test.ts
