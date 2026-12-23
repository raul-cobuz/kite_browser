#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT_DIR"
export TZ=UTC LC_ALL=C
export SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-$(git log -1 --format=%ct 2>/dev/null || stat -c %Y CMakeLists.txt)}"

VERSION="${VERSION:-$(sed -n 's/^project(kite_browser VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)}"
VERSION="${VERSION:-0.1.0}"
APP_ID="io.github.kitebrowser.Kite"
MANIFEST="packaging/flatpak/${APP_ID}.yml"

if ! command -v flatpak-builder >/dev/null 2>&1; then
    echo "Error: flatpak-builder is not installed." >&2
    exit 1
fi

mkdir -p dist
flatpak-builder --force-clean --repo=dist/flatpak-repo dist/flatpak-build "$MANIFEST"

if command -v flatpak >/dev/null 2>&1; then
    flatpak build-bundle dist/flatpak-repo "dist/Kite-${VERSION}.flatpak" "$APP_ID"
    echo "Created dist/Kite-${VERSION}.flatpak"
fi
