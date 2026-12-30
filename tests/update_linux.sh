#!/bin/sh
# Replaces a made-up Kliq with a newer one from a server on this computer, with the real install.sh.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
server=
trap '[ -z "$server" ] || kill "$server"; rm -rf "$tmp"' EXIT
export HOME="$tmp/home" XDG_DATA_HOME="$tmp/home/.local/share"
app="$HOME/.local/opt/kliq"
mkdir -p "$app" "$tmp/web" "$tmp/kliq-9"
${CLANG:-clang} -std=c23 -Wall -Wextra -Wno-unused-parameter -Inative -Inative/linux tests/update_linux_test.c native/linux/update_linux.c \
  $(pkg-config --cflags --libs gio-2.0) -pthread -o "$app/kliq"
cp assets/linux/install.sh assets/linux/app.kliq.Kliq.desktop "$tmp/kliq-9/"
: > "$tmp/kliq-9/kliq.png"
echo library > "$tmp/kliq-9/libwgpu_native.so"
printf '#!/bin/sh\necho "new $*" > "%s/started"\n' "$tmp" > "$tmp/kliq-9/kliq"
chmod +x "$tmp/kliq-9/kliq" "$tmp/kliq-9/install.sh"
tar -C "$tmp" -czf "$tmp/web/new.tar.gz" kliq-9
echo nonsense > "$tmp/web/bad.tar.gz"
python3 -m http.server 8948 --bind 127.0.0.1 --directory "$tmp/web" >/dev/null 2>&1 &
server=$!
for _ in 1 2 3 4 5 6 7 8 9 10; do curl -fso /dev/null http://127.0.0.1:8948/ && break; sleep 0.3; done
cp "$app/kliq" "$tmp/copy"
"$tmp/copy" elsewhere
"$app/kliq" http://127.0.0.1:8948 "$tmp/download"
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do [ -f "$tmp/started" ] && break; sleep 0.25; done
[ "$(cat "$tmp/started")" = "new --login" ]
[ "$(cat "$app/libwgpu_native.so")" = library ]
[ ! -e "$app/kliq.new" ] && [ ! -e "$app/libwgpu_native.so.new" ] && [ ! -e "$tmp/unpacked" ]
echo "The update on Linux works."
