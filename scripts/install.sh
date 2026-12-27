#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
APP_SRC="$ROOT_DIR/build/MacAndroidTether.app"
APP_DST="/Applications/MacAndroidTether.app"

if [ ! -d "$APP_SRC" ]; then
    echo "App bundle not found. Run 'make all' first."
    exit 1
fi

echo "Installing MacAndroidTether.app to /Applications..."
rm -rf "$APP_DST"
cp -R "$APP_SRC" "$APP_DST"
echo "Installed to $APP_DST"
echo "Launch with: open -a MacAndroidTether"
