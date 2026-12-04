# Dragon Ball Z: Infinite World for the PS Vita

A native PS Vita port of Dragon Ball Z: Infinite World (PlayStation 2, USA release, SLUS-21842): the game's
executable recompiled to C and run on the Vita with the PS2's hardware replaced (see `handoff/README.md` for how it
works). No emulator. It does not include the game: you need your own legally obtained copy.

## What you get

- The whole game in 16:9 on the Vita's screen, no black bars: fights, Dragon Mission's fields and the films fill the
  screen; the menus are stretched by default, or 4:3 with a gold border or black bars.
- The fight HUD kept in its own proportions at the sides of the screen.
- 60 pictures a second in the menus. Fights run at about 45 (see *Performance* below).
- **Vita Settings** in the game's own Options menu, drawn in the game's style, with extras and cheats.
- The start skips one piece at a time: Cross or START fades out the logo on screen, or skips the opening movie; the
  title's intro always plays.

## What you need

- A PS Vita or PS TV that runs homebrew (HENkaku / Ensō).
- Your own disc image of the USA release (SLUS-21842) as an `.iso`.
- Recommended: `ur0:data/libshacccg.suprx`, the system's shader compiler most vitaGL ports ask for. The package
  carries the shaders it uses; the compiler is only a fallback.

## Installing

1. Install the `.vpk` with VitaShell.
2. Copy your disc image to `ux0:data/iw/disc.iso`. (An `.iso` under another name in `ux0:data/iw`, `ux0:data`,
   `ux0:` or `ux0:iso` is found too.)
3. Start **DBZ Infinite World** from the LiveArea.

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

## Vita Settings

In the game: **Options > Vita Settings** (Cross opens it; Up / Down a row, Left / Right change it, Triangle goes back).
The same settings are also on a screen you get by holding SELECT anywhere in the game.

Display:

- **Menus**: *Stretched* (across the 16:9 screen, the default), *4:3 borders* or *4:3 black bars*. Fights, Dragon
  Mission's fields and the films are always 16:9.
- **Fight HUD**: *At the sides* (unstretched, each part at its side of the screen; the default), *In the middle*
  (unstretched, as on a 4:3 screen) or *Stretched*.
- **Fight frame rate**: *Up to 60* (as many pictures as the Vita can draw; the default) or *Even* (60 where the Vita
  keeps up, else a steady 30).
- **Aura Burst glow**: *On* (as in the game) or *Off* (only the aura, without the dark glow over the fighter).
- **Screen**: Cross opens the game's own Screen page (Brightness, Screen Display Mode, No Flicker Mode).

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

The border of *4:3 borders* is z3xox's gold border (see *Credits*). To use your own, put a `trim.png` and / or a
`fill.png` in `ux0:data/iw/bars/`:

- `trim.png` is the strip along the picture's edge. It is drawn as high as the screen at its own width-to-height
  proportion (the gold one is 34 x 720).
- `fill.png` is the panel over the rest of the side, stretched to fit (the gold one is 126 x 720).

Both are drawn as they are on the left and mirrored on the right. Either file alone replaces only its piece; any
size works, and transparent parts show black. They are read when the border is first drawn, so restart the game
after changing them (the log names the files it used).

## Performance

Menus, Dragon Mission's fields and the films run at 60 pictures a second. Fights run at about 45 on average: the
Vita's drawing is the limit there, and a steady 60 in fights is planned for a later update. If the uneven pace
bothers you, set **Fight frame rate** to *Even*. The port runs the Vita at 444 MHz (CPU) / 222 MHz (GPU and bus).

## Building

See `handoff/README.md` and `NEXT.md` (the development notes). The build needs VitaSDK, the LLVM toolchain the
Makefile names, and the game's executable from your own disc as the recompiler's input.

## Credits

- **z3xox**: the gold border art (`assets/bars`, from the PC port
  [Tenkaichi3Decomp](https://github.com/z3xox/Tenkaichi3Decomp), AGPL-3.0), and Tenkaichi3Decomp itself, whose
  ideas and code the Tenkaichi 3 Vita port, and this port after it, build on.
- **Grognougnou**: the PCSX2 codes the extras and cheats come from
  ([grognougnou.com](https://www.grognougnou.com/dragonballz-infinite-world-cheats.html)).
- **Rage-lab**: the Ghidra project of the game's executable,
  [Dragonball-Z-Infinite-World-Decomp](https://github.com/Rage-lab/Dragonball-Z-Infinite-World-Decomp).
- **Rinnegatamante**: [vitaGL](https://github.com/Rinnegatamante/vitaGL).
- **Sean Barrett**: [stb_image](https://github.com/nothings/stb) (public domain), which reads the border's PNGs.
- The [Nunito](https://fonts.google.com/specimen/Nunito) typeface (SIL Open Font License), used for the Vita
  Settings page's words.
- The PSPSDK's 8 x 8 font (BSD licence), used by the SELECT settings screen.
- The [VitaSDK](https://vitasdk.org) team.

Dragon Ball, Dragon Ball Z and Infinite World belong to their owners. This project is not affiliated with or
endorsed by them.
