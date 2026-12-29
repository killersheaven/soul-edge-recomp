# Soul Edge / Soul Blade — v0.1.0-alpha (BYO Pre-release)

Static recompilation of *Soul Edge* / *Soul Blade* (© 1995, 1996 Namco Ltd.).
**RECOMPILED BY KILLERS' HEAVEN, 2026**

> **Bring Your Own Game Files:** No ROMs, disc images, or copyrighted game data are included in this release. All executable code is lifted and compiled on-device/locally from your own legally owned copy using TinyCC (`libtcc`).

## Downloads
- `Soul-Edge-v0.1.0-alpha-android-arm64.apk` — Android arm64-v8a BYO app (16 KiB page-aligned, v2+v3 signed)
- `Soul-Edge-v0.1.0-alpha-windows-x64.zip` — Windows x64 BYO build (`soulblade_byo.exe`, `libtcc.dll`, `THIRD-PARTY-NOTICES.txt`)
- `SHA256SUMS.txt` — SHA-256 checksums for verification

## What's Included
- **PlayStation Soul Blade:** Runs `SLUS_002.40` (USA / USA Rev 1) with intro FMV playback, XA streaming audio, SPU sound effects, memory card saves, and original frame pacing (`ORIGINAL (30/60)` or `UNCAPPED`). Smooth 60 FPS frame interpolation has been removed for Soul Edge / Soul Blade.
- **Namco System 11 Arcade Support:** Supports Soul Edge Ver. II (SO4 Asia / SO3 US) and Ver. I (SO3 US / SO1 Japan) with C352/M37710 audio ROM support, Free Play, Start Credits, Boot to Test Menu, and persistent EEPROM NVRAM.
- **Killers' Heaven Launcher & Live In-Game Menu:** Matches *The Grid* menu style with crisp DejaVu Sans Bold rendering, display scaling (1x–4x), linear/nearest filtering, aspect ratios (4:3 / 16:9 / Stretch), audio mixer, and rebindable gamepad/keyboard controls.
- **In-Game Menu Shortcut & Return to Launcher:** Press `L3+R3`, `SELECT+L1+R1`, `Guide`/`Menu`, `F1`/`Esc`, Android `Back`, or tap the top-right corner during gameplay (including during FMVs) to open the live menu. Includes `CONTROLS` and `RETURN TO LAUNCHER` (returns directly to the launcher without replaying the splash screen).

## Required Game Files
Place your own files in the app's external storage folder (Android: `/sdcard/Android/data/com.killersheaven.soulblade.byo/files/`):
- **PS1:** `.bin`/`.img` disc image containing `SLUS_002.40`
- **Arcade SO4:** `souledge_v2_so4.exe`, `_prg.bin`, `banked16m.bin`
- **Arcade SO3 / SO1:** `_ram.bin`, `_prg.bin`, `banked16m.bin`
- **Optional Arcade Audio ROMs:** `c76.bin`, `so1wave.8k`, `so1sprog(c).6d`

## Disclaimer
Unofficial fan preservation project. Not affiliated with or endorsed by Namco Ltd.
