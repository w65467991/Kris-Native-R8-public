#!/bin/sh
# Build a local macOS application with the microphone usage description that
# macOS requires for call audio. Renode and firmware remain external.
set -eu
root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
swift build --package-path "$root" -c release
bin=$(swift build --package-path "$root" -c release --show-bin-path)
app="$root/.build/RayNeoSimulator.app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
cp "$bin/RayNeoSimulator" "$app/Contents/MacOS/"
for dir in scripts platform; do
    ditto "$bin/RayNeo-io-on-Mac_RayNeoSimulator.bundle/$dir" "$app/Contents/Resources/$dir"
done
cat > "$app/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>local.rayneo.simulator</string>
  <key>CFBundleExecutable</key><string>RayNeoSimulator</string>
  <key>CFBundleName</key><string>RayNeoSimulator</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>LSMinimumSystemVersion</key><string>14.0</string>
  <key>NSMicrophoneUsageDescription</key><string>使用 Mac 麦克风作为模拟通话的音频输入。</string>
  <key>NSSpeechRecognitionUsageDescription</key><string>识别模拟眼镜的语音唤醒词。</string>
</dict></plist>
PLIST
codesign --force --sign - "$app"
printf '%s\n' "$app"
