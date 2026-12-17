# Installing Frame Home

Frame Home runs on the Steam Frame. Pick one way to install it:

| Way | Best for |
|---|---|
| [From Frame Studio](#from-frame-studio) | You use Studio |
| [On the headset](#on-the-headset) | No computer needed |
| [From a computer, without Studio](#from-a-computer-without-studio) | Installing over the network |

## From Frame Studio

1. Set up the headset once: [developer mode, SSH and a key](headset-setup.md).
2. Open the **Headset** tab and type the headset's address (for example `frame` or `steamos@192.168.1.50`).
3. Optional: add environments to copy along.
4. Click **Install**.

## On the headset

In Desktop Mode:

1. Download `FrameHome-setup.sh` from the [Releases page](https://github.com/Toastconcern/FrameStudio/releases).
2. Right-click it, choose **Properties > Permissions**, and tick **Is executable**.
3. Double-click it and choose **Install Frame Home**.

Or in Konsole, as one command:

```sh
curl -fsSL https://raw.githubusercontent.com/Toastconcern/FrameStudio/main/frame/install-frame-home-online.sh | bash
```

Once installed, **Frame Home** in the app menu opens your environments folder, turns Frame Home off or on, and
uninstalls it.

## From a computer, without Studio

Download and unpack `FrameHome-installer.zip`. It needs SSH on the headset ([setup](headset-setup.md)).

- **Windows:** double-click **Install Frame Home.bat**. Drop `.fenv` files on it to copy them too.
- **Linux, macOS:** double-click `install-frame-home.sh`, or run:

  ```sh
  sh install-frame-home.sh --host steamos@192.168.1.50 my-home.fenv
  ```

Both ask for the headset's address the first time and remember it.

## Adding environments

Put `.fenv` files in `~/frame-home/envs` on the headset (Studio's **Send to Frame** does this for you). Switch
between them in the **Environments** panel in the Steam menu.

## Updating

Install again, any way. Your environments and settings stay. Frame Home can also update itself from the
Environments panel.

## Uninstall

| From | Do |
|---|---|
| The headset | Open **Frame Home** in the app menu and choose **Uninstall** |
| Frame Studio | **Headset** tab > **Uninstall** |
| Windows | Double-click **Uninstall Frame Home.bat** |
| Linux, macOS | `sh install-frame-home.sh --uninstall` |
| Konsole on the headset | `sh ~/frame-home/uninstall.sh uninstall` (add `all` to delete environments too) |

It asks whether to keep your environments, then removes everything else Frame Home added and gives SteamVR its own
environment back. Restart SteamVR if the old one still shows.

If you applied the SteamVR dashboard patch, removing it needs sudo. When the uninstaller can't get sudo, its last
message shows the one command to run.

## If something goes wrong

Turn Frame Home off at once, from the app menu (**Frame Home > Turn off**) or in Konsole:

```sh
touch ~/frame-home/layer/off
```

SteamVR's own environment comes back (after SteamVR restarts, at the latest). To turn it on again, delete that file,
press **Turn Frame Home On** in the Environments panel, or install again.

More help: [Troubleshooting](troubleshooting.md).

## What goes where

Everything is in your home folder on the headset. Nothing under `/opt` or `/usr` changes.

| Path | What |
|---|---|
| `~/frame-home/envs/` | Your environments |
| `~/frame-home/settings.json` | Your settings |
| `~/frame-home/logs/` | Logs |
| `~/frame-home/bin/`, `layer/`, `driver/` | The programs, the compositor layer, the SteamVR driver |
| `~/.cache/frame-home/` | Caches (safe to delete) |
