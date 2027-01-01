# Soul Edge / Soul Blade

**RECOMPILED BY KILLERS' HEAVEN, 2026**

A recompilation of the PlayStation *Soul Blade* and the Namco System 11 arcade versions of *Soul Edge* (KLRS-013), for Android, Windows and Linux.

**You need your own copy of the game.** No ROMs, disc images or game code are included. The app translates and compiles your own files on your device.

## Downloads

| Platform | Version |
|---|---|
| Android (ARM64, Android 7 or newer) | [v0.2.1-alpha](https://github.com/killersheaven/soul-edge-recomp/releases/tag/v0.2.1-alpha) |
| Windows x64 | [v0.2.0-alpha](https://github.com/killersheaven/soul-edge-recomp/releases/tag/v0.2.0-alpha) |
| Linux x64 (glibc 2.38 or newer, SDL2) | [v0.2.0-alpha](https://github.com/killersheaven/soul-edge-recomp/releases/tag/v0.2.0-alpha) |

v0.2.1-alpha only changes the Android app. These are early versions, and Linux is the least tested.

**Updating on Android:** install the new version over the old one. Don't uninstall first, because that can delete your saves.

## Supported games

| Game | Files |
|---|---|
| Soul Blade, PlayStation, USA | `.bin` or `.img` disc image containing `SLUS_002.40` |
| Soul Edge Ver. II (SO4), arcade | `souledge_v2_so4.exe`, `souledge_v2_so4_prg.bin`, `souledge_banked16m.bin` |
| Soul Edge Ver. I US (SO3), arcade | `souledge_v1_us_so3_ram.bin`, `souledge_v1_us_so3_prg.bin`, `souledge_banked16m.bin` |
| Soul Edge Ver. I Japan (SO1), arcade | `souledge_v1_jp_so1_ram.bin`, `souledge_v1_jp_so1_prg.bin`, `souledge_banked16m.bin` |

Arcade sound also uses `c76.bin`, `so1wave.8k`, and `so1sprog.6d` or `so1sprogc.6d`. Keep all the files for one arcade version in the same folder.

## Adding your games on Android

1. Copy your files to a folder on the device. Folders inside it are searched too.
2. Open the app and go to **Options > Choose Game Folder**.
3. Pick that folder. The app remembers it. **Rescan Game Folder** finds files you add later.

You can also put them in the default folder, `Android/data/com.killersheaven.soulblade.byo/files/`. Your saves stay there whichever folder you choose.

## Features

- Launcher and in-game menu with gamepad, keyboard and touch controls
- 1x to 4x internal resolution, and a choice of screen fit and filter
- PlayStation memory card saves, intro movies and streamed music
- Arcade free play, start credits and test menu, with saved machine settings

To open the menu while playing, press `L3+R3` or `Select+L1+R1`, use Back, or tap the top-right corner.

## Source

The source for the current Android app is here. See [BUILDING.md](BUILDING.md).

## Credits

Recompiled by Killers' Heaven. Uses SDL2, TinyCC, stb_truetype, DejaVu Sans Bold and Courier Prime. Their licenses are in [the third-party notices](tools/THIRD-PARTY-NOTICES-BYO.txt).

*Soul Edge* and *Soul Blade* © 1995, 1996 Namco Ltd. This is an unofficial fan preservation project, not affiliated with or endorsed by the rights holders.
