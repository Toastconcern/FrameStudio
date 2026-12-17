<p align="center">
  <img src="art/banner.png" alt="Frame Studio | Frame Home: environments for the Steam Frame" width="100%">
</p>

<p align="center">
  Turn Meta Quest homes and 3D models into environments for the Steam Frame.
</p>

<p align="center">
  <a href="https://github.com/Toastconcern/FrameStudio/releases"><img src="https://img.shields.io/github/v/release/Toastconcern/FrameStudio?label=download" alt="Download"></a>
  <a href="https://github.com/Toastconcern/FrameStudio/actions/workflows/build.yml"><img src="https://img.shields.io/github/actions/workflow/status/Toastconcern/FrameStudio/build.yml?branch=main" alt="Build"></a>
  <a href="LICENSE"><img src="https://img.shields.io/github/license/Toastconcern/FrameStudio" alt="License"></a>
  <a href="https://discord.gg/yJDn59ErgK"><img src="https://img.shields.io/badge/chat-Discord-5865F2?logo=discord&logoColor=white" alt="Discord"></a>
</p>

---

The project has two parts:

- **Frame Home** runs on the Steam Frame. It shows your environment in place of SteamVR's own: at boot, behind the
  Steam menu and while games load.
- **Frame Studio** runs on your computer. It opens Meta homes, `.fenv` environments and models, lets you edit them,
  and sends them to the headset.

## Download

Get the newest version from the [Releases page](https://github.com/Toastconcern/FrameStudio/releases).

| For | Download |
|---|---|
| Windows | `FrameStudio-windows-x64-setup.exe` |
| Linux | `FrameStudio-linux-x64-setup.sh` |
| macOS (Apple Silicon) | `FrameStudio-macos-arm64.dmg` |
| Steam Frame, Frame Home only | `FrameHome-setup.sh` |

ARM builds and plain archives (`.zip`, `.tar.gz`) are on the same page. Studio needs a GPU with Vulkan 1.2.

## Quick start

1. Install Frame Studio and open it.
2. Set up the headset once: developer mode and SSH ([how](docs/headset-setup.md)).
3. In Studio, open the **Headset** tab and click **Install**.
4. **File > Open** a Meta home (`.apk`), a `.fenv` or a model.
5. **Headset > Send to Frame**, then put the headset on.

## Frame Home without Studio

On the Steam Frame, in Desktop Mode:

1. Download `FrameHome-setup.sh`.
2. Right-click it, choose **Properties > Permissions**, and tick **Is executable**.
3. Double-click it and choose **Install**.

Then put `.fenv` files in `~/frame-home/envs`, and switch environments from the **Environments** panel in the Steam
menu. Other ways to install: [docs/install-frame-home.md](docs/install-frame-home.md).

## Uninstall

| | How |
|---|---|
| Frame Studio, Windows | **Settings > Apps > Frame Studio > Uninstall** |
| Frame Studio, Linux | Run `~/.local/opt/frame-studio/uninstall.sh` |
| Frame Studio, macOS | Drag **Frame Studio** from Applications to the Trash |
| Frame Home | On the headset, open **Frame Home** in the app menu and choose **Uninstall**, or use Studio's **Headset** tab |

The uninstallers ask whether to keep your environments, then remove everything else.

## Features

- Opens Meta homes (HSL, Clay, glTF), `.fenv` environments, and Blender or Unity models.
- Lets you move, hide and delete objects, shape where you can walk, and add seats, sound and a picture.
- Shows everything with the same renderer the headset uses.
- Sends environments to the headset in one click, or packs several into a `.fbundle`.
- On the headset: walk, teleport and turn, switch environments live, at 120 fps.
- Downloads environments from GitHub repos straight on the headset
  ([how to publish your own](docs/environment-repos.md)).

## Documentation

- [Getting started](docs/getting-started.md)
- [Preparing the Steam Frame](docs/headset-setup.md)
- [Installing Frame Home](docs/install-frame-home.md)
- [Using Frame Home](docs/using-frame-home.md)
- [Frame Studio guide](docs/studio-guide.md)
- [Troubleshooting](docs/troubleshooting.md)
- [All guides](docs/README.md)

## Building from source

You need CMake 3.16+ and Ninja. Every library is included in `third_party/`.

```sh
scripts/build-studio.sh linux-x64        # Linux; or macos-arm64 on a Mac
studio\build_windows.bat x64             # Windows, Visual Studio 2022
```

More detail: [docs/building.md](docs/building.md).

## Community

Get help, report bugs and share environments on [Discord](https://discord.gg/yJDn59ErgK).
What changed in each version: [CHANGELOG.md](CHANGELOG.md).

## License

[AGPL-3.0](LICENSE). Libraries in `third_party/` keep their own licenses.

No Meta content is included. Frame Studio only works with files you already have.
