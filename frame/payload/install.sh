#!/bin/sh
# Frame Home installer — runs on the Steam Frame. Frame Studio uploads this folder and runs it over ssh
# (Frame > Install on Steam Frame); it also works by hand:
#   sh install.sh               install or update Frame Home and make it the headset's environment
#   sh install.sh uninstall     remove Frame Home and everything it made, give the environment back to SteamVR, and
#                               keep the environments installed (~/frame-home/envs: a reinstall finds them again)
#   sh install.sh uninstall all   the same, and delete the environments too: nothing of Frame Home is left
#
# Frame Home replaces Aurora, SteamVR's own environment: a Vulkan layer in SteamVR's compositor draws your home where
# Aurora goes (layer/), and frame-home --system renders it; the Environments panel (frame-switcher, started with
# SteamVR) keeps that running. No app, no dock entry; it shows at boot, behind the Steam menu and during game loads.
# Nothing is changed under /opt or /usr. ~/frame-home/layer/off turns it off (Aurora as usual).
set -u
P=$(cd "$(dirname "$0")" && pwd)
H="$HOME/frame-home"
CFG="${XDG_CONFIG_HOME:-$HOME/.config}/openvr/config"
MODE="${1:-install}"
KEEP_ENVS=1
[ "$MODE" = uninstall ] && case "${2:-keep}" in all|delete|--all|--delete-environments) KEEP_ENVS=0 ;; esac
say() { echo "frame-install: $*"; }

# Save the original settings once. With SteamVR stopped, use its config files for registration and restoration.
configure() {
    python3 - "$CFG" "$1" "$H" <<'PYCONFIG'
import json, os, sys
cfg, mode, home = sys.argv[1:4]
def load(path):
    try:
        with open(path) as f: return json.load(f)
    except FileNotFoundError: return {}
    except Exception as e: sys.exit('frame-install: %s does not read (%s): left as it is' % (path, e))
def save(path, value):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path + '.tmp', 'w') as f: json.dump(value, f, indent=3)
    os.replace(path + '.tmp', path)

backup = os.path.join(home, 'steamvr-environment-before.json')
settings = os.path.join(cfg, 'steamvr.vrsettings')
keys = ('enableHomeApp', 'environmentMode', 'globalActionSetPriority')
if mode == 'backup':
    if not os.path.exists(backup):
        # An older installation already took over these settings. Its original values are unavailable.
        previous = {} if os.path.exists(os.path.join(home, 'layer', 'libframe_home_layer.so')) else load(settings).get('steamvr', {})
        save(backup, {key: previous[key] for key in keys if key in previous} if previous else {})
    sys.exit(0)

appconfig = os.path.join(cfg, 'appconfig.json')
autolaunch = os.path.join(cfg, 'vrappconfig', 'framehome.switcher.vrappconfig')
manifests = [os.path.join(home, f'{app}.vrmanifest') for app in ('frame-home', 'frame-switcher', 'frame-environment')]
apps = load(appconfig)
paths = apps.get('manifest_paths', [])
values = load(settings)
steamvr = values.get('steamvr', {})
if mode == 'install':
    if manifests[1] not in paths:
        apps['manifest_paths'] = paths + [manifests[1]]
        save(appconfig, apps)
    if not os.path.exists(os.path.join(home, 'layer', 'steamvr')):
        steamvr.update(enableHomeApp=False, environmentMode=1)
        steamvr.pop('globalActionSetPriority', None)
        values['steamvr'] = steamvr
        save(settings, values)
    save(autolaunch, {'autolaunch': True, 'last_launch_time': '0'})
elif mode == 'purge':
    # What SteamVR keeps about Frame Home's own apps (framehome.switcher, framehome.environment, ...): their per-app
    # settings sections and app configs. (SteamVR stopped, or it writes them back when it next saves.)
    # and its own section, "framehome" (app spots, the dashboard's carried window, layouts)
    changed = False
    for key in [k for k in values if k == 'framehome' or k.startswith('framehome.')]:
        values.pop(key); changed = True
    if changed: save(settings, values)
    folder = os.path.join(cfg, 'vrappconfig')
    if os.path.isdir(folder):
        for name in os.listdir(folder):
            if name.startswith('framehome.'): os.unlink(os.path.join(folder, name))
else:
    keep = [path for path in paths if path not in manifests]
    if paths != keep:
        apps['manifest_paths'] = keep
        save(appconfig, apps)
    if os.path.exists(autolaunch):
        os.unlink(autolaunch)
    if os.path.exists(backup) or os.path.isfile(os.path.join(home, 'layer', 'libframe_home_layer.so')):
        previous = load(backup)
        for key in keys:
            if key in previous: steamvr[key] = previous[key]
            else: steamvr.pop(key, None)
        if steamvr: values['steamvr'] = steamvr
        else: values.pop('steamvr', None)
        if os.path.exists(settings) or values: save(settings, values)
PYCONFIG
}

LAYERJSON="$HOME/.local/share/vulkan/implicit_layer.d/frame_home_layer.json"
if [ "$MODE" = uninstall ]; then
    if [ -d "$H/layer" ]; then : > "$H/layer/off" || exit 1; fi
    SWITCHER="$P/bin/frame-switcher"
    [ -x "$SWITCHER" ] || SWITCHER="$H/bin/frame-switcher"
    if pgrep -x vrserver >/dev/null; then
        [ -x "$SWITCHER" ] || { say "stop SteamVR and run uninstall again"; exit 1; }
        "$SWITCHER" --uninstall
        rc=$?
        [ "$rc" -eq 0 ] || { say "SteamVR cleanup failed ($rc). Stop SteamVR and run uninstall again."; exit 1; }
    else
        configure uninstall || { say "couldn't remove the SteamVR registration"; exit 1; }
    fi
    pkill -x frame-switcher 2>/dev/null || :
    pkill -f "^$H/bin/frame-home --system" 2>/dev/null || :
    rm -f "$LAYERJSON" "$H/frame-home.vrmanifest" "$H/frame-switcher.vrmanifest" "$H/frame-environment.vrmanifest" \
        "$H/version.txt" "$H/bin/frame-home" "$H/bin/frame-switcher" "$H/bin/fenv-tool" \
        "$H/layer/libframe_home_layer.so" "$H/layer/env_ps.spv" "$H/layer/starting" "$H/layer/crashes" || exit 1
    # If a running compositor loaded the layer, leave the off marker until it exits or Frame Home is reinstalled.
    if ! pgrep -x vrcompositor >/dev/null; then rm -f "$H/layer/off" || exit 1; fi
    rm -f "$H/layer/steamvr" "$H/steamvr-environment-before.json" "$H/uninstall.sh" || exit 1
    rm -rf "$H/.install/frame" || exit 1
    [ -d "$H/driver/framehome" ] && /opt/steamvr/bin/vrpathreg.sh removedriver "$H/driver/framehome" >/dev/null 2>&1
    rm -rf "$H/driver" || exit 1
    configure purge || say "couldn't clear Frame Home's SteamVR app settings (left as they are)"

    # The dashboard patch (SteamVR's float-in-world windows on the world anchor): a root boot service and a bind mount,
    # so it needs sudo. Done here when sudo needs no password or there's a terminal to type it in; else the command.
    PATCH_NOTE=""
    KEEP_PATCHER=0
    if [ -f /etc/systemd/system/framehome-dashboard.service ] || grep -q "$H/steamvr-dashboard" /proc/self/mountinfo 2>/dev/null; then
        PATCHER="$H/patch-steamvr-dashboard.py"
        [ -f "$PATCHER" ] || PATCHER="$P/patch-steamvr-dashboard.py"
        if [ -f "$PATCHER" ] && { sudo -n true 2>/dev/null || [ -t 0 ]; } && sudo python3 "$PATCHER" restore; then
            :
        else
            PATCH_NOTE=" The SteamVR dashboard patch needs sudo to remove: on the headset run sudo python3 ~/frame-home/patch-steamvr-dashboard.py restore"
            KEEP_PATCHER=1   # (kept, so that command still works)
        fi
    fi

    # Everything else Frame Home made: settings, logs, caches, thumbnails, downloads, its controls, and the shared
    # pages and socket it talks through.
    rm -rf "$HOME/.cache/frame-home" 2>/dev/null
    rm -f "${XDG_DATA_HOME:-$HOME/.local/share}/applications/frame-home.desktop"
    command -v kbuildsycoca6 >/dev/null 2>&1 && (kbuildsycoca6 >/dev/null 2>&1 &)
    rm -f /dev/shm/framehome-anchor /dev/shm/framehome-sticks "${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/framehome-env.sock" 2>/dev/null
    [ -O /tmp/frame-gpu.lock ] && rm -f /tmp/frame-gpu.lock
    if [ -n "${HOME:-}" ] && [ -d "$H" ] && [ "$H" = "$HOME/frame-home" ]; then
        for item in "$H"/* "$H"/.[!.]* "$H"/..?*; do
            [ -e "$item" ] || [ -L "$item" ] || continue
            case "$(basename "$item")" in
                envs) [ "$KEEP_ENVS" = 1 ] && continue ;;
                patch-steamvr-dashboard.py) [ "$KEEP_PATCHER" = 1 ] && continue ;;
            esac
            rm -rf "$item" || say "couldn't remove $item"
        done
        rmdir "$H" 2>/dev/null || :
    fi
    if [ "$KEEP_ENVS" = 1 ] && [ -d "$H/envs" ]; then
        n=$(ls "$H"/envs/*.fenv 2>/dev/null | wc -l | tr -d ' ')
        say "Frame Home uninstalled; your $n environment(s) stay in ~/frame-home/envs. Restart SteamVR if the old environment is still visible.$PATCH_NOTE"
    else
        say "Frame Home and everything it made are removed. Restart SteamVR if the old environment is still visible.$PATCH_NOTE"
    fi
    exit 0
fi

chmod +x "$P"/bin/* 2>/dev/null        # copied from Windows: no executable bit
[ -x "$P/bin/frame-home" ] || { say "this installer has no Frame Home binaries"; exit 1; }
# Missing libraries (or a build for another machine) show up here, before anything installed is touched, rather than
# as a silent black environment later.
if ! LD_LIBRARY_PATH="$P/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" "$P/bin/frame-home" --version >/dev/null 2>&1; then
    missing=$(ldd "$P/bin/frame-home" 2>/dev/null | grep "not found" | head -3 | tr -s ' \t\n' ' ')
    say "Frame Home can't run on this headset: ${missing:-unknown error} (nothing was changed)"; exit 1
fi
mkdir -p "$H/bin" "$H/envs" || exit 1
configure backup || exit 1
cp -f "$P/install.sh" "$H/uninstall.sh.new" && mv -f "$H/uninstall.sh.new" "$H/uninstall.sh" || exit 1
# New binaries beside the old ones, then renamed over them: a running copy keeps its file until it restarts. All of
# them copied before any is renamed, so a copy that fails (a full disk) leaves the old set whole, never a mix.
for x in frame-home frame-switcher fenv-tool; do
    [ -f "$P/bin/$x" ] || continue
    cp -f "$P/bin/$x" "$H/bin/$x.new" && chmod +x "$H/bin/$x.new" || { rm -f "$H"/bin/*.new; say "couldn't install $x (nothing was changed)"; exit 1; }
done
# The compositor layer and its shader are copied in the same round: new programs never go in beside an old layer
# because the layer's copy failed (Frame Home and the layer share the frames).
if [ -f "$P/layer/libframe_home_layer.so" ]; then
    mkdir -p "$H/layer" || { rm -f "$H"/bin/*.new; say "couldn't install the compositor layer (nothing was changed)"; exit 1; }
    for f in libframe_home_layer.so env_ps.spv; do
        cp -f "$P/layer/$f" "$H/layer/.$f.new" || { rm -f "$H"/bin/*.new "$H"/layer/.*.new; say "couldn't install the compositor layer (nothing was changed)"; exit 1; }
    done
fi
for x in frame-home frame-switcher fenv-tool; do
    [ -f "$H/bin/$x.new" ] || continue
    mv -f "$H/bin/$x.new" "$H/bin/$x" || { say "couldn't install $x"; exit 1; }
done
# Which Frame Home this is ("v0.2.3"): the panel shows it and tells the environments made with another one apart. A
# file of its own, not in the programs: the update check's hash of them stays the same from release to release.
if [ -f "$P/version.txt" ]; then cp -f "$P/version.txt" "$H/version.txt"; else rm -f "$H/version.txt"; fi
# Setup in Desktop Mode's app menu: "Frame Home" (manage.sh: open the environments, turn it off, uninstall)
if [ -f "$P/manage.sh" ]; then
    cp -f "$P/manage.sh" "$H/manage.sh"
    [ -f "$P/frame-home.png" ] && cp -f "$P/frame-home.png" "$H/frame-home.png"
    APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
    mkdir -p "$APPS" && cat > "$APPS/frame-home.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=Frame Home
Comment=Your environments for SteamVR: open them, turn Frame Home off, or uninstall it
Exec=sh "$H/manage.sh"
Icon=$H/frame-home.png
Terminal=false
Categories=Settings;
DESKTOP
    command -v kbuildsycoca6 >/dev/null 2>&1 && (kbuildsycoca6 >/dev/null 2>&1 &)
fi
# The dashboard patch's script (applied by hand with sudo: sudo python3 ~/frame-home/patch-steamvr-dashboard.py)
[ -f "$P/patch-steamvr-dashboard.py" ] && cp -f "$P/patch-steamvr-dashboard.py" "$H/patch-steamvr-dashboard.py"
# The framehome SteamVR driver (world anchor for SteamVR's float-in-world windows), registered for this user only.
if [ -f "$P/driver/framehome/driver.vrdrivermanifest" ]; then
    mkdir -p "$H/driver/framehome/bin/linuxarm64" || exit 1
    cp -f "$P/driver/framehome/driver.vrdrivermanifest" "$H/driver/framehome/" &&
    rm -rf "$H/driver/framehome/resources" && cp -r "$P/driver/framehome/resources" "$H/driver/framehome/" &&
    cp -f "$P/driver/framehome/bin/linuxarm64/driver_framehome.so" "$H/driver/framehome/bin/linuxarm64/.driver_framehome.so.new" &&
    mv -f "$H/driver/framehome/bin/linuxarm64/.driver_framehome.so.new" "$H/driver/framehome/bin/linuxarm64/driver_framehome.so" || { say "couldn't install the SteamVR driver"; exit 1; }
    /opt/steamvr/bin/vrpathreg.sh adddriver "$H/driver/framehome" >/dev/null 2>&1 || say "couldn't register the SteamVR driver"
fi
# The compositor layer and its shader (renamed over the old ones: a running compositor keeps its copy).
layerChanged=0
if [ -f "$P/layer/libframe_home_layer.so" ]; then
    mkdir -p "$H/layer" "$(dirname "$LAYERJSON")"
    cmp -s "$P/layer/libframe_home_layer.so" "$H/layer/libframe_home_layer.so" || layerChanged=1
    cmp -s "$P/layer/env_ps.spv" "$H/layer/env_ps.spv" || layerChanged=1
    # (the library and its shader go together: both copied above, then both renamed)
    for f in libframe_home_layer.so env_ps.spv; do mv -f "$H/layer/.$f.new" "$H/layer/$f" || { say "couldn't install the compositor layer"; exit 1; }; done
    rm -f "$H/layer/off" "$H/layer/starting" "$H/layer/crashes"
    [ -f "$LAYERJSON" ] || layerChanged=1
    cat > "$LAYERJSON" <<JSON
{
  "file_format_version": "1.2.0",
  "layer": {
    "name": "VK_LAYER_FRAMEHOME_compositor",
    "type": "GLOBAL",
    "library_path": "$H/layer/libframe_home_layer.so",
    "api_version": "1.4.309",
    "implementation_version": "1",
    "description": "Frame Home: replaces the SteamVR compositor environment (active only in vrcompositor)",
    "functions": { "vkNegotiateLoaderLayerInterfaceVersion": "frameHome_NegotiateLoaderLayerInterfaceVersion" },
    "disable_environment": { "FRAME_HOME_LAYER_DISABLE": "1" }
  }
}
JSON
fi
# Libraries the binaries need that the headset may not have (none today; kept for future builds).
# (each copied beside and renamed over: writing into a library a running process has mapped would crash it)
if [ -d "$P/lib" ]; then
    mkdir -p "$H/lib"
    for f in "$P"/lib/*; do
        [ -f "$f" ] || continue
        n=$(basename "$f")
        cp -f "$f" "$H/lib/.$n.new" && mv -f "$H/lib/.$n.new" "$H/lib/$n" || { say "couldn't install $n"; exit 1; }
    done
fi
# Environments that came with this install.
for f in "$P"/envs/*.fenv; do [ -f "$f" ] && mv -f "$f" "$H/envs/"; done

# The Environments panel starts with SteamVR and keeps frame-home --system running. Restarted here so the new
# binaries take over now; the compositor too when the layer changed (SteamVR brings it straight back).
if pgrep -x vrserver >/dev/null; then
    pkill -x frame-switcher 2>/dev/null; pkill -f "^$H/bin/frame-home --system" 2>/dev/null
    for i in $(seq 1 20); do pgrep -x frame-switcher >/dev/null || break; sleep 0.5; done   # gone before relaunching
    "$P/bin/frame-switcher" --install; rs=$?
    [ $rs -eq 0 ] || { say "SteamVR refused the Environments panel ($rs)"; exit 1; }
    sleep 3
    if ! pgrep -x frame-switcher >/dev/null; then   # SteamVR still counted the old one as running: start it ourselves
        (cd "$H/bin" && STEAMVR_APPKEY=framehome.switcher setsid nohup ./frame-switcher >/dev/null 2>&1 </dev/null &)
    fi
    if [ $layerChanged -eq 1 ]; then pkill -x vrcompositor 2>/dev/null; fi
    say "Frame Home installed"
else
    "$P/bin/frame-switcher" --install >/dev/null 2>&1   # writes its manifest (SteamVR isn't there to register it)
    configure install || { say "couldn't register with SteamVR"; exit 1; }
    say "Frame Home installed. SteamVR will load the Environments panel when it starts."
fi
# First environment: the newest one installed, unless one is already chosen.
if [ ! -e "$H/current" ]; then
    first=$(ls -t "$H"/envs/*.fenv 2>/dev/null | head -1)
    [ -n "$first" ] && basename "$first" > "$H/current"
fi
# Thumbnails for the switcher, in the background at low priority.
(nohup "$H/bin/frame-switcher" --thumbs >/dev/null 2>&1 &)
exit 0
