# Dragon Ball Z: Infinite World for the PS Vita

A native PS Vita port of **Dragon Ball Z: Infinite World** (PlayStation 2, USA release, SLUS-21842). The game's
executable is recompiled to C and runs on the Vita with the PS2's hardware replaced: a renderer for the Vita's GPU
(vitaGL), sound, films through the Vita's video decoder, and controls written for the handheld. It is not an
emulator.

This repository contains **no game data**. The game is read from your own disc image of the USA release, see
[Game files](#game-files).

This is an unofficial port, not affiliated with the game's rights holders.

<p align="center">
  <img src="docs/screenshots/title.jpg" width="49%">
  <img src="docs/screenshots/fight1.jpg" width="49%">
  <img src="docs/screenshots/fight2.jpg" width="49%">
  <img src="docs/screenshots/controls.jpg" width="49%">
</p>

## What works

- The whole game, from the logos through the menus, Dragon Mission and Dragon Duel; saving and loading included.
  The modes are the PS2 game's own code.
- 16:9 without black bars: fights, Dragon Mission's fields and the films fill the screen. The menus are stretched
  by default, or shown 4:3 with gold borders or black bars.
- The fight HUD unstretched, at the sides of the screen.
- **Vita Settings** inside the game's Options menu, in the game's own style, with extras and cheats (see below).
- Music, voices, sound effects and the films.
- The start skips one piece at a time: Cross or START fades out the logo on the screen, or skips the opening film;
  the title's intro always plays.

The menus, Dragon Mission's fields and the films run at 60 fps. Fights run at about 45 fps on average; a steady 60
is planned for an update (see [Notes](#notes)).

What changed in each version: [CHANGELOG.md](CHANGELOG.md).

## Installation

Requirements:

- A PS Vita or PS TV running HENkaku / Ensō
- Recommended: `libshacccg.suprx` extracted to `ur0:data/` (see
  [this guide](https://samilops2.gitbook.io/vita-troubleshooting-guide/shader-compiler/extract-libshacccg.suprx)).
  The package carries the shaders the game uses; the compiler is only a fallback.
- Recommended: the [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) kernel plugin, which lets the game use
  the Vita's fourth CPU core for its sound, films and graphics feed. Without it the game runs, but those share a
  core with the renderer: fights are slower and their music can stutter.
- About 3 GB free on `ux0:` for the disc image (more for the films, below)

Steps:

1. Install `DBZ_Infinite_World_Vita.vpk` from the
   [releases page](https://github.com/arielxflores/DBZ-Infinite-World-Vita/releases) with VitaShell.
2. Copy your disc image to the memory card as described below.
3. Start **DBZ Infinite World** from the LiveArea.

## Game files

You need a disc image (`.iso`) of your own copy of the USA release, SLUS-21842. Copy it to
`ux0:data/iw/disc.iso`. (An `.iso` under another name in `ux0:data/iw`, `ux0:data`, `ux0:` or `ux0:iso` is found
too.)

Saves are kept in `ux0:data/iw/mc0`, the settings in `ux0:data/iw/settings.txt` and a log in `ux0:data/iw/log.txt`.

### The films (optional)

The films play best as MP4 files, which the Vita's video decoder plays; without them they are decoded from the disc
image in software, which is slower. To make them from your own disc on a PC (Linux or WSL, with `ffmpeg`), from this
repository's folder:

```
ISO="/path/to/your Infinite World.iso" OUT="$PWD/movies" LIST="$PWD/tools/movies/sfdlist_usa.txt" BUDGET=100000 bash tools/movies/conv_sfd.sh
ISO="/path/to/your Infinite World.iso" OUT="$PWD/movies" bash tools/movies/conv_afs.sh
```

Then copy the `.mp4` files from `movies` to `ux0:data/iw/movies/` on the Vita.

If you have a higher-resolution recording of all the cutscenes (the game's 24 films one after another, with their
sound), `tools/movies/conv_hd.py` can make sharper 960 x 544 versions from it: it finds each film in the recording by
its sound and keeps each film's own timing and both languages' sound from your own MP4 films made above; the game
adds the subtitles as usual. It needs Python 3 with NumPy and runs for a long time (run it again to go on):

```
python3 tools/movies/conv_hd.py /path/to/recording.mp4 "$PWD/movies" "$PWD/movies/hd" "$PWD/hd-work"
```

Copy the files from `movies/hd` to `ux0:data/iw/movies/hd/`; the game plays those first.

## Controls

The PS2 controller's buttons are where they are on the Vita, with these differences:

- **L2 / R2**: the left and right halves of the rear touch pad, or of the screen (Vita Settings → L2 / R2 →
  *Front touch*).
- In Dragon Mission's fields, L / R and the rear pad trade places: the field's L2 / R2 are on the shoulder buttons,
  its L1 / R1 on the rear pad's halves.
- **SELECT held**: the port's settings screen, anywhere in the game (a short press goes to the game).

## Vita Settings

In the game: **Options > Vita Settings** (Cross opens it; Up / Down a row, Left / Right change it, Triangle goes
back). The same settings are also on the screen you get by holding SELECT.

Display:

- **Menus**: *Stretched* (across the 16:9 screen, the default), *4:3 borders* or *4:3 black bars*. Fights, Dragon
  Mission's fields and the films are always 16:9.
- **Fight HUD**: *At the sides* (unstretched, each part at its side of the screen; the default), *In the middle*
  (unstretched, as on a 4:3 screen) or *Stretched*.
- **Fight frame rate**: *Up to 60* (as many pictures as the Vita can draw; the default) or *Even* (60 where the Vita
  keeps up, else a steady 30).
- **Resolution**: *100%* (the screen's own 960 x 544; the default), *90%*, *80%* or *70%*: the pictures drawn at fewer
  pixels and scaled up, softer, closer to the PS2's look. Takes effect at the next start.
- **Aura Burst glow**: *On* (as in the game) or *Off* (only the aura, without the dark glow over the fighter).
- **Screen**: Cross opens the game's own Screen page (Brightness, Screen Display Mode, No Flicker Mode).

Controls:

- **L2 / R2**: *Rear touch* (the rear touch pad's left and right halves; the default) or *Front touch* (the screen's
  left and right halves).

Extras:

- **Unlock All**: every fighter, stage, costume and capsule and the most Zenni for the save you load (your own
  unlocks are copied aside first and come back when you turn it off).
- **Destroyed stages**: Namek, the Island, the City and the Rocky Desert are fought in their destroyed versions.
- **Hidden characters**: seven costumes become characters the game hides (Bubbles, Giru, Babidi, Goku with a
  scouter, two ghost Gotenks and Buuhan's ghost).
- **Mission clock**: *On* (Dragon Mission's timed missions run on their clock, as in the game) or *Off* (they never
  run out of time).

Cheats, for player 1 and player 2 separately: health (infinite, one hit KOs, up to 7 bars), ki (infinite, none,
never drains), fatigue (never tired, tired after a hit), Ultimate Body, speed (fast, very fast, ultra fast) and
unlimited fusion and Aura Burst time.

Everything but the display settings is off by default, and each one goes back to the game's own behaviour when you
turn it off.

### Your own border

The border of *4:3 borders* is z3xox's gold border (see [Credits](#credits)). To use your own, put a `trim.png`
and / or a `fill.png` in `ux0:data/iw/bars/`:

- `trim.png` is the strip along the picture's edge. It is drawn as high as the screen at its own width-to-height
  proportion (the gold one is 34 x 720).
- `fill.png` is the panel over the rest of the side, stretched to fit (the gold one is 126 x 720).

Both are drawn as they are on the left and mirrored on the right. Either file alone replaces only its piece; any
size works, and transparent parts show black. They are read when the border is first drawn, so restart the game
after changing them (the log names the files it used).

## Notes

- **Fights' frame rate**: about 45 fps on average; the Vita's drawing is the limit there, and a steady 60 is
  planned for an update. If the uneven pace bothers you, set **Fight frame rate** to *Even*.
- The port runs the Vita at 444 MHz (CPU) / 222 MHz (GPU and bus).
- Only the USA release (SLUS-21842) is supported.

## Building

The build needs [VitaSDK](https://vitasdk.org/), Python 3 and the game's executable (`SLUS_218.42`) from your own
disc, which the recompiler turns into C:

```
cp /path/to/SLUS_218.42 .
bash tools/regen.sh          # the game's code recompiled to C, into gen-usa (not kept in the repository)
bash tools/vitagl/build.sh   # vitaGL with this port's patch
make vita                    # build/vita/iw.vpk
```

`gen-usa` also takes the VU1 programs' code made by the scripts in `tools/vu`. The release builds use clang with
LTO and a profile (`VITA_TC=clang VITA_LTO=1 VITA_PGO=pgo/...`, see the Makefile). How the port works:
[handoff/README.md](handoff/README.md); the development notes: [NEXT.md](NEXT.md).

## Credits

- [arielxflores](https://github.com/arielxflores), the port, made with Claude (Anthropic's AI) writing the code
- [z3xox](https://github.com/z3xox) for the gold border art (`assets/bars`) and
  [Tenkaichi3Decomp](https://github.com/z3xox/Tenkaichi3Decomp), whose ideas and code the Tenkaichi 3 Vita port,
  and this port after it, build on
- [Rage-lab](https://github.com/Rage-lab) for the Ghidra project of the game's executable,
  [Dragonball-Z-Infinite-World-Decomp](https://github.com/Rage-lab/Dragonball-Z-Infinite-World-Decomp)
- Grognougnou for the PCSX2 codes the extras and cheats come from
  ([grognougnou.com](https://www.grognougnou.com/dragonballz-infinite-world-cheats.html))
- Dimps, the developer of Dragon Ball Z: Infinite World
- [Rinnegatamante](https://github.com/Rinnegatamante) for vitaGL and vitaShaRK, and
  [bythos14](https://github.com/bythos14) for SceShaccCgExt
- The [VitaSDK](https://vitasdk.org/) team
- The third-party code and data used by the port are listed in [THIRD_PARTY.md](THIRD_PARTY.md).

## License

The port's code is under the [GNU Affero General Public License, version 3](LICENSE), as Tenkaichi3Decomp's port
code and the Tenkaichi 3 Vita port are. `tools/vitagl/vitagl-iw.patch` modifies vitaGL and is under vitaGL's
license (LGPL-3.0). The third-party pieces keep their own licenses, see [THIRD_PARTY.md](THIRD_PARTY.md).

Dragon Ball, Dragon Ball Z and Infinite World belong to their rights holders. This project is not affiliated with
or endorsed by them, and distributes none of the game's data. You need your own legally obtained copy of the game
to use it.
