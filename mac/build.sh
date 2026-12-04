#!/bin/bash
# Builds DS-WiFi-Assistant.app (Apple Silicon + Intel) and the command-line tool. Needs Xcode Command Line Tools.
set -euo pipefail
cd "$(dirname "$0")"
APP=DS-WiFi-Assistant.app
rm -rf "$APP" build && mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" build

clang -fobjc-arc -Wall -arch arm64 -arch x86_64 -mmacosx-version-min=13.0 \
  -framework Foundation -framework CoreWLAN ds_wifi_assistant_mac.m -o ds-wifi-assistant
for arch in arm64 x86_64; do
  swiftc -O -parse-as-library -target $arch-apple-macos13.0 App.swift -o build/app-$arch
done
lipo -create build/app-arm64 build/app-x86_64 -output "$APP/Contents/MacOS/DS-WiFi-Assistant"
cp ds-wifi-assistant AppIcon.icns "$APP/Contents/Resources/"

cat > "$APP/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleExecutable</key><string>DS-WiFi-Assistant</string>
  <key>CFBundleIconFile</key><string>AppIcon</string>
  <key>CFBundleIdentifier</key><string>org.dswifiassistant.app</string>
  <key>CFBundleName</key><string>DS-WiFi-Assistant</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>1.0.1</string>
  <key>CFBundleVersion</key><string>2</string>
  <key>LSMinimumSystemVersion</key><string>13.0</string>
  <key>NSHighResolutionCapable</key><true/>
</dict></plist>
EOF
codesign --force --deep -s - "$APP"
rm -rf build
echo "Built $APP"
