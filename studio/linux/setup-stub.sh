#!/bin/sh
# Frame Studio setup for Linux: one file. Run it (sh FrameStudio-linux-x64-setup.sh, or double-click it once it's
# marked executable) and it installs Frame Studio for you, or updates the one installed. Options as install.sh's:
# --uninstall, --prefix DIR, --yes. Made by scripts/build-studio.sh: this header, then the program as a .tar.gz.
set -eu
TMP=$(mktemp -d "${TMPDIR:-/tmp}/frame-studio-setup.XXXXXX")
trap 'rm -rf "$TMP"' EXIT INT TERM
LINE=$(awk '/^__FRAME_STUDIO_ARCHIVE__$/ { print NR + 1; exit }' "$0")
if ! tail -n "+$LINE" "$0" | tar -xzf - -C "$TMP" 2>/dev/null; then
    echo "Frame Studio setup: this file is damaged or cut short. Download it again." >&2
    exit 1
fi
DIR=$(find "$TMP" -mindepth 1 -maxdepth 1 -type d | head -1)
sh "$DIR/install.sh" "$@"
exit $?
__FRAME_STUDIO_ARCHIVE__
