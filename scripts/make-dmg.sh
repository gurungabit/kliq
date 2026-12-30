#!/bin/sh
# Builds dist/Kliq-VERSION.dmg: the app next to a shortcut to Applications.
set -eu
cd "$(dirname "$0")/.."
scripts/build-mac.sh
VERSION=$(cat VERSION)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
chmod 755 "$tmp"
mkdir -p dist
cp -R build/Kliq.app "$tmp/Kliq.app"
mkdir "$tmp/Licenses"
cp LICENSE "$tmp/Licenses/Kliq.txt"
cp THIRD-PARTY.md "$tmp/Licenses/Third-party software.md"
cp licenses/* "$tmp/Licenses/"
ln -s /Applications "$tmp/Applications"
rm -f "dist/Kliq-$VERSION.dmg"
hdiutil create -quiet -volname Kliq -srcfolder "$tmp" -format UDZO "dist/Kliq-$VERSION.dmg"
hdiutil verify -quiet "dist/Kliq-$VERSION.dmg"
echo "Built dist/Kliq-$VERSION.dmg"
