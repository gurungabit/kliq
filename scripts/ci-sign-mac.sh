#!/bin/sh
# On GitHub: puts the certificate that signs releases into a keychain of its own, and tells
# build-mac.sh to use it. macOS ties the Screen Recording permission to the certificate, so with the
# same one every time an update keeps the permission. Without the secrets, such as for a pull
# request, the build is signed ad hoc.
set -eu
if [ -z "${MAC_SIGNING_KEY:-}" ]; then
  echo "No signing key here, so this build is signed ad hoc."
  exit 0
fi
umask 077
keychain="$RUNNER_TEMP/kliq.keychain-db"
pass=$(/usr/bin/openssl rand -hex 24)
printf %s "$MAC_SIGNING_KEY" | /usr/bin/openssl base64 -d -A > "$RUNNER_TEMP/key.p12"
security create-keychain -p "$pass" "$keychain"
security set-keychain-settings -lut 3600 "$keychain"
security unlock-keychain -p "$pass" "$keychain"
security import "$RUNNER_TEMP/key.p12" -k "$keychain" -P "$MAC_SIGNING_PASSWORD" -T /usr/bin/codesign >/dev/null
rm -f "$RUNNER_TEMP/key.p12"
# Lets codesign use the key without a dialog nobody could answer.
security set-key-partition-list -S apple-tool:,apple: -s -k "$pass" "$keychain" >/dev/null
security list-keychains -d user -s "$keychain" login.keychain-db
hash=$(security find-certificate -c "Kliq Releases" -Z "$keychain" | awk '/SHA-1 hash/ {print $3; exit}')
[ -n "$hash" ] || { echo "The signing key has no 'Kliq Releases' certificate." >&2; exit 1; }
echo "KLIQ_SIGN=$hash" >> "$GITHUB_ENV"
echo "Signing with 'Kliq Releases' ($hash)."
