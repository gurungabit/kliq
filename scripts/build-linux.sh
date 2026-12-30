#!/bin/sh
# Builds dist/kliq-VERSION-linux-ARCH.tar.gz. Run it on Linux; see docs/BUILDING.md for what it needs.
# wgpu-native 29 is looked for in $WGPU_NATIVE (default /usr/local): include/webgpu and lib.
set -eu
cd "$(dirname "$0")/.."
scripts/check-version.sh
export PATH="$HOME/.blood/bin:$PATH"
VERSION=$(cat VERSION)
WGPU=${WGPU_NATIVE:-/usr/local}
lib="$WGPU/lib/libwgpu_native.so"
if [ ! -f "$lib" ] || [ ! -f "$WGPU/include/webgpu/webgpu.h" ]; then
  echo "wgpu-native 29 not found in $WGPU. Unpack a release from https://github.com/gfx-rs/wgpu-native/releases and set WGPU_NATIVE to that folder." >&2
  exit 1
fi
mkdir -p build/linux dist
out="$PWD/build/linux"
# Blood calls this as its C compiler. It adds the library's folder and lets the program find a copy
# of the library next to itself. Two calls need care: `-v` only asks about the compiler and fails
# with linker flags, and Blood refuses a list of headers (-MD) that names one outside its packages
# and /usr, so system headers, which these are here, stay off the list (-MMD).
cat > "$out/kliq-clang" <<CC
#!/bin/sh
[ "\$1" != "-v" ] || exec ${CLANG:-clang} "\$@"
for a; do
  shift
  [ "\$a" != "-MD" ] || a=-MMD
  set -- "\$@" "\$a"
done
exec ${CLANG:-clang} -DUI_LINUX_HAS_WGPU=1 -isystem "$WGPU/include" -L"$WGPU/lib" -Wl,-rpath,'\$ORIGIN' "\$@"
CC
chmod +x "$out/kliq-clang"
BLOOD_CC="$out/kliq-clang" blood build kliq.main -o "$out/kliq"
name="kliq-$VERSION-linux-$(uname -m)"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/$name"
cp "$out/kliq" assets/linux/app.kliq.Kliq.desktop assets/linux/install.sh LICENSE THIRD-PARTY.md "$tmp/$name/"
cp -L "$lib" "$tmp/$name/libwgpu_native.so"
cp -L "$lib" "$out/libwgpu_native.so"
cp assets/Kliq.png "$tmp/$name/kliq.png"
cp -R licenses "$tmp/$name/licenses"
chmod +x "$tmp/$name/install.sh"
tar -C "$tmp" -czf "dist/$name.tar.gz" "$name"
echo "Built dist/$name.tar.gz"
