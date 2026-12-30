#!/bin/sh
# Installs FIDENNE Core as a systemd service from a build directory.
# Usage: sudo packaging/systemd/install.sh <build-dir>
# Creates the system user "fidenne", copies the three binaries to /usr/local/bin,
# the unit to /etc/systemd/system and, if missing, /etc/fidenne-core/fidenne-core.env.
# It does not enable or start the service: edit the env file first.
set -eu
BUILD=${1:?usage: install.sh <build-dir>}
HERE=$(cd "$(dirname "$0")" && pwd)
[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 1; }
for b in fidenne-cored fidenne-scan-worker fidenne-core; do
  [ -x "$BUILD/$b" ] || { echo "missing $BUILD/$b" >&2; exit 1; }
done
if ! id fidenne >/dev/null 2>&1; then
  useradd --system --home-dir /var/lib/fidenne-core --no-create-home --shell /usr/sbin/nologin fidenne
fi
# The scan worker must sit next to the daemon.
install -m 0755 "$BUILD/fidenne-cored" "$BUILD/fidenne-scan-worker" "$BUILD/fidenne-core" /usr/local/bin/
install -m 0644 "$HERE/fidenne-cored.service" /etc/systemd/system/fidenne-cored.service
install -d -m 0755 /etc/fidenne-core
[ -f /etc/fidenne-core/fidenne-core.env ] || install -m 0644 "$HERE/fidenne-core.env" /etc/fidenne-core/fidenne-core.env
systemctl daemon-reload 2>/dev/null || true
cat <<MSG
Installed. Next:
  1. Edit /etc/fidenne-core/fidenne-core.env if you want to change the defaults
     (for example FIDENNE_MUSIC_ROOTS). The user "fidenne" needs read access to those folders.
  2. sudo systemctl enable --now fidenne-cored
  3. The claim code is printed in the log: journalctl -u fidenne-cored
MSG
