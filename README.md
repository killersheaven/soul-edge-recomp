# Soul Edge / Soul Blade Recompiled

Native Android, Windows and Linux port of Namco's 1996 PlayStation fighter *Soul Blade* and its System 11 arcade original, *Soul Edge*.

Recompiled by Killers' Heaven, 2026. Project KLRS-013.

Game files are not included. The program builds the game on your device from your own disc image or arcade ROMs.

## Download

Get the latest build for each platform from [Releases](https://github.com/killersheaven/soul-edge-recomp/releases).

- Android 7 or newer, ARM64
- Windows, x64
- Linux, x64, with SDL2 and glibc 2.38 or newer

All builds are alpha releases. Linux has had the least testing.

To update on Android, install the new APK over the old one. Uninstalling first can delete your saves.

## Supported versions

| Version | Required files |
|---|---|
| Soul Blade (PlayStation, USA) | `.bin` or `.img` disc image, SLUS-00240 |
| Soul Edge Ver. II (SO4) | `souledge_v2_so4.exe`<br>`souledge_v2_so4_prg.bin`<br>`souledge_banked16m.bin` |
| Soul Edge Ver. I, US (SO3) | `souledge_v1_us_so3_ram.bin`<br>`souledge_v1_us_so3_prg.bin`<br>`souledge_banked16m.bin` |
| Soul Edge Ver. I, Japan (SO1) | `souledge_v1_jp_so1_ram.bin`<br>`souledge_v1_jp_so1_prg.bin`<br>`souledge_banked16m.bin` |

Arcade sound also needs `c76.bin`, `so1wave.8k`, and either `so1sprog.6d` or `so1sprogc.6d`. Keep each arcade set in its own folder.

## Android setup

1. Copy your game files to the device.
2. In the app, open Options and select Choose Game Folder.
3. Pick the folder. Subfolders are searched as well.

If you add files later, use Rescan Game Folder.

## Features

- Internal resolution from 1x to 4x
- 4:3, 16:9 and full-screen display
- Gamepad, keyboard and touch controls, with button remapping
- PlayStation memory card saves
- Arcade free play, credit settings and operator test menu

Press L3+R3 or Select+L1+R1 during play to open the menu.

## Building

The Android source is in this repository. See [BUILDING.md](BUILDING.md).

## Legal

*Soul Edge* and *Soul Blade* © 1995, 1996 Namco Ltd. This is an unofficial, non-commercial project and is not affiliated with or endorsed by Namco or Bandai Namco.

SDL2, TinyCC, stb_truetype, DejaVu Sans Bold and Courier Prime are used under their own licenses. See [third-party notices](tools/THIRD-PARTY-NOTICES-BYO.txt).
