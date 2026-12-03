# Dragon Ball Z: Infinite World for the PS Vita

A native PS Vita port of Dragon Ball Z: Infinite World (PlayStation 2, USA release, SLUS-21842): the game's
executable recompiled to C and run on the Vita with the PS2's hardware replaced (see `handoff/README.md` for how it
works). It does not include the game: you need your own legally obtained copy.

*(Draft: the install steps and the release notes are written when the port is released.)*

## Settings

Hold SELECT in the game to open the port's settings (Up / Down a row, Left / Right change it, SELECT closes them).
They are kept in `ux0:data/iw/settings.txt`.

- **Menus**: *Stretched* (the menus across the 16:9 screen, the default), *4:3, border* or *4:3, black bars*.
  Fights, Dragon Mission's fields and the films are always 16:9.
- **Fight HUD**: unstretched at its sides of the screen (the default), unstretched in the middle, or stretched.
- **Aura Burst glow**: as in the game, or off (only the aura shows, without the dark glow over the fighter).
- **Unlock All**: every fighter, stage, costume and capsule and the most Zenni for the save you load (your own
  unlocks are copied aside first and come back when you turn it off).
- **Destroyed stages**: Namek, the Island, the City and the Rocky Desert are fought in their destroyed versions.
- **Hidden characters**: seven costumes become characters the game hides (Bubbles, Giru, Babidi, Goku with a
  scouter, two ghost Gotenks and Buuhan's ghost).
- **Mission clock**: stopped, so Dragon Mission's timed missions never run out of time.
- **Cheats**, for player 1 and player 2 separately: health (infinite, one hit KOs, up to 7 bars), ki (infinite,
  none, never drains), fatigue (never tired, tired after a hit), Ultimate Body, speed (fast, very fast, ultra fast)
  and unlimited fusion and Aura Burst time.

Everything but the menus and the HUD is off by default, and each one goes back to the game's own behaviour when you
turn it off.

### Your own border

The border of *4:3, border* is the gold border from the PC Tenkaichi3Decomp. To use your own, put a `trim.png`
and / or a `fill.png` in `ux0:data/iw/bars/`:

- `trim.png` is the strip along the picture's edge. It is drawn as high as the screen at its own width-to-height
  proportion (the gold one is 34 x 720).
- `fill.png` is the panel over the rest of the side, stretched to fit (the gold one is 126 x 720).

Both are drawn as they are on the left and mirrored on the right. Either file alone replaces only its piece; any
size works, and transparent parts show black. They are read when the border is first drawn, so restart the game
after changing them (the log, `ux0:data/iw/log.txt`, names the files it used).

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
- The PSPSDK's 8 x 8 font (BSD licence), used by the settings screen.
- The [VitaSDK](https://vitasdk.org) team.

Dragon Ball, Dragon Ball Z and Infinite World belong to their owners. This project is not affiliated with or
endorsed by them.
