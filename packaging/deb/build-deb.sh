#!/usr/bin/env bash
set -euo pipefail
umask 022

ROOT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT_DIR"
export TZ=UTC LC_ALL=C
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-$(git log -1 --format=%ct 2>/dev/null || stat -c %Y CMakeLists.txt)}"

VERSION="${VERSION:-$(sed -n 's/^project(kite_browser VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)}"
VERSION="${VERSION:-0.1.0}"

if command -v dpkg >/dev/null 2>&1; then
    ARCH="${ARCH:-$(dpkg --print-architecture)}"
else
    case "$(uname -m)" in
        x86_64) ARCH="amd64" ;;
        aarch64) ARCH="arm64" ;;
        *) ARCH="$(uname -m)" ;;
    esac
fi

if [ ! -x ./mybrowser ] || [ ! -d ./build/release/locale ]; then
    make all locales
fi

STAGE_DIR="build/deb-staging"
rm -rf "$STAGE_DIR"
mkdir -p \
    "$STAGE_DIR/DEBIAN" \
    "$STAGE_DIR/usr/bin" \
    "$STAGE_DIR/usr/share/kite" \
    "$STAGE_DIR/usr/share/applications" \
    "$STAGE_DIR/usr/share/icons/hicolor/scalable/apps" \
    "$STAGE_DIR/usr/share/metainfo"

install -m 755 ./mybrowser "$STAGE_DIR/usr/bin/kite"
install -m 644 ./filters.json "$STAGE_DIR/usr/share/kite/filters.json"
sed 's|@EXEC@|/usr/bin/kite|g' ./data/kite.desktop.in > "$STAGE_DIR/usr/share/applications/kite.desktop"
chmod 644 "$STAGE_DIR/usr/share/applications/kite.desktop"
install -m 644 ./data/kite.svg "$STAGE_DIR/usr/share/icons/hicolor/scalable/apps/kite.svg"
install -m 644 ./packaging/flatpak/io.github.kitebrowser.Kite.metainfo.xml \
    "$STAGE_DIR/usr/share/metainfo/io.github.kitebrowser.Kite.metainfo.xml"

python3 - "$STAGE_DIR" << 'PY' 2>/dev/null || true
import os, sys, gi
gi.require_version('GdkPixbuf', '2.0')
from gi.repository import GdkPixbuf
stage = sys.argv[1]
for s in [16, 24, 32, 48, 64, 128, 256]:
    d = os.path.join(stage, f"usr/share/icons/hicolor/{s}x{s}/apps")
    os.makedirs(d, exist_ok=True)
    pb = GdkPixbuf.Pixbuf.new_from_file_at_scale("data/kite.svg", s, s, True)
    pb.savev(os.path.join(d, "kite.png"), "png", [], [])
PY

if [ -d ./build/release/locale ]; then
    for mo in ./build/release/locale/*/LC_MESSAGES/kite.mo; do
        [ -f "$mo" ] || continue
        lang="$(basename "$(dirname "$(dirname "$mo")")")"
        install -d "$STAGE_DIR/usr/share/locale/$lang/LC_MESSAGES"
        install -m 644 "$mo" "$STAGE_DIR/usr/share/locale/$lang/LC_MESSAGES/kite.mo"
    done
fi

INSTALLED_SIZE="$(du -sk "$STAGE_DIR/usr" | cut -f1)"

cat > "$STAGE_DIR/DEBIAN/control" << EOF
Package: kite-browser
Version: ${VERSION}
Section: web
Priority: optional
Architecture: ${ARCH}
Installed-Size: ${INSTALLED_SIZE}
Maintainer: Kite Browser Contributors <maintainers@kitebrowser.org>
Depends: libgtk-3-0, libwebkit2gtk-4.1-0, libjavascriptcoregtk-4.1-0, libsecret-1-0, libsodium23, libarchive13, libssl3, libsqlite3-0, libxml2, libglib2.0-0, libsoup-3.0-0
Recommends: gvfs-backends
Provides: www-browser, x-www-browser
Homepage: https://github.com/kitebrowser/kite
Description: Lightweight Linux web browser built with GTK3 and WebKitGTK
 Kite Browser is a fast, privacy-focused browser featuring built-in ad and
 tracker blocking, split-view tabs, vertical tabs, encrypted folder sync,
 multiple profiles, Reader Mode, and an integrated AI assistant sidebar.
EOF

cat > "$STAGE_DIR/DEBIAN/postinst" << 'EOF'
#!/bin/sh
set -e
if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database -q /usr/share/applications || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -q -t -f /usr/share/icons/hicolor || true
fi
exit 0
EOF
chmod 755 "$STAGE_DIR/DEBIAN/postinst"

chmod 755 "$STAGE_DIR/DEBIAN"
chmod 644 "$STAGE_DIR/DEBIAN/control"

mkdir -p dist
OUT_DEB="dist/kite-browser_${VERSION}_${ARCH}.deb"
find "$STAGE_DIR" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +
dpkg-deb --build --root-owner-group "$STAGE_DIR" "$OUT_DEB"
echo "Created ${OUT_DEB}"
