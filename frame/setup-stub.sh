#!/bin/sh
# Frame Home setup: one file, run on the Steam Frame itself (Desktop Mode). Double-click it (once it's marked
# executable: right-click > Properties > Permissions > Is executable), or in Konsole: sh FrameHome-setup.sh
# It installs Frame Home, or updates / uninstalls the one installed, in a few dialogs (payload/manage.sh).
# Made by scripts/build-frame-home.sh: this header, then the headset files as a .tar.gz.
set -eu
TMP=$(mktemp -d "${TMPDIR:-/tmp}/frame-home-setup.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM
LINE=$(awk '/^__FRAME_HOME_ARCHIVE__$/ { print NR + 1; exit }' "$0")
if ! tail -n "+$LINE" "$0" | tar -xzf - -C "$TMP" 2>/dev/null; then
    echo "Frame Home setup: this file is damaged or cut short. Download it again." >&2
    exit 1
fi
sh "$TMP/payload/manage.sh" "$@"
exit $?
__FRAME_HOME_ARCHIVE__
