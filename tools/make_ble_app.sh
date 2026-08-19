#!/bin/sh
#
# Build a minimal .app bundle that can use Bluetooth on macOS.
#
# WHY THIS IS NECESSARY
#
# macOS kills any process that touches CoreBluetooth unless its executable's
# Info.plist declares NSBluetoothAlwaysUsageDescription. The system Python has
# no such key, so `python3 anything-using-bleak.py` dies with SIGABRT, no
# traceback, exit 134 -- it looks like a crash in Python rather than a refused
# permission. The crash report says so plainly:
#
#   "namespace":"TCC" ... "The app's Info.plist must contain an
#    NSBluetoothAlwaysUsageDescription key"
#
# No amount of toggling System Settings fixes that, because the process never
# gets far enough to ask.
#
# Wrapping the interpreter in a bundle that declares the key gets past it: the
# TCC kill stops and CoreBluetooth returns a normal state instead. The bundle
# must be launched through LaunchServices (`open -a`), not exec'd directly --
# run directly, macOS attributes the request to the PARENT application and
# ignores our Info.plist entirely.
#
# Granting the permission itself still needs a human: look for "BLEPython"
# under System Settings > Privacy & Security > Bluetooth.
#
# IF LAUNCHING SUDDENLY FAILS WITH -1712
#
# open -a can start returning error -1712, a LaunchServices timeout, after the
# bundle has been launched many times in a session. The bundle is fine: its
# interpreter still runs when executed directly, and the tools still import.
# LaunchServices has simply wedged on that bundle identity.
#
# Rebuilding in place does NOT clear it, and neither does lsregister -f. What
# does is a bundle under a different name:
#
#   sh tools/make_ble_app.sh ~/.rt950/alt
#   mv ~/.rt950/alt/BLEPython.app ~/.rt950/alt/RT950BLE.app
#
# Worth knowing before concluding the machine needs a restart, which is what it
# looks like from the error alone.
#
# USAGE
#   sh tools/make_ble_app.sh [dest-dir]           # build it
#   open -a <dest>/BLEPython.app --args script.py # run something with it
#
# The wrapped script cannot use stdout -- LaunchServices detaches it -- so have
# it write results to a file.

set -e

DEST="${1:-$HOME/.rt950}"
APP="$DEST/BLEPython.app"

PYBIN=$(python3 -c 'import sys; print(sys.executable)')
PYLIB=$(otool -L "$PYBIN" | awk '/@executable_path/ {print $1; exit}')

# Resolve @executable_path/../Python3 to the real framework binary. Copying the
# interpreter breaks that relative path, so the bundle needs its own link.
# Walk up from the interpreter looking for the framework binary. The layout
# differs between the CommandLineTools python (three levels up) and a
# python.org install, so search rather than hardcode a depth.
FRAMEWORK=""
DIR=$(dirname "$PYBIN")
for _ in 1 2 3 4 5; do
    DIR=$(dirname "$DIR")
    [ "$DIR" = "/" ] && break
    FOUND=$(find "$DIR" -maxdepth 7 -path '*Python3.framework*' -name Python3 \
                 -type f 2>/dev/null | head -1)
    if [ -n "$FOUND" ]; then FRAMEWORK="$FOUND"; break; fi
done

if [ -z "$FRAMEWORK" ]; then
    echo "could not locate the Python3 framework binary next to $PYBIN" >&2
    exit 1
fi

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS"
cp "$PYBIN" "$APP/Contents/MacOS/blepython"
ln -s "$FRAMEWORK" "$APP/Contents/Python3"

cat > "$APP/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleExecutable</key><string>blepython</string>
  <key>CFBundleIdentifier</key><string>local.rt950.blepython</string>
  <key>CFBundleName</key><string>BLEPython</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>NSBluetoothAlwaysUsageDescription</key>
  <string>Flash RT-950 Pro firmware over Bluetooth LE.</string>
  <key>NSBluetoothPeripheralUsageDescription</key>
  <string>Flash RT-950 Pro firmware over Bluetooth LE.</string>
</dict>
PLIST
echo '</plist>' >> "$APP/Contents/Info.plist"

# Sign the whole BUNDLE, not just the inner binary.
#
# TCC reads the usage description from the signed bundle identity. Signing only
# Contents/MacOS/blepython leaves the bundle itself unsigned, so macOS never
# associates Info.plist with the running process and kills it for a missing
# NSBluetoothAlwaysUsageDescription -- with the plist sitting right there, valid
# and correct. That failure is indistinguishable from having no plist at all,
# which is exactly how it was misdiagnosed the first time.
codesign --force --deep --sign - "$APP" >/dev/null 2>&1 || true

echo "built $APP"
echo
echo "test it:"
echo "  open -a \"$APP\" --args /path/to/script.py"
echo
echo "then grant Bluetooth to \"BLEPython\" in"
echo "  System Settings > Privacy & Security > Bluetooth"
