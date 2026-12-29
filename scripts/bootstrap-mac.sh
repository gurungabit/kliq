#!/bin/sh
# Creates the local certificate that signs Kliq on this Mac, once. macOS ties the Screen Recording
# permission to the signature, so a stable one keeps the permission across rebuilds.
# The approach follows Switchblade's scripts/bootstrap.sh (MIT, commit eb0dbc1).
set -eu
NAME="Kliq Local Dev"
if security find-certificate -c "$NAME" >/dev/null 2>&1; then
  echo "'$NAME' already exists; nothing changed."
  exit 0
fi
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
cat > "$TMP/cert.cnf" <<CNF
[req]
distinguished_name = dn
x509_extensions = ext
prompt = no
[dn]
CN = $NAME
[ext]
keyUsage = critical, digitalSignature
extendedKeyUsage = critical, codeSigning
basicConstraints = critical, CA:false
CNF
PASS=$(/usr/bin/openssl rand -hex 16)
/usr/bin/openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -config "$TMP/cert.cnf" \
  -keyout "$TMP/key.pem" -out "$TMP/cert.pem" 2>/dev/null
/usr/bin/openssl pkcs12 -export -passout "pass:$PASS" -inkey "$TMP/key.pem" -in "$TMP/cert.pem" -out "$TMP/cert.p12"
# Only codesign may use the key without asking.
security import "$TMP/cert.p12" -k "$HOME/Library/Keychains/login.keychain-db" -P "$PASS" -T /usr/bin/codesign >/dev/null
echo "Created '$NAME' in the login keychain."
