#!/usr/bin/env bash
# Runs the cloud tests against a throwaway PostgreSQL 16 container.
set -euo pipefail
cd "$(dirname "$0")/.."
PORT=$((40000 + RANDOM % 20000))
NAME="dibyt-cloud-test-$PORT"
docker run -d --rm --name "$NAME" -e POSTGRES_PASSWORD=test -p "127.0.0.1:$PORT:5432" postgres:16-alpine > /dev/null
trap 'docker stop "$NAME" > /dev/null' EXIT
for _ in $(seq 1 60); do
    docker exec "$NAME" pg_isready -U postgres -h 127.0.0.1 > /dev/null 2>&1 && break
    sleep 0.5
done
TEST_DATABASE_URL="postgres://postgres:test@127.0.0.1:$PORT/postgres" npm test
