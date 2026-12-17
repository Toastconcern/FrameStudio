#!/bin/sh
# Installs Frame Home on a Steam Frame from a Linux or macOS computer, without Frame Studio: the same steps as
# Studio's Frame > Install on Steam Frame. Needs ssh access to the headset (its developer key, or a password).
# Double-click it (or run it with no options) and it asks for what it needs; from a terminal:
#
#   sh install-frame-home.sh [--host HOST] [environment.fenv | bundle.fbundle ...]
#   sh install-frame-home.sh [--host HOST] --uninstall [--keep-environments | --delete-environments]
#
# HOST: the headset's ssh address (asked the first time and remembered; "steamos@frame": an entry named frame in
# ~/.ssh/config, or the headset's name on the network; an IP works too, e.g. steamos@192.168.1.50). Environments
# (.fenv) given are copied into its selector as well; the first .fenv is the one shown. Bundles (.fbundle) are copied
# as they are and the headset's Environments panel unpacks them (they never change the one shown).
# --uninstall removes Frame Home and everything it made from the headset and gives the environment back to SteamVR;
# it asks whether to keep the environments installed on it, unless told.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
PAYLOAD="$HERE/payload"
HOST=""
MODE=install
KEEP=""
ENVS=""
while [ $# -gt 0 ]; do
    case "$1" in
        --host) HOST=$2; shift 2 ;;
        --uninstall) MODE=uninstall; shift ;;
        --keep-environments) KEEP=keep; shift ;;
        --delete-environments) KEEP=all; shift ;;
        -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
        *) ENVS="$ENVS
$1"; shift ;;
    esac
done

# ── Asking and telling: a terminal when there is one, else dialogs (kdialog, zenity, or macOS's osascript) ──
UI=text
if [ ! -t 0 ]; then
    if [ "$(uname -s)" = Darwin ]; then UI=mac
    elif { [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; } && command -v kdialog >/dev/null 2>&1; then UI=kdialog
    elif { [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; } && command -v zenity >/dev/null 2>&1; then UI=zenity; fi
fi
say() { echo "frame-home: $*"; }
tell() {
    case "$UI" in
        kdialog) kdialog --title "Frame Home" --msgbox "$1" 2>/dev/null || true ;;
        zenity) zenity --info --title "Frame Home" --no-wrap --text "$1" 2>/dev/null || true ;;
        mac) osascript -e 'on run a' -e 'display dialog (item 1 of a) with title "Frame Home" buttons {"OK"} default button 1' -e 'end run' "$1" >/dev/null 2>&1 || true ;;
        *) say "$1" ;;
    esac
}
fail() {
    case "$UI" in
        kdialog) kdialog --title "Frame Home" --error "$1" 2>/dev/null || true ;;
        zenity) zenity --error --title "Frame Home" --no-wrap --text "$1" 2>/dev/null || true ;;
        mac) osascript -e 'on run a' -e 'display dialog (item 1 of a) with title "Frame Home" with icon stop buttons {"OK"} default button 1' -e 'end run' "$1" >/dev/null 2>&1 || true ;;
        *) echo "frame-home: $1" >&2 ;;
    esac
    exit 1
}
# ask_text QUESTION DEFAULT -> the answer on stdout (empty: cancelled)
ask_text() {
    case "$UI" in
        kdialog) kdialog --title "Frame Home" --inputbox "$1" "$2" 2>/dev/null || true ;;
        zenity) zenity --entry --title "Frame Home" --text "$1" --entry-text "$2" 2>/dev/null || true ;;
        mac) osascript -e 'on run a' -e 'text returned of (display dialog (item 1 of a) default answer (item 2 of a) with title "Frame Home")' -e 'end run' "$1" "$2" 2>/dev/null || true ;;
        *) printf '%s [%s]: ' "$1" "$2" >&2; read -r a || a=""; printf '%s' "${a:-$2}" ;;
    esac
}
# ask_choice QUESTION YES-LABEL NO-LABEL -> 0 yes, 1 no, 2 cancelled
ask_choice() {
    case "$UI" in
        kdialog) kdialog --title "Frame Home" --yesnocancel "$1" --yes-label "$2" --no-label "$3" 2>/dev/null; r=$?; [ $r -le 1 ] && return $r; return 2 ;;
        zenity) a=$(zenity --question --title "Frame Home" --no-wrap --text "$1" --ok-label "$2" --cancel-label "Cancel" --extra-button "$3" 2>/dev/null); r=$?
                [ "$a" = "$3" ] && return 1; [ $r -eq 0 ] && return 0; return 2 ;;
        mac) a=$(osascript -e 'on run a' -e 'button returned of (display dialog (item 1 of a) with title "Frame Home" buttons {"Cancel", item 3 of a, item 2 of a} default button 3)' -e 'end run' "$1" "$2" "$3" 2>/dev/null) || return 2
             [ "$a" = "$2" ] && return 0; return 1 ;;
        *) printf '%s\n  1) %s\n  2) %s\nChoose 1 or 2 (anything else cancels): ' "$1" "$2" "$3" >&2; read -r a || a=""
           case "$a" in 1) return 0 ;; 2) return 1 ;; *) return 2 ;; esac ;;
    esac
}

# The headset's address: given, else the one remembered (shared with Frame Studio's), else asked.
if [ "$(uname -s)" = Darwin ]; then DATA="$HOME/Library/Application Support/FrameStudio"
else DATA="${XDG_DATA_HOME:-$HOME/.local/share}/FrameStudio"; fi
HOSTFILE="$DATA/frame-host.txt"
if [ -z "$HOST" ]; then
    saved=$(head -1 "$HOSTFILE" 2>/dev/null | tr -d '\r' || true)
    if [ -t 0 ] || [ "$UI" != text ]; then
        HOST=$(ask_text "The Steam Frame's address (developer mode and SSH on; its name or IP, e.g. steamos@192.168.1.50):" "${saved:-frame}")
        [ -n "$HOST" ] || exit 0
    else
        HOST=${saved:-frame}
    fi
fi
# (remembered as typed: Frame Studio reads the same file)
mkdir -p "$DATA" 2>/dev/null && printf '%s\n' "$HOST" > "$HOSTFILE" 2>/dev/null || true
case "$HOST" in *@*) ;; *) HOST="steamos@$HOST" ;; esac

if [ "$MODE" = uninstall ] && [ -z "$KEEP" ]; then
    ask_choice "Remove Frame Home from the headset ($HOST)?

Everything Frame Home put there goes, and SteamVR gets its own environment back.
Keep the environments installed on the headset?" "Keep my environments" "Delete them too"
    case $? in 0) KEEP=keep ;; 1) KEEP=all ;; *) exit 0 ;; esac
fi

# The name a file gets on the headset: lowercase, spaces as dashes, only [a-z0-9._-] (as Studio names them). When
# that drops characters (accents, other scripts) a short hash of the real name is added, so two such names don't
# become the same file, and an all-non-Latin one doesn't become a bare ".fenv".
frame_name() {
    base=$(basename "$1")
    low=$(printf '%s' "$base" | tr 'A-Z ' 'a-z-')
    n=$(printf '%s' "$low" | tr -cd 'a-z0-9._-')
    if [ "$n" != "$low" ] || [ -z "${n%.*}" ]; then
        h=$(printf '%s' "$base" | cksum | cut -d' ' -f1)
        stem=${n%.*}
        n="${stem:-environment}-$h.${n##*.}"
    fi
    printf '%s' "$n"
}
[ "$MODE" = uninstall ] || [ -f "$PAYLOAD/install.sh" ] || fail "The headset files are missing: expected $PAYLOAD/install.sh. Unpack the whole download first."
command -v ssh >/dev/null 2>&1 || fail "No ssh on this computer: install OpenSSH (the openssh-client package)."

say "connecting to $HOST"
ARCH=$(ssh -o ConnectTimeout=8 "$HOST" "mkdir -p frame-home/envs frame-home/.install && uname -m") ||
    fail "Can't reach $HOST over ssh. Is the headset on, in developer mode with SSH turned on, and on this network?"
[ "$ARCH" = aarch64 ] || fail "$HOST is a $ARCH machine, not a Steam Frame."

if [ "$MODE" = install ]; then
    say "copying Frame Home"
    ssh "$HOST" "rm -rf frame-home/.install/frame"
    scp -q -r "$PAYLOAD" "$HOST:frame-home/.install/frame" || fail "Copying to the headset failed (is its disk full?)."
    printf '%s\n' "$ENVS" | while IFS= read -r f; do
        [ -n "$f" ] || continue
        [ -f "$f" ] || { say "no such file: $f"; continue; }
        name=$(frame_name "$f")
        say "copying $(basename "$f") -> $name"
        scp -q "$f" "$HOST:frame-home/envs/$name.part" && ssh "$HOST" "mv -f frame-home/envs/$name.part frame-home/envs/$name" || {
            ssh "$HOST" "rm -f frame-home/envs/$name.part" || true; say "couldn't copy $(basename "$f") (the headset's disk is full, or the connection dropped)"; }
    done
    out=$(ssh "$HOST" "sed -i 's/\r\$//' frame-home/.install/frame/install.sh; sh frame-home/.install/frame/install.sh" 2>&1) ||
        { printf '%s\n' "$out"; fail "The installer on the headset failed: $(printf '%s\n' "$out" | grep 'frame-install:' | tail -1 | sed 's/^frame-install: //')"; }
    printf '%s\n' "$out"
    # the first environment given is the one shown (a bundle's are only known once the headset unpacks it: skipped)
    FIRST=$(printf '%s\n' "$ENVS" | grep -i '\.fenv$' | sed -n '1p' || true)
    if [ -n "$FIRST" ] && [ -f "$FIRST" ]; then
        name=$(frame_name "$FIRST")
        # (only when it got there: a copy that failed leaves the one shown as it was)
        ssh "$HOST" "if [ -f 'frame-home/envs/$name' ]; then printf '%s\n' '$name' > frame-home/current; fi"
    fi
    tell "Frame Home is installed on the headset. It shows in place of SteamVR's environment; switch environments in the Steam menu's Environments panel."
else
    # (never uninstalled with a copy like this one: the installed Frame Home's own script knows what it put there)
    out=$(ssh "$HOST" "if [ -f frame-home/uninstall.sh ]; then sh frame-home/uninstall.sh uninstall $KEEP; elif [ -f frame-home/.install/frame/install.sh ]; then sh frame-home/.install/frame/install.sh uninstall $KEEP; elif [ -x frame-home/bin/frame-home ]; then frame-home/bin/frame-home --uninstall; else echo 'frame-install: Frame Home is not installed on this headset'; fi" 2>&1) ||
        { printf '%s\n' "$out"; fail "Uninstalling failed: $(printf '%s\n' "$out" | grep 'frame-install:' | tail -1 | sed 's/^frame-install: //')"; }
    printf '%s\n' "$out"
    tell "$(printf '%s\n' "$out" | grep 'frame-install:' | tail -1 | sed 's/^frame-install: //')"
fi
say "done"
