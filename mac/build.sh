#!/bin/bash
# Builds DS-WiFi-Assistant.app (Apple Silicon + Intel) and the command-line tool. Needs Xcode Command Line Tools.
set -euo pipefail
cd "$(dirname "$0")"
APP=DS-WiFi-Assistant.app
# the version the Info.plist below says; crash reports carry it
VERSION=$(sed -n 's/.*CFBundleShortVersionString<\/key><string>\([^<]*\)<.*/\1/p' "$(basename "$0")")
rm -rf "$APP" build && mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" build

# Universal 2, OS X 10.9 and later (the arm64 slice is always 11.0+). Compiled with ARC but linked
# without it: libobjc has the ARC calls since 10.7, and new SDKs no longer ship libarclite.
FLAGS="-Wall -Wno-deprecated-declarations -arch arm64 -arch x86_64 -mmacosx-version-min=10.9"
clang $FLAGS -fobjc-arc -c ds_wifi_assistant_mac.m -o build/tool.o
clang $FLAGS build/tool.o -framework Foundation -framework CoreWLAN -o ds-wifi-assistant
clang $FLAGS -fobjc-arc -DAPP_VERSION=\"$VERSION\" -c App.m -o build/app.o
clang $FLAGS build/app.o -framework Cocoa -o "$APP/Contents/MacOS/DS-WiFi-Assistant"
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
  <key>CFBundleShortVersionString</key><string>1.2.0</string>
  <key>CFBundleVersion</key><string>3</string>
  <key>LSMinimumSystemVersion</key><string>10.9</string>
  <key>NSHighResolutionCapable</key><true/>
</dict></plist>
EOF
codesign --force --deep -s - "$APP"
rm -rf build
echo "Built $APP"
