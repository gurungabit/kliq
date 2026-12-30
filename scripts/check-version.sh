#!/bin/sh
# The app knows its own version, for finding newer ones. It has to be the one in VERSION.
set -eu
cd "$(dirname "$0")/.."
VERSION=$(cat VERSION)
grep -q "^pub const VERSION: str = \"$VERSION\"\$" core/release.blood || {
  echo "core/release.blood has another version than the file VERSION ($VERSION)." >&2
  exit 1
}
grep -q "^## $VERSION\$" CHANGELOG.md || {
  echo "CHANGELOG.md has no section \"## $VERSION\", which is what people offered the update get to read." >&2
  exit 1
}
