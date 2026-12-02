#!/usr/bin/env bash
# Build the current commit on the Steam Frame and install it with the bundled installer.
set -euo pipefail

usage() {
    printf 'Usage: %s [--build-only] [SSH_HOST]\n' "${0##*/}"
    printf 'SSH_HOST defaults to frame. --build-only keeps the installer ZIP on the headset.\n'
}

mode=deploy
case "${1:-}" in
    --build-only) mode=build; shift ;;
    -h|--help) usage; exit 0 ;;
    -*) usage >&2; exit 2 ;;
esac
if (( $# > 1 )); then
    usage >&2
    exit 2
fi
host=${1:-frame}
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
revision=$(git -C "$root" rev-parse --verify HEAD)

remote_script=$(cat <<'SH'
set -eu
if [ "$(uname -m)" != aarch64 ]; then
    echo "Frame Home requires an ARM64 build host" >&2
    exit 1
fi

work=$(mktemp -d "$HOME/.frame-home-build.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
trap 'exit 1' HUP INT TERM
tar -xf - -C "$work"
sh "$work/scripts/build-frame-home.sh" --local

case "$1" in
    build)
        artifact=$(mktemp -d "$HOME/.frame-home-artifact.XXXXXX")
        mv "$work/build/frame-home/FrameHome-installer.zip" "$artifact/"
        printf 'Installer: %s/FrameHome-installer.zip\n' "$artifact"
        ;;
    deploy)
        sh "$work/build/frame-home/payload/install.sh"
        ;;
esac
SH
)

printf 'Building Frame Home from %.12s on %s\n' "$revision" "$host"
git -C "$root" archive "$revision" | ssh -T -- "$host" "set -- $mode
$remote_script"
