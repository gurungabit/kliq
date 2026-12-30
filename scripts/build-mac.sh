#!/bin/sh
# Builds build/Kliq.app and signs it with the certificate KLIQ_SIGN names, by its SHA-1 hash, or with
# the local one (scripts/bootstrap-mac.sh).
set -eu
cd "$(dirname "$0")/.."
scripts/check-version.sh
export PATH="$HOME/.blood/bin:$PATH" MACOSX_DEPLOYMENT_TARGET=15.0
VERSION=$(cat VERSION)
APP=build/Kliq.app
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
blood build kliq.main -o build/kliq-bin
cp build/kliq-bin "$APP/Contents/MacOS/Kliq"
[ ! -f assets/Kliq.icns ] || cp assets/Kliq.icns "$APP/Contents/Resources/Kliq.icns"
cat > "$APP/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleIdentifier</key><string>app.kliq.Kliq</string>
  <key>CFBundleName</key><string>Kliq</string>
  <key>CFBundleDisplayName</key><string>Kliq</string>
  <key>CFBundleExecutable</key><string>Kliq</string>
  <key>CFBundleIconFile</key><string>Kliq</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>$VERSION</string>
  <key>CFBundleVersion</key><string>$VERSION</string>
  <key>LSMinimumSystemVersion</key><string>15.0</string>
  <key>LSUIElement</key><true/>
  <key>NSHighResolutionCapable</key><true/>
  <key>NSMicrophoneUsageDescription</key><string>Kliq adds your voice to a screen recording when you turn the microphone on.</string>
</dict>
</plist>
PLIST
plutil -lint -s "$APP/Contents/Info.plist"
SIGN=${KLIQ_SIGN:-$(security find-certificate -c "Kliq Local Dev" -Z 2>/dev/null | awk '/SHA-1 hash/ {print $3; exit}')}
if [ -z "$SIGN" ]; then
  echo "No 'Kliq Local Dev' certificate: run scripts/bootstrap-mac.sh. Signing ad hoc for now." >&2
  SIGN=-
fi
codesign --force --timestamp=none --sign "$SIGN" --identifier app.kliq.Kliq "$APP"
echo "Built $APP ($VERSION)"
