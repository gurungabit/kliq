#!/bin/sh
# Copies a file with Kliq's own code and reads it back as other programs do. Needs xvfb-run and xclip,
# and changes the clipboard of the X server it runs on: xvfb-run tests/clipboard_linux.sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
file="$tmp/Kliq a%b ü.mp4"
echo video > "$file"
${CLANG:-clang} -std=c23 -Inative -Inative/linux tests/clipboard_linux_test.c native/linux/*.c native/gif.c \
  $(pkg-config --cflags --libs gio-2.0 xcb xcb-randr xcb-shm xcb-composite libpng wayland-client dbus-1) -ldl -lm -pthread -o "$tmp/copy"
"$tmp/copy" "$file" > "$tmp/out" &
for _ in 1 2 3 4 5 6 7 8 9 10; do grep -q ready "$tmp/out" && break; sleep 0.2; done
uri=$(xclip -selection clipboard -o -t text/uri-list | tr -d '\r')
[ "$uri" = "file://$tmp/Kliq%20a%25b%20%C3%BC.mp4" ]
[ "$(xclip -selection clipboard -o -t x-special/gnome-copied-files)" = "copy
$uri" ]
xclip -selection clipboard -o -t TARGETS | grep -qx text/uri-list
if xclip -selection clipboard -o -t image/png > /dev/null 2>&1; then exit 1; fi
wait
echo "A copied file reads back on Linux."
