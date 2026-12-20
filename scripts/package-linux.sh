#!/usr/bin/env bash
# Builds the Linux release files for the agent (dibyt and dibyt-server):
#   dibyt-<version>-linux-<arch>.tar.gz   binaries, systemd unit, example config, licenses
#   dibyt_<version>_<debarch>.deb         the same for Debian/Ubuntu (apt install ./file.deb)
#   SHA256SUMS                            checksums of both files
#
# Usage: scripts/package-linux.sh [out-dir]       (default: build/dist)
# Needs: cmake, ninja, gcc-12/g++-12, libssl-dev (OpenSSL 3), dpkg-deb, git.
#
# The output is reproducible: the same commit, compiler and base image give the same bytes.
# File times come from the commit time (SOURCE_DATE_EPOCH), owners are root, file order is
# sorted, and build paths are removed from the binaries.
set -euo pipefail

SRC="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$(mkdir -p "${1:-$SRC/build/dist}" && cd "${1:-$SRC/build/dist}" && pwd)"
BUILD="$SRC/build/package"
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-$(git -C "$SRC" log -1 --format=%ct)}"

VERSION="$(sed -n 's/^    VERSION \([0-9.]*\)$/\1/p' "$SRC/CMakeLists.txt" | head -n 1)"
[ -n "$VERSION" ] || { echo "cannot read the version from CMakeLists.txt" >&2; exit 1; }
case "$(uname -m)" in
    x86_64) ARCH=x86_64; DEB_ARCH=amd64 ;;
    aarch64) ARCH=arm64; DEB_ARCH=arm64 ;;
    *) echo "unsupported architecture: $(uname -m)" >&2; exit 1 ;;
esac

rm -rf "$BUILD"
cmake -S "$SRC" -B "$BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=gcc-12 -DCMAKE_CXX_COMPILER=g++-12 \
    -DCMAKE_INSTALL_PREFIX=/usr \
    -DDIBYT_BUILD_TESTS=OFF -DDIBYT_REQUIRE_TLS=ON -DDIBYT_VERSION_SUFFIX= \
    "-DCMAKE_C_FLAGS=-ffile-prefix-map=$SRC=. -ffile-prefix-map=$BUILD=." \
    "-DCMAKE_CXX_FLAGS=-ffile-prefix-map=$SRC=. -ffile-prefix-map=$BUILD=."
cmake --build "$BUILD" --target dibyt dibyt-server

# Fixed times, owners and order for every archive member.
pack() { # pack <dir> <archive.tar.gz>
    find "$1" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +
    tar --sort=name --owner=0 --group=0 --numeric-owner --mtime="@$SOURCE_DATE_EPOCH" \
        -C "$(dirname "$1")" -cf - "$(basename "$1")" | gzip -n -9 > "$2"
}

# 1. Archive: unpack anywhere; bin/ holds the two programs.
NAME="dibyt-$VERSION-linux-$ARCH"
STAGE="$BUILD/stage/$NAME"
DESTDIR="$BUILD/stage/root" cmake --install "$BUILD" --strip
mkdir -p "$STAGE"
cp -a "$BUILD/stage/root/usr/." "$STAGE/"
chmod -R u=rwX,go=rX "$STAGE"
pack "$STAGE" "$OUT/$NAME.tar.gz"

# 2. Debian package: programs in /usr/bin, unit in /lib/systemd/system, config in /etc/dibyt.
DEB="$BUILD/stage/deb"
mkdir -p "$DEB/DEBIAN" "$DEB/lib/systemd/system" "$DEB/etc/dibyt"
cp -a "$BUILD/stage/root/usr" "$DEB/usr"
mv "$DEB/usr/share/dibyt/dibyt.env" "$DEB/etc/dibyt/dibyt.env"
sed 's|/usr/local/bin/|/usr/bin/|' "$DEB/usr/share/dibyt/dibyt.service" > "$DEB/lib/systemd/system/dibyt.service"
rm -rf "$DEB/usr/share/dibyt"
cat > "$DEB/DEBIAN/control" <<EOF
Package: dibyt
Version: $VERSION
Architecture: $DEB_ARCH
Maintainer: Dibyt maintainers
Depends: libc6 (>= 2.35), libssl3 (>= 3.0.2), libstdc++6 (>= 12), libgcc-s1
Section: net
Priority: optional
Homepage: https://github.com/Raj-Patel7807/dibyt
Description: Local-first file distribution agent
 dibyt publishes folders and downloads them with resume and SHA-256 checks.
 dibyt-server serves published folders over DFP/1 inside TLS 1.3.
EOF
echo /etc/dibyt/dibyt.env > "$DEB/DEBIAN/conffiles"
# The service user is made at install time. The service is not enabled: it needs a token file.
cat > "$DEB/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = configure ] && ! getent passwd dibyt > /dev/null; then
    useradd --system --user-group --home-dir /var/lib/dibyt --no-create-home --shell /usr/sbin/nologin dibyt
fi
EOF
chmod -R u=rwX,go=rX "$DEB"
chmod 0755 "$DEB/DEBIAN/postinst"
find "$DEB" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +
dpkg-deb --root-owner-group -Zxz --build "$DEB" "$OUT/dibyt_${VERSION}_${DEB_ARCH}.deb" > /dev/null

(cd "$OUT" && sha256sum "$NAME.tar.gz" "dibyt_${VERSION}_${DEB_ARCH}.deb" > SHA256SUMS && cat SHA256SUMS)
