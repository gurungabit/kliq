#!/bin/sh
# Puts Blood 0.0.26 in ~/.blood/bin on a build machine (macOS or Linux), checked against its hash.
set -eu
version=0.0.26
case "$(uname -s)-$(uname -m)" in
  Darwin-arm64) name=macos-arm64 hash=d057a989731a975d68da322a5cee546b72dff5a0553ae9a7df0bf3cdbe2bf028 ;;
  Linux-x86_64) name=linux-x86_64 hash=48d8559540831112ae35d5699db990eec5176566eee8e3ac29505fd34e62c1e6 ;;
  Linux-aarch64) name=linux-arm64 hash=5dfb7513c951b806aa32caf6c2bfedefd07e509571634624f5f27062ad219870 ;;
  *) echo "No Blood for this computer" >&2; exit 1 ;;
esac
file="${TMPDIR:-/tmp}/blood-$version.tar.gz"
curl -fsSL --retry 3 -o "$file" "https://github.com/anomalyco/blood/releases/download/v$version/blood-$version-$name.tar.gz"
echo "$hash  $file" | shasum -a 256 -c -
mkdir -p "$HOME/.blood/bin"
tar -xzf "$file" -C "$HOME/.blood/bin"
"$HOME/.blood/bin/blood" --version
