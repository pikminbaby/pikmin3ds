# Building Pikmin 3DS from source

This folder is the full source of the New 3DS port. No game files are included: the game reads
everything it needs from your own Pikmin disc dump on the SD card at run time.

## What's in here

| Folder | What it is |
|---|---|
| `game/` | The game code: the community Pikmin decompilation with the Open Nectar PC port layer (CC0, see `game/LICENSE.MD`) |
| `ctr_port/` | The 3DS side: GPU renderer, render thread, audio, input, gyro, bottom screen, logs |
| `source/` | Reading the GameCube disc image from the SD card |
| `tools/` | Build helpers, the CIA settings (`tools/cia`), and test programs |
| `HANDOFF.md` | Developer notes: every build (M1, M2, ...) and what changed in it |

## You need

- [devkitPro](https://devkitpro.org/wiki/Getting_Started) with **devkitARM**, **libctru** and **citro3d**
  (`dkp-pacman -S 3ds-dev`)
- For the HOME Menu `.cia` as well: **makerom** and **bannertool**

## Build

```
make            # pikmin3ds.3dsx (Homebrew Launcher)
make cia MAKEROM=/path/to/makerom BANNERTOOL=/path/to/bannertool   # pikmin3ds.cia (HOME Menu)
make clean
```

The build number is `APP_VER_MINOR` in the `Makefile`. The HOME Menu title ID is set in
`tools/cia/pikmin3ds.rsf` (`UniqueId 0xF91B7`); keep it, so updates install over the old version.

## Run

Put `pikmin3ds.3dsx` in `sdmc:/3ds/` (or install the `.cia` with FBI) and your own Pikmin disc dump
in `sdmc:/pikmin/`. The game writes `pikmin_log.txt` and `watchdog.txt` to that folder.

Optional switches go in `sdmc:/pikmin/gfx.txt`, one `name=value` per line (for example
`renderthread=0`, `mapfog=0`, `pelletowned=0`). See `HANDOFF.md` for the full list.
