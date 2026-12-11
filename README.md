# Dethrace-X

Carmageddon (1997) for the original Xbox, built from [dethrace](https://github.com/dethrace-labs/dethrace), the
open-source rebuild of the game, with the RXDK.

- Drawn by the Xbox's GPU: a locked 60 fps at 720p, 480p or 480i
- Widescreen 1280x720 menus and HUD when the game data has them (Carmageddon Special Edition + Meld Pack)
- Analog steering and throttle, with every control rebindable
- On-screen keyboard for driver names and saved games
- Fits a stock 64 MB Xbox

Tested with **Carmageddon Special Edition v1.4 + Meld Pack v1.3.5** and the Carmageddon demo.

Title ID: `0x54520024`

## Game files (you must provide these)

This repository has no game content. You need the game's `DATA` folder from one of:

- **Carmageddon Special Edition v1.4 + Meld Pack v1.3.5** (what this port was tested with; its 1280x720 art is what
  turns on widescreen)
- The original Carmageddon (for example the [GOG release](https://www.gog.com/game/carmageddon_max_pack))
- The freeware [Carmageddon demo](https://rr2000.cwaboard.co.uk/R4/PC/carmdemo.zip) (320x200 only, pillarboxed)

Optional: the game's CD music as `MUSIC/Track02.ogg`, `MUSIC/Track03.ogg` ... beside `default.xbe`. The Special
Edition's per-race music comes with its `DATA` folder, so it needs nothing more.

## Installing

Copy the files into one folder on the Xbox hard disk:

```
Dethrace-X\
    default.xbe
    DATA\         the game's DATA folder
    MUSIC\        optional, the CD music
```

Run `default.xbe` from your dashboard. If you put the game in `game/` before building, the disc image already
holds everything (see below). The title looks for `DATA\` beside `default.xbe`, and also accepts the repository's
`game\DATA` layout if you copied that folder across; `MUSIC\` stays beside `default.xbe` either way.

Options, saved games and controls are written to the title's save drive (`T:`); a file written there is used in
place of the copy in `DATA`.

## Controls

| Pad | In a race |
| --- | --- |
| Left stick | Steer |
| Right trigger | Accelerate |
| Left trigger | Brake / reverse |
| A | Handbrake |
| B | Horn |
| X | Repair |
| Y | Recover |
| White | Map |
| Black | Cockpit view |
| D-pad up / down | Camera nearer / further |
| D-pad left / right | Pratcam / mirror |
| Right stick left / right / down | Look left / right / ahead |
| Left stick click | Gear down / wheelspin (hold with the accelerator to spin the wheels) |
| Right stick click | Action replay |
| START | The game's menu |
| BACK | Dethrace-X menu |

In the menus the d-pad or left stick moves, A selects and B goes back.

Pressing BACK opens the Dethrace-X menu at any time:

- **Controls**: change, add or clear the pad inputs of every driving action (an input does one thing only:
  given to another action, the two swap)
- **Options**: Widescreen (needs a restart), Analog steering, Side art, Window shading, Texture filtering
  (bilinear as the 3dfx version, or trilinear), Smoke (the 3dfx version's, or as dense as the DOS version's
  middle) and Race order (the Special Edition's, or the original game's and Splat Pack's races first)
- **Restart game** or **Exit to dashboard**

## Network play

**New Network Game** plays over the local network, like System Link: one Xbox hosts and the others see its game in
the join list, with no address to type. Each console uses its own network settings (a router giving out addresses).
All players need the same game files. It uses UDP port 12286, as dethrace on the PC does. The Buy armour / power /
offence actions (unbound at first, see Controls) only work in network games.

## Building

Needs Windows, [Python 3](https://www.python.org/) and the RXDK installed in `C:\ProgramData\RXDK` (or set
`RXDK_ROOT` to where it is).

```
git clone https://github.com/Team-Resurgent/Dethrace-X
cd Dethrace-X
python tools/build.py
```

The output is:

- `out/Release/Build/Dethrace-X/default.xbe`: the title
- `out/Release/XISO/Dethrace-X.iso`: a disc image of the same folder

To include the game in the disc image, put its files in `game/` before building (`game/DATA`, and `game/MUSIC` if
you have it). `game/` is ignored by git.

`python tools/build.py -k` lists every failing file instead of stopping at the first, and `--clean` rebuilds from
scratch.

## What's where

- `xbox/`: the Xbox side (video, audio, pads, files, the Dethrace-X menu, the on-screen keyboard)
- `lib/BRender-v1.3.2/drivers/xboxd3d/`: the GPU renderer, a BRender driver on Direct3D 8
- `src/`, `lib/`: dethrace and its libraries, with the Xbox changes inside `_XBOX` blocks
- `tools/build.py`: the build

## Credits and licences

- [dethrace](https://github.com/dethrace-labs/dethrace) by dethrace-labs and contributors, GPL-3.0 (this project is
  under the same licence, see `LICENSE`; dethrace's own README is in `docs/DETHRACE-README.md`)
- [BRender v1.3.2](https://github.com/dethrace-labs/BRender-v1.3.2), MIT
- [libsmacker](https://libsmacker.sourceforge.net/), LGPL-2.1
- [inih](https://github.com/benhoyt/inih), BSD-3-Clause
- [stb_vorbis and stb_truetype](https://github.com/nothings/stb), public domain / MIT
- [Fredoka](https://fonts.google.com/specimen/Fredoka) font, SIL Open Font License (`xbox/fonts/OFL.txt`)

Carmageddon is a trademark of its owners. This project contains no game content.
