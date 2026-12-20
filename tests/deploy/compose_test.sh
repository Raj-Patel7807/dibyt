#!/usr/bin/env bash
# Deployment test for the cloud Compose stack (docker-compose.yml), with real containers:
#   1. clean install: build, start, wait until every service is healthy
#   2. the web front end serves the dashboard with its security headers and proxies the API
#   3. data survives a restart of the whole stack (persistent volume)
#   4. backup with pg_dump, delete the volume, restore, data is back
#   5. upgrade from an older release (OLD_REF, before migration 004) and roll back to it
#      by restoring the backup taken before the upgrade
# Usage: tests/deploy/compose_test.sh            (needs docker with compose v2, curl, git)
# Uses its own project name, port and secrets, so it never touches a real deployment.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OLD_REF="${OLD_REF:-1cbd07e}"
WORK="$(mktemp -d)"
export COMPOSE_PROJECT_NAME="dibyt-test-$$"
export DIBYT_WEB_PORT=$((20000 + RANDOM % 20000))
export DIBYT_SECRETS_DIR="$WORK/secrets"
export DIBYT_IMAGE_REPO=dibyt-test DIBYT_TAG=current
BASE="http://127.0.0.1:$DIBYT_WEB_PORT"
MIGRATION_FILES=("$ROOT"/apps/cloud/migrations/*.sql)
SCHEMA=${#MIGRATION_FILES[@]}
compose() { docker compose -f "$ROOT/docker-compose.yml" "$@"; }

cleanup() {
    [ "${KEEP:-0}" = 1 ] || compose down -v --remove-orphans > /dev/null 2>&1 || true
    docker image rm dibyt-test/dibyt-cloud:old dibyt-test/dibyt-cloud:current dibyt-test/dibyt-web:current \
        > /dev/null 2>&1 || true
    rm -rf "$WORK"
}
trap cleanup EXIT
fail() { echo "FAILED: $*" >&2; compose logs --tail 40 >&2 || true; exit 1; }
step() { echo "== $*"; }

mkdir -p "$DIBYT_SECRETS_DIR"
head -c 24 /dev/urandom | od -An -tx1 | tr -d ' \n' > "$DIBYT_SECRETS_DIR/postgres_password"
PASSWORD_DB="$(cat "$DIBYT_SECRETS_DIR/postgres_password")"

api() { # api METHOD PATH [JSON] -> prints "<status> <body>"
    local args=(-s -o "$WORK/body" -w '%{http_code}' -X "$1" "$BASE$2")
    [ $# -lt 3 ] || args+=(-H 'Content-Type: application/json' --data "$3")
    local code; code="$(curl "${args[@]}")"
    echo "$code $(cat "$WORK/body")"
}
login() { # login EMAIL -> passes when the account can sign in
    local out; out="$(api POST /api/v1/auth/login "{\"email\":\"$1\",\"password\":\"correct horse battery staple\"}")"
    [[ "$out" == 200* && "$out" == *access_token* ]] || fail "login as $1: $out"
}
register() {
    local out; out="$(api POST /api/v1/auth/register "{\"email\":\"$1\",\"password\":\"correct horse battery staple\"}")"
    [[ "$out" == 201* ]] || fail "register $1: $out"
}
up() { compose up -d --wait --wait-timeout 180 "$@" > /dev/null 2>&1 || fail "stack did not become healthy"; }
migrations() { compose exec -T db psql -U dibyt -d dibyt -tAc 'SELECT max(version) FROM schema_migrations'; }
backup() { compose exec -T db pg_dump -U dibyt -d dibyt -Fc > "$1"; [ -s "$1" ] || fail "empty backup"; }
restore() { # restore FILE: into an empty database volume, before the cloud starts
    compose rm -sf cloud web > /dev/null 2>&1
    compose down -v > /dev/null 2>&1
    up db
    compose exec -T db pg_restore -U dibyt -d dibyt --no-owner < "$1" || fail "pg_restore failed"
}

step "1. clean install"
compose build -q
up
[[ "$(api GET /health)" == '200 {"status":"ok","version":"0.1.0"}' ]] || fail "health: $(api GET /health)"
[ "$(migrations)" = "$SCHEMA" ] || fail "expected schema version $SCHEMA, got $(migrations)"

step "2. web front end"
HEADERS="$(curl -s -D - -o "$WORK/index.html" "$BASE/transfers")"
grep -q '<div id="root">' "$WORK/index.html" || fail "app route did not get index.html"
grep -qi "^content-security-policy: default-src 'none'" <<< "$HEADERS" || fail "no CSP on the dashboard"
grep -qi '^x-content-type-options: nosniff' <<< "$HEADERS" || fail "no nosniff header"
curl -s "$BASE/share" | grep -q 'share.js' || fail "share page not proxied"
[[ "$(api GET /api/v1/me)" == 401* ]] || fail "API not proxied"
# A browser on this origin may POST (Host keeps its port through the proxy).
code="$(curl -s -o /dev/null -w '%{http_code}' -X POST -H "Origin: $BASE" -H 'Content-Type: application/json' \
    --data '{"email":"x@example.com","password":"wrong password here"}' "$BASE/api/v1/auth/login")"
[ "$code" = 401 ] || fail "same-origin POST through the proxy got $code"
compose exec -T cloud sh -c 'touch /app/x' > /dev/null 2>&1 && fail "cloud file system is writable"
[ "$(compose exec -T cloud id -u)" = 10001 ] || fail "cloud does not run as uid 10001"
register alice@example.com

step "3. persistence across a restart"
compose down > /dev/null 2>&1
up
login alice@example.com

step "4. backup and restore"
backup "$WORK/backup.dump"
register bob@example.com          # made after the backup: must be gone after the restore
restore "$WORK/backup.dump"
up
login alice@example.com
[[ "$(api POST /api/v1/auth/login '{"email":"bob@example.com","password":"correct horse battery staple"}')" == 401* ]] ||
    fail "restore did not go back to the backup"

step "5. upgrade from $OLD_REF and roll back"
mkdir -p "$WORK/old"
git -C "$ROOT" archive "$OLD_REF" apps/cloud | tar -x -C "$WORK/old"
docker build -q -f "$ROOT/deploy/docker/Dockerfile.cloud" -t dibyt-test/dibyt-cloud:old "$WORK/old" > /dev/null 2>&1
# The old release reads the password only from DATABASE_URL.
cat > "$WORK/old.yml" <<EOF
services:
  cloud:
    image: dibyt-test/dibyt-cloud:old
    environment:
      DATABASE_URL: postgres://dibyt:$PASSWORD_DB@db:5432/dibyt
EOF
old() { docker compose -f "$ROOT/docker-compose.yml" -f "$WORK/old.yml" "$@"; }
compose down -v > /dev/null 2>&1
old up -d --wait --wait-timeout 180 > /dev/null 2>&1 || fail "old release did not start"
[ "$(migrations)" = 3 ] || fail "old release should be at schema 3"
register carol@example.com
backup "$WORK/before-upgrade.dump"

compose up -d --wait --wait-timeout 180 cloud > /dev/null 2>&1 || fail "upgrade did not start"
compose logs cloud | grep -q 'applied migrations: 4' || fail "upgrade did not apply migration 4"
[ "$(migrations)" = "$SCHEMA" ] || fail "upgrade left schema at $(migrations)"
login carol@example.com

restore "$WORK/before-upgrade.dump"
old up -d --wait --wait-timeout 180 > /dev/null 2>&1 || fail "rollback did not start"
[ "$(migrations)" = 3 ] || fail "rollback should be at schema 3"
login carol@example.com

echo "compose test passed"
