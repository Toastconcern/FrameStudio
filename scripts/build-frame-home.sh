#!/bin/sh
# Build the Steam Frame payload and its standalone installer on an ARM64 glibc 2.39 runner.
#   scripts/build-frame-home.sh [--local|--ci] [--debug]
# Release (the default): optimised, no tests. --debug: the debug version, built by hand: debug info, assertions on,
# lightly optimised (-Og, so it still keeps up in the headset), and the tests (tests_loco) built and run first; it
# goes to build/frame-home-debug, never into a release.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
MODE=${FRAME_HOME_BUILD_MODE:-local}
DEBUG=0
for arg in "$@"; do
    case "$arg" in
        --debug) DEBUG=1 ;;
        *) MODE=$arg ;;
    esac
done
if [ "$DEBUG" = 1 ]; then
    OUT=${FRAME_HOME_OUTPUT_DIR:-"$ROOT/build/frame-home-debug"}
else
    OUT=${FRAME_HOME_OUTPUT_DIR:-"$ROOT/build/frame-home"}
fi
PAYLOAD="$OUT/payload"
case "$MODE" in
    ci|--ci)
        MODE=ci
        BUILD=${FRAME_HOME_BUILD_DIR:-"$ROOT/build/frame-home-cmake-ci"}
        CC=${CC:-gcc-13}
        CXX=${CXX:-g++-13}
        ;;
    local|--local)
        MODE=local
        BUILD=${FRAME_HOME_BUILD_DIR:-"$ROOT/build/frame-home-cmake-local"}
        CC=${CC:-gcc}
        CXX=${CXX:-g++}
        ;;
    *) echo "Usage: $0 [--local|--ci] [--debug]" >&2; exit 2 ;;
esac
if [ "$DEBUG" = 1 ]; then
    BUILD="$BUILD-debug"
    BUILD_FLAGS="-DCMAKE_BUILD_TYPE=Debug -DFRAME_TESTS=ON -DCMAKE_C_FLAGS_DEBUG=-g\ -Og -DCMAKE_CXX_FLAGS_DEBUG=-g\ -Og"
else
    BUILD_FLAGS="-DCMAKE_BUILD_TYPE=Release -DFRAME_TESTS=OFF"
fi
export CC CXX
# On the headset itself (--local): the build never competes with VR. The lowest CPU priority, idle I/O, and two jobs at
# a time (each compiler takes ~0.8 GB: eight at once beside a game filled the memory and stuttered the headset).
JOBS=$(nproc 2>/dev/null || echo 4)
if [ "$MODE" = local ]; then
    renice -n 19 -p $$ >/dev/null 2>&1 || :
    ionice -c 3 -p $$ >/dev/null 2>&1 || :
    JOBS=${FRAME_HOME_BUILD_JOBS:-2}
fi

[ "$(uname -m)" = aarch64 ] || { echo "Frame Home requires an ARM64 runner" >&2; exit 1; }
if [ "$MODE" = ci ] && [ "$(getconf GNU_LIBC_VERSION)" != "glibc 2.39" ]; then
    echo "Release builds require glibc 2.39 (found: $(getconf GNU_LIBC_VERSION))" >&2
    exit 1
fi
for tool in cmake ninja "$CC" "$CXX" glslc readelf zip python3; do
    command -v "$tool" >/dev/null 2>&1 || { echo "Missing build tool: $tool" >&2; exit 1; }
done
if [ "$MODE" = ci ]; then
    command -v ccache >/dev/null 2>&1 || { echo "Release builds require ccache" >&2; exit 1; }
    "$CXX" --version | grep -q '13\.' || { echo "Release builds require GCC 13" >&2; exit 1; }
fi

if [ "$MODE" = local ]; then
    eval cmake -S '"$ROOT"' -B '"$BUILD"' -G Ninja $BUILD_FLAGS -DFRAME_HOME_PC=OFF \
        "-DOPENVR_LIB_DIR=${OPENVR_LIB_DIR:-/opt/steamvr/bin/linuxarm64}"
else
    eval cmake -S '"$ROOT"' -B '"$BUILD"' -G Ninja $BUILD_FLAGS -DFRAME_HOME_PC=ON \
        -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
fi
cmake --build "$BUILD" --target frame-home frame-switcher fenv-tool --parallel "$JOBS"
if [ "$DEBUG" = 1 ]; then
    cmake --build "$BUILD" --target frame-tests --parallel "$JOBS"
    ctest --test-dir "$BUILD" --output-on-failure
fi

rm -rf "$PAYLOAD" "$OUT/FrameHome-installer-stage" "$OUT/FrameHome-installer.zip"
mkdir -p "$PAYLOAD/bin" "$PAYLOAD/layer"
cp "$BUILD/frame-home" "$BUILD/frame-switcher" "$BUILD/fenv-tool" "$PAYLOAD/bin/"
compile_layer() {
    if [ "$MODE" = ci ]; then ccache "$CXX" "$@"; else "$CXX" "$@"; fi
}
glslc -mfmt=num "$ROOT/layer/env_background.vert" -o "$BUILD/env_background_spv.inc"
compile_layer -O2 -shared -fPIC -std=c++17 -fvisibility=hidden \
    -I"$ROOT/third_party/vulkan-headers/include" -I"$ROOT/src" -I"$BUILD" \
    "$ROOT/layer/frame_home_layer.cpp" -o "$PAYLOAD/layer/libframe_home_layer.so" -lpthread
glslc "$ROOT/layer/env_ps.frag" -o "$PAYLOAD/layer/env_ps.spv"
# The framehome SteamVR driver: the world anchor SteamVR's float-in-world windows hang from (anchor_driver/).
mkdir -p "$PAYLOAD/driver/framehome/bin/linuxarm64"
cp "$ROOT/anchor_driver/framehome/driver.vrdrivermanifest" "$PAYLOAD/driver/framehome/"
cp -r "$ROOT/anchor_driver/framehome/resources" "$PAYLOAD/driver/framehome/"
compile_layer -O2 -shared -fPIC -std=c++17 -fvisibility=hidden -I"$ROOT/third_party/openvr" -I"$ROOT/src" \
    "$ROOT/anchor_driver/driver_framehome.cpp" -o "$PAYLOAD/driver/framehome/bin/linuxarm64/driver_framehome.so" -lpthread -lrt
cp "$ROOT/frame/payload/install.sh" "$PAYLOAD/install.sh"
# The SteamVR dashboard patch for those windows (sudo, by hand); beside Frame Home so its uninstaller can undo it.
cp "$ROOT/anchor_driver/patch_dashboard.py" "$PAYLOAD/patch-steamvr-dashboard.py"
# Setup on the headset itself (Desktop Mode: install, update, uninstall in dialogs) and its app menu icon
cp "$ROOT/frame/payload/manage.sh" "$PAYLOAD/manage.sh"
cp "$ROOT/art/icon/frame-studio-256.png" "$PAYLOAD/frame-home.png"
# Its version, as the release is named ($FRAME_VERSION; else as cmake/frame_version.cmake works it out)
VERSION_NAME=${FRAME_VERSION:-$(cmake -P "$ROOT/cmake/frame_version.cmake" 2>&1 | sed -n 's/^-- Version: //p')}
printf '%s\n' "${VERSION_NAME:-v$(cat "$ROOT/VERSION")}" > "$PAYLOAD/version.txt"
chmod +x "$PAYLOAD/install.sh" "$PAYLOAD/manage.sh" "$PAYLOAD/bin/"*

for binary in "$PAYLOAD/bin/"* "$PAYLOAD/layer/libframe_home_layer.so" "$PAYLOAD/driver/framehome/bin/linuxarm64/driver_framehome.so"; do
    readelf -h "$binary" | grep -q 'Machine:.*AArch64' || {
        echo "Not an AArch64 ELF: $binary" >&2; exit 1;
    }
    highest=$(readelf --version-info "$binary" | grep -oE 'GLIBC_[0-9]+(\.[0-9]+)+' | sort -Vu | tail -n 1 || true)
    if [ "$MODE" = ci ] && [ -n "$highest" ] && [ "$(printf '%s\n' "$highest" GLIBC_2.39 | sort -V | tail -n 1)" != GLIBC_2.39 ]; then
        echo "$binary requires $highest, newer than the glibc 2.39 baseline" >&2
        exit 1
    fi
    # Release builds load only what every SteamOS has (OpenVR and Vulkan are found at run time, libdeflate is linked in).
    if [ "$MODE" = ci ]; then
        extra=$(readelf -d "$binary" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' |
            grep -vxE 'libc\.so\.6|libm\.so\.6|libdl\.so\.2|libpthread\.so\.0|libstdc\+\+\.so\.6|libgcc_s\.so\.1|ld-linux-aarch64\.so\.1' || true)
        if [ -n "$extra" ]; then
            echo "$binary needs libraries a headset may not have: $(echo $extra)" >&2
            exit 1
        fi
    fi
done

{
    printf 'mode=%s\n' "$MODE"
    printf 'architecture=%s\n' "$(uname -m)"
    printf 'libc=%s\n' "$(getconf GNU_LIBC_VERSION)"
    printf 'c_compiler=%s\n' "$("$CC" --version | head -n 1)"
    printf 'cxx_compiler=%s\n' "$("$CXX" --version | head -n 1)"
    printf 'cmake=%s\n' "$(cmake --version | head -n 1)"
    printf 'ninja=%s\n' "$(ninja --version)"
    printf 'glslc=%s\n' "$(glslc --version | head -n 1)"
} > "$OUT/build-info.txt"
for binary in "$PAYLOAD/bin/"* "$PAYLOAD/layer/libframe_home_layer.so"; do
    printf '\n[%s]\n' "${binary#"$PAYLOAD/"}" >> "$OUT/build-info.txt"
    readelf -d "$binary" | grep -E 'NEEDED|RPATH|RUNPATH' >> "$OUT/build-info.txt" || true
    readelf --version-info "$binary" | grep -oE '(GLIBC|GLIBCXX|CXXABI)_[0-9]+(\.[0-9]+)+' | sort -Vu | tr '\n' ' ' >> "$OUT/build-info.txt" || true
    printf '\n' >> "$OUT/build-info.txt"
done
cp "$OUT/build-info.txt" "$PAYLOAD/build-info.txt"

STAGE="$OUT/FrameHome-installer-stage/FrameHome-installer"
mkdir -p "$STAGE"
cp -R "$PAYLOAD" "$STAGE/payload"
cp "$ROOT/LICENSE" "$STAGE/LICENSE.txt"
cp "$ROOT/frame/install-frame-home.sh" "$ROOT/frame/install-frame-home.ps1" \
    "$ROOT/frame/Install Frame Home.bat" "$ROOT/frame/Uninstall Frame Home.bat" "$ROOT/frame/README-frame-home.txt" "$STAGE/"
chmod +x "$STAGE/install-frame-home.sh"
(cd "$OUT/FrameHome-installer-stage" && zip -qr "$OUT/FrameHome-installer.zip" FrameHome-installer)
python3 - "$OUT/FrameHome-installer.zip" <<'PY'
import sys
import zipfile

required = {
    "FrameHome-installer/payload/install.sh",
    "FrameHome-installer/payload/build-info.txt",
    "FrameHome-installer/payload/version.txt",
    "FrameHome-installer/payload/bin/frame-home",
    "FrameHome-installer/payload/bin/frame-switcher",
    "FrameHome-installer/payload/bin/fenv-tool",
    "FrameHome-installer/payload/layer/libframe_home_layer.so",
    "FrameHome-installer/payload/layer/env_ps.spv",
    "FrameHome-installer/payload/driver/framehome/driver.vrdrivermanifest",
    "FrameHome-installer/payload/driver/framehome/resources/rendermodels/framehome_anchor/framehome_anchor.obj",
    "FrameHome-installer/payload/driver/framehome/bin/linuxarm64/driver_framehome.so",
}
allowed_files = {
    "FrameHome-installer/LICENSE.txt",
    "FrameHome-installer/Install Frame Home.bat",
    "FrameHome-installer/Uninstall Frame Home.bat",
    "FrameHome-installer/payload/patch-steamvr-dashboard.py",
    "FrameHome-installer/payload/manage.sh",
    "FrameHome-installer/payload/frame-home.png",
    "FrameHome-installer/install-frame-home.ps1",
    "FrameHome-installer/install-frame-home.sh",
    "FrameHome-installer/README-frame-home.txt",
}
with zipfile.ZipFile(sys.argv[1]) as archive:
    names = {
        info.filename.rstrip("/")
        for info in archive.infolist()
        if not info.is_dir()
    }
    missing = required - names
    unexpected = names - required - allowed_files
    if missing or unexpected:
        raise SystemExit(f"Invalid Frame Home installer: missing={sorted(missing)}, unexpected={sorted(unexpected)}")
PY
# FrameHome-setup.sh: the one file to run on the headset (Desktop Mode): setup-stub.sh, then the payload as .tar.gz
tar -czf "$OUT/FrameHome-payload.tar.gz" -C "$OUT/FrameHome-installer-stage/FrameHome-installer" payload
cat "$ROOT/frame/setup-stub.sh" "$OUT/FrameHome-payload.tar.gz" > "$OUT/FrameHome-setup.sh"
chmod +x "$OUT/FrameHome-setup.sh"
rm -f "$OUT/FrameHome-payload.tar.gz"
echo "Built $OUT/payload (including build-info.txt), $OUT/FrameHome-installer.zip, $OUT/FrameHome-setup.sh"
