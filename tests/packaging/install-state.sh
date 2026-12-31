#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
STAGE="$(mktemp -d "${TMPDIR:-/tmp}/lcs-install-state.XXXXXX")"
trap 'rm -rf "$STAGE"' EXIT

make -C "$ROOT_DIR" install DESTDIR="$STAGE" >/dev/null
[[ "$(stat -c '%a' "$STAGE/var/lib/lcs")" == 700 ]]

DPKG_ROOT="$STAGE" sh "$ROOT_DIR/debian/lcs.postinst" configure
[[ "$(stat -c '%a' "$STAGE/etc/lcs/lcs.conf")" == 600 ]]
printf '%s\n' 'retained transaction state' >"$STAGE/var/lib/lcs/transaction.json"
printf '%s\n' '# retained static config' >>"$STAGE/etc/lcs/lcs.conf"

# Simulate reinstall/upgrade: neither installation nor postinst may replace
# daemon-managed files or an administrator's existing static configuration.
make -C "$ROOT_DIR" install DESTDIR="$STAGE" >/dev/null
DPKG_ROOT="$STAGE" sh "$ROOT_DIR/debian/lcs.postinst" configure 1.1.1
[[ "$(stat -c '%a' "$STAGE/var/lib/lcs")" == 700 ]]
[[ "$(cat "$STAGE/var/lib/lcs/transaction.json")" == 'retained transaction state' ]]
[[ "$(tail -1 "$STAGE/etc/lcs/lcs.conf")" == '# retained static config' ]]

# The file may hold the secret. 1.1 created it readable for everyone.
mode_after_upgrade() { DPKG_ROOT="$STAGE" sh "$ROOT_DIR/debian/lcs.postinst" configure 1.1.1; stat -c '%a' "$STAGE/etc/lcs/lcs.conf"; }
chmod 644 "$STAGE/etc/lcs/lcs.conf"
[[ "$(mode_after_upgrade)" == 644 ]] # Without a secret.
echo ' secret = value' >>"$STAGE/etc/lcs/lcs.conf"
[[ "$(mode_after_upgrade)" == 600 ]]
chmod 640 "$STAGE/etc/lcs/lcs.conf"
[[ "$(mode_after_upgrade)" == 640 ]] # Chosen by the administrator.

# A removal keeps everything, a purge only files of others.
DPKG_ROOT="$STAGE" sh "$ROOT_DIR/debian/lcs.postrm" remove
[[ -f "$STAGE/etc/lcs/lcs.conf" && -f "$STAGE/var/lib/lcs/transaction.json" ]]
echo hook >"$STAGE/etc/lcs/my-hook"
DPKG_ROOT="$STAGE" sh "$ROOT_DIR/debian/lcs.postrm" purge
[[ ! -e "$STAGE/etc/lcs/lcs.conf" && ! -e "$STAGE/var/lib/lcs" && -f "$STAGE/etc/lcs/my-hook" ]]
rm "$STAGE/etc/lcs/my-hook"
DPKG_ROOT="$STAGE" sh "$ROOT_DIR/debian/lcs.postrm" purge
[[ ! -e "$STAGE/etc/lcs" ]]
DPKG_ROOT="$STAGE" sh "$ROOT_DIR/debian/lcs.postrm" purge
echo "installation and Debian state-preservation tests passed"
