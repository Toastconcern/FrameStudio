#!/bin/sh
# Frame Home setup on the Steam Frame: install, update or uninstall it with a few clicks (Desktop Mode), no terminal.
# Two ways in:
#   - from the download (FrameHome-setup.sh, or this folder): installs Frame Home, or updates / uninstalls the one
#     installed;
#   - from the app menu's "Frame Home" entry (the installed copy, ~/frame-home/manage.sh): uninstall, turn Frame Home
#     off or on, open the environments folder.
# Dialogs through kdialog (KDE, Desktop Mode) or zenity; in a terminal it asks there. Everything it does is install.sh's:
# "sh install.sh", "sh install.sh uninstall keep|all".
set -u
P=$(cd "$(dirname "$0")" && pwd)
H="$HOME/frame-home"
ICON="$P/frame-home.png"
[ -f "$ICON" ] || ICON="$H/frame-home.png"
say() { echo "frame-home: $*"; }

UI=text
if [ ! -t 0 ] && { [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; }; then
    if command -v kdialog >/dev/null 2>&1; then UI=kdialog
    elif command -v zenity >/dev/null 2>&1; then UI=zenity; fi
fi
tell() {
    case "$UI" in
        kdialog) kdialog --title "Frame Home" --icon "$ICON" --msgbox "$1" 2>/dev/null || true ;;
        zenity) zenity --info --title "Frame Home" --no-wrap --text "$1" 2>/dev/null || true ;;
        *) say "$1" ;;
    esac
}
fail() {
    case "$UI" in
        kdialog) kdialog --title "Frame Home" --icon "$ICON" --error "$1" 2>/dev/null || true ;;
        zenity) zenity --error --title "Frame Home" --no-wrap --text "$1" 2>/dev/null || true ;;
        *) echo "frame-home: $1" >&2 ;;
    esac
    exit 1
}
# choose QUESTION TAG LABEL [TAG LABEL ...] -> the tag picked on stdout (empty: cancelled)
choose() {
    q=$1; shift
    case "$UI" in
        kdialog) kdialog --title "Frame Home" --icon "$ICON" --menu "$q" "$@" 2>/dev/null || true ;;
        zenity) zenity --list --title "Frame Home" --text "$q" --column tag --column " " --hide-column 1 --hide-header \
                    --width 460 --height 300 "$@" 2>/dev/null || true ;;
        *) printf '%s\n' "$q" >&2; n=0; tags=""
           while [ $# -ge 2 ]; do n=$((n + 1)); printf '  %d) %s\n' "$n" "$2" >&2; tags="$tags $1"; shift 2; done
           printf 'Choose a number (anything else cancels): ' >&2; read -r a || a=""
           i=0; for t in $tags; do i=$((i + 1)); [ "$a" = "$i" ] && printf '%s' "$t"; done ;;
    esac
}
# Runs install.sh with its arguments, the messages in a terminal or, from a dialog, its last line as the answer.
run_installer() {
    script=$1; shift
    if [ "$UI" = text ]; then
        sh "$script" "$@"; rc=$?
        return $rc
    fi
    log=$(mktemp "${TMPDIR:-/tmp}/frame-home-setup.XXXXXX")
    # (a passive note while it works: installing takes a few seconds, uninstalling may restart SteamVR's panel)
    [ "$UI" = kdialog ] && kdialog --title "Frame Home" --passivepopup "Working… this takes a few seconds." 5 2>/dev/null &
    sh "$script" "$@" > "$log" 2>&1; rc=$?
    RESULT=$(grep 'frame-install:' "$log" | tail -1 | sed 's/^frame-install: //')
    [ -n "$RESULT" ] || RESULT=$(tail -1 "$log")
    rm -f "$log"
    return $rc
}

[ "$(uname -m)" = aarch64 ] || fail "Frame Home runs on the Steam Frame. Copy this file to the headset and run it there (Desktop Mode), or install it from Frame Studio's Headset tab."

INSTALLED=0
[ -f "$H/uninstall.sh" ] && INSTALLED=1
INSTALLED_VERSION=$(cat "$H/version.txt" 2>/dev/null || true)
HAS_PAYLOAD=0
[ "$P" != "$H" ] && [ -f "$P/install.sh" ] && [ -f "$P/bin/frame-home" ] && HAS_PAYLOAD=1
THIS_VERSION=$(cat "$P/version.txt" 2>/dev/null || true)

uninstall() {
    n=$(ls "$H"/envs/*.fenv 2>/dev/null | wc -l | tr -d ' ')
    pick=$(choose "Uninstall Frame Home?

Everything Frame Home put on the headset goes, and SteamVR gets its own environment back.
You have $n environment(s) installed." keep "Uninstall, and keep my environments (a reinstall finds them again)" all "Uninstall, and delete my environments too")
    [ -n "$pick" ] || exit 0
    script="$H/uninstall.sh"
    [ -f "$script" ] || script="$P/install.sh"
    if run_installer "$script" uninstall "$pick"; then tell "${RESULT:-Frame Home is uninstalled.}"
    else fail "Uninstalling didn't finish: ${RESULT:-see the messages above}"; fi
    exit 0
}
install() {
    if run_installer "$P/install.sh"; then
        tell "${RESULT:-Frame Home is installed.}

It shows in place of SteamVR's environment. Switch environments in the Steam menu's Environments panel; to update or uninstall later, open Frame Home from the app menu."
    else
        fail "Frame Home was not installed: ${RESULT:-see the messages above}"
    fi
    exit 0
}

if [ "$HAS_PAYLOAD" = 1 ]; then
    if [ "$INSTALLED" = 0 ]; then
        pick=$(choose "Install Frame Home ${THIS_VERSION} on this Steam Frame?

It replaces SteamVR's own environment with your homes. Nothing outside your home folder is changed." install "Install Frame Home")
        [ "$pick" = install ] && install
        exit 0
    fi
    label="Update to ${THIS_VERSION:-this version}"
    [ -n "$INSTALLED_VERSION" ] && [ "$INSTALLED_VERSION" = "$THIS_VERSION" ] && label="Reinstall ${THIS_VERSION}"
    pick=$(choose "Frame Home ${INSTALLED_VERSION} is installed." install "$label (your environments and settings stay)" uninstall "Uninstall Frame Home")
    case "$pick" in install) install ;; uninstall) uninstall ;; *) exit 0 ;; esac
fi

# The installed copy (app menu)
[ "$INSTALLED" = 1 ] || fail "Frame Home isn't installed. Run FrameHome-setup.sh from the download to install it."
if [ -f "$H/layer/off" ]; then toggle="Turn Frame Home back on (after SteamVR restarts)"; else toggle="Turn Frame Home off for now (SteamVR's environment after it restarts)"; fi
pick=$(choose "Frame Home ${INSTALLED_VERSION} is installed." envs "Open my environments folder" toggle "$toggle" uninstall "Uninstall Frame Home")
case "$pick" in
    envs) mkdir -p "$H/envs"; xdg-open "$H/envs" >/dev/null 2>&1 & ;;
    toggle) if [ -f "$H/layer/off" ]; then rm -f "$H/layer/off"; tell "Frame Home is on again. Restart SteamVR (or the headset) to see it."
            else mkdir -p "$H/layer" && : > "$H/layer/off"; tell "Frame Home is off. Restart SteamVR (or the headset) to see SteamVR's environment."; fi ;;
    uninstall) uninstall ;;
esac
exit 0
