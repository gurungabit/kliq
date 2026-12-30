#!/bin/sh
# Prints the text of this version's release: its part of CHANGELOG.md, then docs/RELEASE.md. Kliq
# shows the lines under "What's new" to people who are offered the update.
set -eu
cd "$(dirname "$0")/.."
echo "## What's new"
awk -v want="## $(cat VERSION)" '/^## / { on = $0 == want; next } on' CHANGELOG.md
cat docs/RELEASE.md
