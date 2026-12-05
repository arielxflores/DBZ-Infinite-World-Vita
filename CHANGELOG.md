# Changes (PS Vita port)

## 1.1

- **Fixed: the black screen and crash (C2-12828-1) at Frieza's Death Ball, the planets blown up and some
  ultimates.** The screen-wave effects there reused a picture-copy packet left over from a frame the Vita skipped
  drawing, so the graphics got garbage and the Vita ran out of video memory. The packet is now made afresh, and
  any absurdly wide render target is refused.
- **L2 / R2** on the game's own Controls page (Options > Controls, under Square Mash): *Rear* (the rear touch pad's
  halves, as before) or *Front* (the screen's left and right halves) (players' feedback: the rear pad pressed by
  accident). The page's rows are a little more compact so that no highlight or arrow covers Pan.
- **Resolution** in Vita Settings: 100% (as before), 90%, 80% or 70%, for a softer picture closer to the PS2's
  (takes effect at the next start).
- The Options menu opens with Vita Settings highlighted from its first picture, and moving between its rows no
  longer flickers.

## 1.0

The first release (build 257).

- The whole game from its logos through the menus, Dragon Mission and Dragon Duel, saving and loading included.
  The modes are the PS2 game's own code, recompiled for the Vita.
- 16:9 without black bars: fights, Dragon Mission's fields and the films fill the screen; the menus are stretched,
  or 4:3 with gold borders or black bars (Vita Settings → Menus).
- The fight HUD unstretched at the sides of the screen (or in the middle, or stretched).
- **Vita Settings** inside the game's Options menu, in the game's own style: Menus, Fight HUD, Fight frame rate,
  Aura Burst glow, the game's Screen page, Unlock All, Destroyed stages, Hidden characters, Mission clock and
  cheats for each player.
- The start: Cross or START fades out the logo on the screen, or skips the opening film; the title's intro always
  plays.
- L2 and R2 on the rear touch pad's halves; in Dragon Mission's fields L / R and the rear pad trade places.
- 60 pictures a second in the menus, Dragon Mission's fields and the films; about 45 on average in fights (a steady
  60 is planned). Vita Settings → Fight frame rate → Even gives a steady 30 where the Vita cannot keep 60.
