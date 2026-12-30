#!/bin/sh
# Installs Kliq for this user, under ~/.local. `./install.sh --remove` takes it away again;
# settings and pictures stay.
set -eu
cd "$(dirname "$0")"
share=${XDG_DATA_HOME:-$HOME/.local/share}
app="$HOME/.local/opt/kliq"
entry="$share/applications/app.kliq.Kliq.desktop"
icon="$share/icons/hicolor/512x512/apps/app.kliq.Kliq.png"
if [ "${1:-}" = "--remove" ]; then
  rm -f "$HOME/.local/bin/kliq" "$entry" "$icon" "$app/kliq" "$app/libwgpu_native.so"
  rmdir "$app" 2>/dev/null || true
  echo "Removed Kliq."
  exit 0
fi
mkdir -p "$app" "$HOME/.local/bin" "$share/applications" "$(dirname "$icon")"
# A Kliq that is running keeps the files it has open, so each new one takes the old one's name.
for f in kliq libwgpu_native.so; do
  cp "$f" "$app/$f.new"
  mv -f "$app/$f.new" "$app/$f"
done
ln -sf "$app/kliq" "$HOME/.local/bin/kliq"
cp kliq.png "$icon"
# The full path, because ~/.local/bin isn't on every desktop's PATH.
sed "s|^Exec=kliq|Exec=$app/kliq|" app.kliq.Kliq.desktop > "$entry"
update-desktop-database "$share/applications" 2>/dev/null || true
echo "Installed Kliq. Start it from the app menu or with ~/.local/bin/kliq."
command -v tesseract >/dev/null 2>&1 || echo "For copying text out of the screen, also install tesseract."
