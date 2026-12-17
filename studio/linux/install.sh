#!/bin/sh
# Frame Studio for Linux: installs the program beside this script for the person running it (no sudo needed).
#
#   ./install.sh               install, or update the one installed (your environments and settings stay)
#   ./install.sh --uninstall   take it away again, with everything it made; asks whether to keep your saved
#                              environments (Documents/Frame Studio), unless --keep-environments or
#                              --delete-environments says
#   ./install.sh --prefix DIR  install into DIR instead of ~/.local/opt/frame-studio
#   ./install.sh --yes         don't ask first
#
# What it puts where: the program in ~/.local/opt/frame-studio; a "frame-studio" command in ~/.local/bin; the app
# menu's entry, its icons and the .fenv / .fbundle file types in ~/.local/share (written by Frame Studio itself:
# "Frame Studio --register-desktop"). Your own files live elsewhere (~/.local/share/FrameStudio and
# Documents/Frame Studio) and are never touched.
# Started without a terminal (double-clicked), it asks and answers in dialogs (kdialog or zenity).
set -eu

SRC=$(cd "$(dirname "$0")" && pwd)
DEST="${FRAME_STUDIO_PREFIX:-$HOME/.local/opt/frame-studio}"
UNINSTALL=0
YES=0
KEEP=""
while [ $# -gt 0 ]; do
    case "$1" in
        --uninstall) UNINSTALL=1; shift ;;
        --keep-environments) KEEP=keep; shift ;;
        --delete-environments) KEEP=all; shift ;;
        --prefix) DEST=$2; shift 2 ;;
        -y|--yes) YES=1; shift ;;
        -h|--help) sed -n '2,15p' "$0"; exit 0 ;;
        *) echo "install.sh: unknown option $1 (--help lists them)" >&2; exit 2 ;;
    esac
done
BIN_DIR="$HOME/.local/bin"
DATA="${XDG_DATA_HOME:-$HOME/.local/share}"
PROGRAM="Frame Studio"

# ── Talking to the person: the terminal when there is one, else a dialog ──
GUI=""
if [ ! -t 0 ] && [ ! -t 1 ] && { [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; }; then
    if command -v kdialog >/dev/null 2>&1; then GUI=kdialog
    elif command -v zenity >/dev/null 2>&1; then GUI=zenity; fi
fi
say() { echo "Frame Studio: $*"; }
tell() {   # the result, shown once at the end
    if [ "$GUI" = kdialog ]; then kdialog --title "Frame Studio" --msgbox "$1" 2>/dev/null || true
    elif [ "$GUI" = zenity ]; then zenity --info --title "Frame Studio" --no-wrap --text "$1" 2>/dev/null || true
    else say "$1"; fi
}
fail() {
    if [ "$GUI" = kdialog ]; then kdialog --title "Frame Studio" --error "$1" 2>/dev/null || true
    elif [ "$GUI" = zenity ]; then zenity --error --title "Frame Studio" --no-wrap --text "$1" 2>/dev/null || true
    else echo "Frame Studio: $1" >&2; fi
    exit 1
}
confirm() {
    [ "$YES" = 1 ] && return 0
    if [ "$GUI" = kdialog ]; then kdialog --title "Frame Studio" --yesno "$1" 2>/dev/null
    elif [ "$GUI" = zenity ]; then zenity --question --title "Frame Studio" --no-wrap --text "$1" 2>/dev/null
    elif [ -t 0 ]; then printf '%s [Y/n] ' "$1"; read -r a; case "$a" in n*|N*) return 1 ;; *) return 0 ;; esac
    else return 0; fi
}
# the installed copy open (another copy elsewhere, a build or a download, doesn't matter here)
running() {
    for pid in $(pgrep -x "$PROGRAM" 2>/dev/null); do
        case "$(readlink "/proc/$pid/exe" 2>/dev/null)" in "$DEST"/*) return 0 ;; esac
    done
    return 1
}
# ask_choice QUESTION YES-LABEL NO-LABEL -> 0 yes, 1 no, 2 cancelled
ask_choice() {
    if [ "$GUI" = kdialog ]; then kdialog --title "Frame Studio" --yesnocancel "$1" --yes-label "$2" --no-label "$3" 2>/dev/null; r=$?; [ $r -le 1 ] && return $r; return 2
    elif [ "$GUI" = zenity ]; then a=$(zenity --question --title "Frame Studio" --no-wrap --text "$1" --ok-label "$2" --cancel-label Cancel --extra-button "$3" 2>/dev/null); r=$?
        [ "$a" = "$3" ] && return 1; [ $r -eq 0 ] && return 0; return 2
    elif [ -t 0 ]; then printf '%s\n  1) %s\n  2) %s\nChoose 1 or 2 (anything else cancels): ' "$1" "$2" "$3"; read -r a || a=""
        case "$a" in 1) return 0 ;; 2) return 1 ;; *) return 2 ;; esac
    else return 0; fi   # (no one to ask: keep)
}

refresh_caches() {
    command -v update-mime-database >/dev/null 2>&1 && update-mime-database "$DATA/mime" >/dev/null 2>&1 || true
    command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$DATA/applications" >/dev/null 2>&1 || true
    [ -f "$DATA/icons/hicolor/index.theme" ] && command -v gtk-update-icon-cache >/dev/null 2>&1 &&
        gtk-update-icon-cache -q -t "$DATA/icons/hicolor" >/dev/null 2>&1 || true
    for k in kbuildsycoca6 kbuildsycoca5; do
        if command -v $k >/dev/null 2>&1; then $k >/dev/null 2>&1 || true; break; fi
    done
}

# ── Uninstall ──
if [ "$UNINSTALL" = 1 ]; then
    if [ -z "$KEEP" ]; then
        if [ "$YES" = 1 ]; then KEEP=keep
        else
            ask_choice "Remove Frame Studio from this computer?

Everything it installed and made goes: the program, its app menu entry, icons and file types, settings and caches,
and Frame Home for this computer's SteamVR if Studio installed it.

Keep your saved environments (Documents/Frame Studio)?" "Keep my environments" "Delete them too"
            case $? in 0) KEEP=keep ;; 1) KEEP=all ;; *) exit 0 ;; esac
        fi
    fi
    running && fail "Frame Studio is open. Close it, then run this again."
    # Frame Home for this computer's SteamVR (Studio's Headset tab installs it from pc/): its own uninstaller, with
    # the same answer about environments.
    if [ -f "$HOME/frame-home/frame-switcher.vrmanifest" ] && [ -f "$DEST/pc/install.sh" ]; then
        say "removing Frame Home from this computer's SteamVR"
        sh "$DEST/pc/install.sh" uninstall "$KEEP" || say "(Frame Home's uninstaller reported a problem: see above)"
    fi
    # Studio's own files: settings, recent list, caches, logs, updates; with "keep", the home edits stay beside
    # the saved environments (they're your work too).
    STUDIO_DATA="$DATA/FrameStudio"
    if [ -d "$STUDIO_DATA" ]; then
        for item in "$STUDIO_DATA"/* "$STUDIO_DATA"/.[!.]*; do
            [ -e "$item" ] || continue
            [ "$KEEP" = keep ] && [ "$(basename "$item")" = edits ] && continue
            rm -rf "$item"
        done
        rmdir "$STUDIO_DATA" 2>/dev/null || true
    fi
    if [ "$KEEP" = all ]; then
        DOCS=$(xdg-user-dir DOCUMENTS 2>/dev/null || true)
        [ -n "$DOCS" ] && [ "$DOCS" != "$HOME" ] && [ -d "$DOCS" ] || DOCS="$HOME/Documents"
        [ -d "$DOCS/Frame Studio" ] && rm -rf "$DOCS/Frame Studio"
    fi
    rm -f "${TMPDIR:-/tmp}"/frame-video-import.* 2>/dev/null || true
    # Studio as the program for .fenv / .fbundle, if it was
    MIMEAPPS="${XDG_CONFIG_HOME:-$HOME/.config}/mimeapps.list"
    [ -f "$MIMEAPPS" ] && grep -q 'frame-studio\.desktop' "$MIMEAPPS" && sed -i '/^application\/x-frame-\(environment\|bundle\)=/d' "$MIMEAPPS"
    # (what the installer and Studio's own registration made)
    if [ -L "$BIN_DIR/frame-studio" ] || [ -f "$BIN_DIR/frame-studio" ]; then rm -f "$BIN_DIR/frame-studio"; fi
    rm -f "$DATA/applications/frame-studio.desktop" "$DATA/mime/packages/frame-studio.xml"
    for f in "$DATA"/icons/hicolor/*/apps/frame-studio.* \
             "$DATA"/icons/hicolor/*/mimetypes/application-x-frame-environment.* \
             "$DATA"/icons/hicolor/*/mimetypes/application-x-frame-bundle.*; do
        [ -e "$f" ] && rm -f "$f"
    done
    if [ -f "$DEST/$PROGRAM" ]; then rm -rf "$DEST"; fi
    rmdir "$(dirname "$DEST")" 2>/dev/null || true   # (~/.local/opt, when it was only for Frame Studio)
    # the icon theme's folders made for these icons, if nothing else is in them
    [ -d "$DATA/icons/hicolor" ] && find "$DATA/icons/hicolor" -mindepth 1 -type d -empty -delete 2>/dev/null || true
    refresh_caches
    if [ "$KEEP" = keep ]; then tell "Frame Studio was removed. Your environments are still in Documents/Frame Studio."
    else tell "Frame Studio and everything it made were removed."; fi
    exit 0
fi

# ── Install ──
[ -f "$SRC/$PROGRAM" ] || fail "\"$PROGRAM\" isn't beside this installer: unpack the whole download first."
case "$(uname -m)" in
    x86_64|amd64|i?86|aarch64|arm64) ;;
    *) fail "This computer's processor ($(uname -m)) isn't one Frame Studio is built for." ;;
esac
# Vulkan: Studio draws with it. Not fatal (some systems keep the loader where ldconfig doesn't look), but worth saying.
VULKAN_NOTE=""
if ! { ldconfig -p 2>/dev/null | grep -q 'libvulkan\.so\.1'; } && ! ls /usr/lib*/libvulkan.so.1 /usr/lib/*/libvulkan.so.1 >/dev/null 2>&1; then
    VULKAN_NOTE="

Note: no Vulkan driver was found. Frame Studio needs one (Mesa's vulkan drivers, or your NVIDIA driver)."
fi

UPDATE=0
[ -f "$DEST/$PROGRAM" ] && UPDATE=1
if [ "$UPDATE" = 1 ]; then
    confirm "Update Frame Studio in $DEST?" || exit 0
else
    confirm "Install Frame Studio into $DEST?

It adds Frame Studio to the app menu and opens .fenv and .fbundle files." || exit 0
fi
running && fail "Frame Studio is open. Close it, then run this again."
[ "$SRC" = "$DEST" ] && fail "This is already the installed copy."

# A copy beside the old one first, then one swap: an install cut off halfway leaves the old one working.
PARENT=$(dirname "$DEST")
mkdir -p "$PARENT" || fail "Couldn't make $PARENT."
STAGE="$DEST.new.$$"
rm -rf "$STAGE"
mkdir -p "$STAGE"
trap 'rm -rf "$STAGE"' EXIT INT TERM
say "copying the program"
# everything beside the installer except installer leftovers
for item in "$SRC"/* "$SRC"/.[!.]*; do
    [ -e "$item" ] || continue
    case "$(basename "$item")" in
        *.run|*-setup.sh) continue ;;
    esac
    cp -R "$item" "$STAGE/" || fail "Couldn't copy $(basename "$item") (is the disk full?)."
done
chmod +x "$STAGE/$PROGRAM" "$STAGE/install.sh" 2>/dev/null || true
[ -d "$STAGE/pc/bin" ] && chmod +x "$STAGE"/pc/bin/* "$STAGE"/pc/install.sh 2>/dev/null || true
# an uninstaller in the installed folder
cat > "$STAGE/uninstall.sh" <<'EOF'
#!/bin/sh
# Removes Frame Studio (your environments and settings stay).
exec sh "$(cd "$(dirname "$0")" && pwd)/install.sh" --uninstall --prefix "$(cd "$(dirname "$0")" && pwd)" "$@"
EOF
chmod +x "$STAGE/uninstall.sh"

if [ -d "$DEST" ]; then
    OLD="$DEST.old.$$"
    mv "$DEST" "$OLD" || fail "Couldn't move the old Frame Studio aside."
    if mv "$STAGE" "$DEST"; then rm -rf "$OLD"; else mv "$OLD" "$DEST"; fail "Couldn't put the new Frame Studio in place."; fi
else
    mv "$STAGE" "$DEST" || fail "Couldn't put Frame Studio in $DEST."
fi
trap - EXIT INT TERM

# The command, and the app menu / icons / file types (Studio writes those itself, so they always match it)
mkdir -p "$BIN_DIR"
ln -sf "$DEST/$PROGRAM" "$BIN_DIR/frame-studio"
say "adding it to the app menu"
if ! "$DEST/$PROGRAM" --register-desktop >/dev/null 2>&1; then
    say "(the app menu entry is added when Frame Studio first opens)"
fi
refresh_caches

case ":$PATH:" in *":$BIN_DIR:"*) CMD_NOTE="" ;; *) CMD_NOTE="
(Add $BIN_DIR to your PATH to start it with the frame-studio command.)" ;; esac
if [ "$UPDATE" = 1 ]; then
    tell "Frame Studio is updated.$VULKAN_NOTE"
else
    tell "Frame Studio is installed. Open it from the app menu, or double-click a .fenv file.
To remove it: $DEST/uninstall.sh$CMD_NOTE$VULKAN_NOTE"
fi
