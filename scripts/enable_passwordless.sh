#!/usr/bin/env bash
set -euo pipefail

TARGET_USER="${SUDO_USER:-$USER}"
SUDOERS_FILE="/etc/sudoers.d/mac_android_tether"
ENGINE_BIN="/Applications/MacAndroidTether.app/Contents/Resources/rndis_tether"

if [ ! -x "$ENGINE_BIN" ]; then
    echo "Error: $ENGINE_BIN not found or not executable."
    echo "Run 'make install' first."
    exit 1
fi

TMP_FILE="$(mktemp)"
trap 'rm -f "$TMP_FILE"' EXIT

cat > "$TMP_FILE" <<EOF
# MacAndroidTether passwordless helper rule (scoped strictly to rndis_tether)
${TARGET_USER} ALL=(root) NOPASSWD: ${ENGINE_BIN} --json-status
${TARGET_USER} ALL=(root) NOPASSWD: ${ENGINE_BIN} --json-status --no-dns
${TARGET_USER} ALL=(root) NOPASSWD: /usr/bin/pkill -TERM -x rndis_tether
${TARGET_USER} ALL=(root) NOPASSWD: /usr/bin/pkill -KILL -x rndis_tether
${TARGET_USER} ALL=(root) NOPASSWD: /usr/bin/pkill -USR1 -x rndis_tether
EOF

echo "Validating sudoers rule..."
/usr/sbin/visudo -cf "$TMP_FILE"

echo "Installing $SUDOERS_FILE (you will be asked for your Mac password ONCE)..."
sudo /usr/bin/install -o root -g wheel -m 0440 "$TMP_FILE" "$SUDOERS_FILE"
sudo /usr/sbin/visudo -cf "$SUDOERS_FILE"

echo "Done! MacAndroidTether can now Start, Refresh, and Disconnect without asking for your password."
