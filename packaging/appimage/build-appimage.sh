#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT_DIR"
export TZ=UTC LC_ALL=C
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-$(git log -1 --format=%ct 2>/dev/null || stat -c %Y CMakeLists.txt)}"

APPDIR_ONLY=false
for arg in "$@"; do
    case "$arg" in
        --appdir-only) APPDIR_ONLY=true ;;
        *) echo "Unknown option: $arg" >&2; exit 2 ;;
    esac
done

VERSION="${VERSION:-$(sed -n 's/^project(kite_browser VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)}"
VERSION="${VERSION:-0.1.0}"
ARCH="${ARCH:-$(uname -m)}"

if [ ! -x ./mybrowser ] || [ ! -d ./build/release/locale ]; then
    make all locales
fi

APPDIR="dist/Kite.AppDir"
rm -rf "$APPDIR"
mkdir -p \
    "$APPDIR/usr/bin" \
    "$APPDIR/usr/share/applications" \
    "$APPDIR/usr/share/icons/hicolor/scalable/apps" \
    "$APPDIR/usr/share/metainfo"

install -m 755 ./mybrowser "$APPDIR/usr/bin/kite"
install -m 644 ./filters.json "$APPDIR/usr/bin/filters.json"

if [ -d ./build/release/locale ]; then
    for mo in ./build/release/locale/*/LC_MESSAGES/kite.mo; do
        [ -f "$mo" ] || continue
        lang="$(basename "$(dirname "$(dirname "$mo")")")"
        install -d "$APPDIR/usr/share/locale/$lang/LC_MESSAGES"
        install -m 644 "$mo" "$APPDIR/usr/share/locale/$lang/LC_MESSAGES/kite.mo"
    done
fi

sed 's|@EXEC@|kite|g' ./data/kite.desktop.in > "$APPDIR/usr/share/applications/kite.desktop"
chmod 644 "$APPDIR/usr/share/applications/kite.desktop"
cp "$APPDIR/usr/share/applications/kite.desktop" "$APPDIR/kite.desktop"

install -m 644 ./data/kite.svg "$APPDIR/usr/share/icons/hicolor/scalable/apps/kite.svg"
install -m 644 ./data/kite.svg "$APPDIR/kite.svg"
gdk-pixbuf-thumbnailer -s 256 ./data/kite.svg "$APPDIR/kite.png"
ln -sf kite.png "$APPDIR/.DirIcon"

install -m 644 ./packaging/flatpak/io.github.kitebrowser.Kite.metainfo.xml \
    "$APPDIR/usr/share/metainfo/io.github.kitebrowser.Kite.metainfo.xml"

install -m 755 ./packaging/appimage/AppRun "$APPDIR/AppRun"

find "$APPDIR" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +
echo "Prepared $APPDIR"
if [ "$APPDIR_ONLY" = true ]; then
    exit 0
fi

TOOL="${APPIMAGETOOL:-$(command -v appimagetool || true)}"
if [ -z "$TOOL" ]; then
    echo "Error: appimagetool not found. Run with --appdir-only to verify the AppDir." >&2
    exit 1
fi

OUT_IMAGE="dist/Kite-${VERSION}-${ARCH}.AppImage"
UPDATE_INFO="gh-releases-zsync|kitebrowser|kite|latest|Kite-*${ARCH}.AppImage.zsync"
runtime_args=()
if [ -n "${APPIMAGE_RUNTIME:-}" ]; then
    runtime_args=(--runtime-file "$APPIMAGE_RUNTIME")
fi
ARCH="$ARCH" "$TOOL" "${runtime_args[@]}" -u "$UPDATE_INFO" "$APPDIR" "$OUT_IMAGE"
# zsyncmake writes to the working directory on some appimagetool builds.
metadata="$(basename "$OUT_IMAGE").zsync"
if [ -f "$metadata" ]; then
    mv "$metadata" "$OUT_IMAGE.zsync"
fi
test -s "$OUT_IMAGE.zsync"
# zsyncmake uses the output file mtime, even when squashfs uses SOURCE_DATE_EPOCH.
python3 - "$OUT_IMAGE.zsync" "$SOURCE_DATE_EPOCH" <<'PYTHON'
from email.utils import formatdate
from pathlib import Path
import sys

path = Path(sys.argv[1])
header, body = path.read_bytes().split(b"\n\n", 1)
timestamp = formatdate(int(sys.argv[2]), usegmt=True).encode()
lines = [b"MTime: " + timestamp if line.startswith(b"MTime: ") else line for line in header.splitlines()]
path.write_bytes(b"\n".join(lines) + b"\n\n" + body)
PYTHON
echo "Created $OUT_IMAGE"
