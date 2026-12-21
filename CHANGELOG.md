# mctde-Installer Changelog

## v0.5.2

- A failed install or restore now shows an error pop-up that says what went wrong.
- Downloads that fail or are cut off are retried, and never count as installed.
- A damaged mod or mctde-Link download stops the install instead of finishing quietly.
- Before starting: checks free disk space and that the game and launcher are closed.
- A damaged or incomplete game copy is refused, with its files left as they were.
- A failed launcher download no longer removes the launcher you already had.

## v0.5.1

- Linux: Steam's own Play button for PTDE now opens the native mctde launcher. Before, Play started the game through Proton, which reopened the Windows launcher.
- Linux: if the launcher is missing, Play starts the game as usual; your own launch options are kept.
- Linux: Steam must be closed for the change; if it is running, it applies after you restart Steam.

## v0.5.0

- Windows: bundles DXVK; installs deploy `d3d9_dxvk.dll` and `dxvk.conf`.
- Windows: the game runs on Vulkan by default (toggle it in the launcher's Vulkan tab).
- Linux: unchanged; Proton provides its own DXVK.

## v0.4.0 - OneInstaller

- One installer for Windows and Linux, with one version and one release.
- Windows: download `mctde-Installer-windows.zip` (or the bare `mctde-Installer.exe`). Now built with MSVC on GitHub Actions with the C++ runtime built in, so it runs on a fresh Windows install.
- Linux: download `mctde-Installer-linux.zip` and run `mctde-Installer-x86_64.AppImage`. It's now a portable build that runs on SteamOS, Ubuntu, Debian, Fedora, Mint, Arch, openSUSE and others, not just up-to-date Arch.
- Self-update works on both systems: each installer reads the shared version and downloads the zip for its own OS, checking its SHA-256.
- Installs launcher 0.6.0: the Windows launcher on Windows, and the native Linux launcher on Linux.
- Works in Windows folders with non-English characters in the path.

## Linux v0.3.4 - LinuxLauncher

- The installer also installs the native Linux mctde launcher (`mctde-launcher`) next to the Windows one, checked against its published SHA-256.
- Play (and the Steam shortcut) opens the native launcher. Where Qt 6 isn't available, it starts the game with `mctde-launcher-cli` instead.
- New command: `install-linux-launcher <DATA folder>` installs or updates just the Linux launcher.

## Linux v0.3.3 - LinuxSteamName

- The Steam shortcut is now called "DARK SOULS™: Prepare To Die Edition (mctde)". Copies outside the normal Steam folder add their folder name. Adding a copy again renames its existing shortcut instead of creating a second one.

## Linux v0.3.2 - LinuxSteam

- Add to Steam: after installing, the installer asks whether to add the game to your Steam library. The shortcut launches that copy with mctde through Proton, from Steam, Big Picture or Game Mode.
- If Steam is running, the shortcut is added as soon as Steam fully closes: just restart Steam once. Your other non-Steam shortcuts are left alone, and `shortcuts.vdf` is backed up first.
- New command: `add-to-steam <DATA folder>`. `play <DATA folder>` now waits until the game exits.

## Linux v0.3.1 - LinuxPlay

- Play works for every copy: the installer starts the game through Steam's Proton, in Dark Souls' own Proton prefix, so the DSFix display settings apply. Steam is started for you if it isn't running.
- Proton's output goes to `~/.cache/mctde-installer/proton.log` if anything goes wrong.
- New command: `play <DATA folder>` starts an installed copy.

## Linux v0.3.0 - LinuxNative

- First native Linux release of mctde-Installer, as an AppImage with a native Linux window. The game, mctde-Link and the launcher still run through Proton.
- Finds your Linux Steam (native, Flatpak, Snap), every Steam library, and copies in your home folder, `/mnt`, `/media` and the rest of `/`.
- The DSFix display settings are written into Steam's Proton prefix for Dark Souls, where the game actually reads them.
- The install is byte-identical to a Windows install, and the mod merges correctly on case-sensitive filesystems.
- Backups show progress, and an interrupted backup is never offered for restore.

## v0.2.0 - DisplayConfig

- The installer sets `WindowMode = 1` (windowed) and `Antialiasing = 0` in your `DarkSouls.ini` so DSFix's borderless and resolution override work out of the box.

## v0.1.9 - InstallTags

- Found installs are tagged Steam / Ready / mctde / Unknown and sorted in that order. Ready means a clean game (clean backups included).
- Your Steam install stays green even once mctde is on it.
- Installing onto a modified copy (cracked, pre-patch, or heavily modified) is refused with a warning.

## v0.1.8 - MenuFix

- Fixes the broken menus after unpacking: a stale raw copy of a file could win over the decompressed one and truncate `menu.drb`, leaving only Load Game on the title screen. Re-run the installer to get a clean unpack.

## v0.1.7 - BackupRestore

- Restore from a backup: the installer sees its own backups (including numbered copies) and the new Restore button copies one back over your `DATA` folder. Your current files are only removed after the backup copies in cleanly.

## v0.1.6 - InPlace

- Installs stay in the `DATA` folder: the `DATA-mctde` rename from 0.1.4/0.1.5 is reverted for every install.

## v0.1.5 - SteamData

- Steam installs keep the `DATA` folder name, so Steam's library launch button works again.

## v0.1.4 - RenamedData

- The finished install is renamed to `DATA-mctde`; Play and the shortcuts point at the new folder.

## v0.1.3 - NumberedBackups

- Backups no longer stall on an existing backup folder: a fresh numbered copy ("... (2)", "... (3)") is written instead.

## v0.1.2 - SelfUpdate

- Self-update: the installer checks for a newer version on launch and offers to download and restart itself.
- After a successful install, choose Desktop and/or Start Menu shortcuts.
- Refresh button: re-run the Dark Souls install scan without reopening.

## v0.1.1 - MoreGooey

- Fix: DSFix now actually installs (its files land next to `DARKSOULS.exe` instead of the game root).
- Reworked backups: optional `DATA-Backup-Packed` / `DATA-Backup-Unpacked` right next to your DATA folder. An existing `DSfix.ini` is preserved.
- Live console-style log and a real unpacking progress bar.
- Standalone build: no VC++ redistributable required.

## v0.1.0 - CleanRoom

- First release: auto-detects your Dark Souls installs, unpacks the game, patches `DARKSOULS.exe`, and installs the mctde mod, mctde-Link, and the launcher.
- Vanilla backups before modding, and an existing `dsfix.ini` is never overwritten.
- Clean-room PTDE unpacker with no third-party code.
