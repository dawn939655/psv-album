#!/bin/bash
set -e
cd "$(dirname "$0")"
APP="$HOME/Applications/PSV相册.app"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
swiftc -swift-version 5 -O main.swift -o "$APP/Contents/MacOS/PSVAlbum" -framework Cocoa
cp sync.py config.json "$APP/Contents/Resources/"
cat > "$APP/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>PSV相册</string>
  <key>CFBundleDisplayName</key><string>PSV 截图相册</string>
  <key>CFBundleExecutable</key><string>PSVAlbum</string>
  <key>CFBundleIdentifier</key><string>com.snapsync.psvalbum</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>LSMinimumSystemVersion</key><string>12.0</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>LSApplicationCategoryType</key><string>public.app-category.photography</string>
</dict>
</plist>
PLIST
codesign --force --deep --sign - "$APP" 2>/dev/null || true
echo "建好：$APP"
