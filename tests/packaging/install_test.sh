#!/usr/bin/env bash
# Clean-install test for the Linux release files made by scripts/package-linux.sh.
# Run it as root in a fresh container of a supported system, for example:
#   docker run --rm -v "$PWD:/src:ro" ubuntu:22.04 bash /src/tests/packaging/install_test.sh /src/build/dist
# It checks the checksums, installs the .deb with apt (which must find every dependency),
# checks the service user, unit file and config, runs a real publish -> serve -> fetch with
# the installed programs, unpacks the .tar.gz and runs it, then removes the package.
set -euo pipefail

DIST="$1"
SRC="$(cd "$(dirname "$0")/../.." && pwd)"
fail() { echo "FAILED: $*" >&2; exit 1; }

cd "$DIST"
sha256sum --check SHA256SUMS || fail "checksums do not match"
DEB="$(ls dibyt_*.deb)"
TAR="$(ls dibyt-*-linux-*.tar.gz)"
VERSION="${DEB#dibyt_}"; VERSION="${VERSION%%_*}"

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq "./$DEB" > /dev/null || fail "apt could not install $DEB"

getent passwd dibyt > /dev/null || fail "service user dibyt was not created"
[ "$(dibyt --version | head -n 1)" = "Dibyt v$VERSION — Move data. Recover by design." ] ||
    fail "dibyt --version: $(dibyt --version | head -n 1)"
[ "$(dibyt-server --version)" = "Dibyt server v$VERSION" ] || fail "dibyt-server --version: $(dibyt-server --version)"
[ -f /lib/systemd/system/dibyt.service ] || fail "systemd unit missing"
grep -q '^ExecStart=/usr/bin/dibyt-server$' /lib/systemd/system/dibyt.service || fail "unit points to the wrong program"
grep -q '^DIBYT_TOKEN_FILE=' /etc/dibyt/dibyt.env || fail "/etc/dibyt/dibyt.env missing"
# Checked inside the package: minimal container images tell dpkg to skip /usr/share/doc.
grep -q ' ./usr/share/doc/dibyt/LICENSE$' <<< "$(dpkg -c "$DEB")" || fail "license missing from the package"

# The unit file must be valid for systemd (checked without starting it).
apt-get install -y -qq --no-install-recommends systemd > /dev/null
systemd-analyze verify /lib/systemd/system/dibyt.service || fail "systemd-analyze rejected the unit"

# Real transfer between two processes of the installed programs.
apt-get install -y -qq --no-install-recommends procps > /dev/null
bash "$SRC/tests/e2e/two_process_transfer.sh" /usr/bin/dibyt /usr/bin/dibyt-server

# The archive works on its own from any folder.
mkdir -p /tmp/unpack && tar -xzf "$TAR" -C /tmp/unpack
[ "$(/tmp/unpack/dibyt-"$VERSION"-linux-*/bin/dibyt-server --version)" = "Dibyt server v$VERSION" ] ||
    fail "archive binary does not run"

apt-get remove -y -qq dibyt > /dev/null
[ ! -e /usr/bin/dibyt ] || fail "package removal left /usr/bin/dibyt"
echo "install test passed: $DEB and $TAR"
