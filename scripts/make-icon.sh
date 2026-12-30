#!/bin/sh
# Redraws the icons in assets/ from assets/icon.m. Only needed after changing the drawing.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
clang -fobjc-arc -framework AppKit assets/icon.m -o "$tmp/icon"
"$tmp/icon" "$tmp"
iconutil -c icns "$tmp/Kliq.iconset" -o assets/Kliq.icns
cp "$tmp/Kliq.png" assets/
cp "$tmp/Kliq.ico" app/
