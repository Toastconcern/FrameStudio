Frame Home for the Steam Frame
==============================

Frame Home shows your environments on the Steam Frame in place of SteamVR's own.


Install on the headset (easiest)
--------------------------------
In Desktop Mode, run FrameHome-setup.sh from the release page, or "sh payload/manage.sh" from this folder.
Choose Install. Run it again to update or uninstall.


Install from a computer (needs SSH on the headset)
--------------------------------------------------
Windows:        double-click "Install Frame Home.bat" (drop .fenv files on it to copy them too)
Linux / macOS:  double-click install-frame-home.sh, or: sh install-frame-home.sh --host steamos@frame my.fenv


Add environments
----------------
Put .fenv files in ~/frame-home/envs on the headset. Switch them in the Steam menu's Environments panel.


Uninstall
---------
On the headset:  open "Frame Home" in the app menu, choose Uninstall
Windows:         double-click "Uninstall Frame Home.bat"
Linux / macOS:   sh install-frame-home.sh --uninstall

It asks whether to keep your environments, then removes everything else.


Turn it off
-----------
On the headset: touch ~/frame-home/layer/off   (delete the file to turn it back on)


More: https://github.com/Toastconcern/FrameStudio/blob/main/docs/install-frame-home.md
