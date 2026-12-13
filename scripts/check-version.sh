#!/usr/bin/env bash
# Checks that every part of Dibyt carries the same version: CMakeLists.txt (agent),
# apps/cloud/package.json and apps/dashboard/package.json. With a tag argument (v1.2.3)
# the tag must match too. Used by CI before a release is built.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"

cmake_version="$(sed -n 's/^    VERSION \([0-9.]*\)$/\1/p' "$ROOT/CMakeLists.txt" | head -n 1)"
package_version() { sed -n 's/^  "version": "\(.*\)",$/\1/p' "$1" | head -n 1; }
cloud_version="$(package_version "$ROOT/apps/cloud/package.json")"
dashboard_version="$(package_version "$ROOT/apps/dashboard/package.json")"

status=0
for pair in "apps/cloud/package.json:$cloud_version" "apps/dashboard/package.json:$dashboard_version"; do
    if [ "${pair#*:}" != "$cmake_version" ]; then
        echo "${pair%%:*} has version '${pair#*:}', CMakeLists.txt has '$cmake_version'" >&2
        status=1
    fi
done
if [ $# -gt 0 ] && [ "$1" != "v$cmake_version" ]; then
    echo "tag '$1' does not match version $cmake_version (expected v$cmake_version)" >&2
    status=1
fi
[ $status -ne 0 ] || echo "version $cmake_version"
exit $status
