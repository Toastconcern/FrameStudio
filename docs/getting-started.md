# Getting started

From download to standing in your own home on the Steam Frame in about five minutes.

## Requirements

- **Graphics:** a GPU with Vulkan 1.2 (any recent NVIDIA, AMD or Intel driver).
- **Computer:** Windows 10/11, Linux (Wayland or X11), or macOS 11+ on Apple Silicon.
- **Headset:** a Steam Frame with developer mode and SSH on, on the same network ([setup](headset-setup.md)).

## Install

Download the file for your computer from the
[Releases page](https://github.com/Toastconcern/FrameStudio/releases).

**Windows:** run `FrameStudio-windows-x64-setup.exe`. If Windows says "Windows protected your PC", click
**More info > Run anyway** (the app isn't signed).

**Linux:** run `FrameStudio-linux-x64-setup.sh` (double-click it, or `sh FrameStudio-linux-x64-setup.sh`). Studio
appears in your app menu, and `.fenv` files open in it.

**macOS:** open `FrameStudio-macos-arm64.dmg` and drag **Frame Studio** to **Applications**. The first time,
right-click the app and choose **Open** (the app isn't signed).

Studio updates itself from its top bar.

## Your first environment

**1. Install Frame Home on the headset.** Open the **Headset** tab, type the headset's address (for example
`frame` or `steamos@192.168.1.50`) and click **Install**.

**2. Open a home.** **File > Open** (Ctrl+O), or drop a file on the window: a Meta home (`.apk`), a `.fenv`, or a
model (`.glb`, `.gltf`, `.fbx`, `.obj`).

**3. Look around.**

| To | Do |
|---|---|
| Orbit | Middle drag, or Alt + left drag |
| Pan | Shift + middle drag |
| Zoom | Mouse wheel |
| Fly | Hold right mouse, then W A S D (Q, E for down and up) |
| See it from where you'll stand | **View > Player View** (P) |

To change something, click it, then press **G** (move), **R** (rotate), **S** (scale), **H** (hide) or
**X** (delete). **Ctrl+Z** undoes. **F1** lists every shortcut.

**4. Save.** **File > Save** (Ctrl+S) bakes it into one `.fenv` in My Environments.

**5. Send it.** **Headset > Send to Frame**, then put the headset on: you're standing in it. Switch environments
from the **Environments** panel in the Steam menu.

## Where your files are

| | Windows | Linux | macOS |
|---|---|---|---|
| Your environments | `Documents\Frame Studio` | `~/Documents/Frame Studio` | `~/Documents/Frame Studio` |
| Settings and logs | `%APPDATA%\FrameStudio` | `~/.local/share/FrameStudio` | `~/Library/Application Support/FrameStudio` |

## Uninstall

- **Windows:** **Settings > Apps > Frame Studio > Uninstall**.
- **Linux:** run `~/.local/opt/frame-studio/uninstall.sh`.
- **macOS:** drag **Frame Studio** to the Trash.

On Windows and Linux it asks whether to keep your environments, then removes everything else. To remove Frame Home
from the headset too, see [Installing Frame Home](install-frame-home.md#uninstall).

## Next

- [Using Frame Home](using-frame-home.md)
- [Frame Studio guide](studio-guide.md)
- [Troubleshooting](troubleshooting.md)
