# Where the Vita port stands (performance), and what to test next

Updated 2026-12-02, build 227.

## The Vita's rounds of 222-226 (2026-12-02, the user freed the Vita: r222a-r226l)

- The "fight" rounds (IW_MC=mct alone) are the title screen's attract demo: a fight the game picks (stage and
  characters at random), ~20 s at about 155-185 s into the run, so builds compare only as far as their demos match:
  r226a / r226b the island (Raditz, an aura's sphere), r226c the Plains (two small fighters), r225a / r226e / r224a the
  Time Chamber, r226f the Rocky Area. The pictures a second in the demo's fight: 30 in all of them but the Plains
  (43-53); the draw thread 23.6-24.9 ms a drawn picture on the island, 17.7-22.6 in the Time Chamber, 15.2-17.1 on the
  Plains: the decimation draws every other step because the draw thread is still busy ("undrawn because the draw
  thread was busy" 150 a period). The game's thread is not the gate (r226g, its core: 46% busy, a spread of the game's
  own functions, F_0013a1f0 3.9%, hle_mesh_pk 2.1%).
- r226f (psp2prof, the draw thread's core, in the Rocky Area's fight): GsRef_Vif1 17.8% of the core, the stage program
  15b82280 through the fast path 14% (vf_15b82280_78 / _152 / _8: not one of the native kinds), ring_next 7.1% (its
  2 ms spin waiting for the game: idle time), GsVu1_UnpackCont 5.3%, gs_stage_gif 4.5%, mix_process 3.6%, the
  kernel's ~5%, GsVu1_Program 1.9%. The VIF walk's samples spread over the loads of the stream's codes (misses).
- The stages' programs (the PC: the fight sequence with N presses right at stage select, tools: stg/envN.txt; 0 the
  Tournament, 1 the Time Chamber, 2 the island, 3 the Rocky Area, 4 the Plains, 5 a dark rainy waste, 6 the Tournament
  again, 7 / 8 more): 5108cf4a (native since 207) on most; 15b82280 (the Rocky Area and 5: 5108cf4a's arithmetic with
  its fog by the depth) and 2d19851e (the Time Chamber, 7, 8: s and t moved by M65) through the fast path; 97a70143
  (a projected texture, the island and the Tournament) and 40562e15 (6fcc31fd's with two quadwords a vertex) too.
- The GPU (one list sampled every 600; IW_GPU_PROF=300 with chunks in r226j): hoisted lists ~15-19 ms; but in fights
  with auras (r224a, r226a, r226e) the sampled lists keep the side target 150 in the middle of the frame, 9-10
  scenes (070 150 070 150 ...: the frame's colour and depth stored and loaded again at each), 31 ms. hoist_segments
  takes a target only when each of its runs starts with a clear and reads no target; why not there: build 227's log.
  The chunks' first scene also takes the GPU's work queued before the profiled list (its 6-10 ms are not its own).
- r226h / r226i (psp2prof of core 0, the render thread; with the GS thread there) missed the demo's fight (it came
  later in those runs): profiles of the render and GS threads need the fight sequence (a fight from ~60 s on).

## Builds 247-249 (2026-12-03): the skinning helpers' cores, the timer's wake; the page in three rows

- The fight's pictures a second (r242d's fight sequence; fightsum.py in the scratchpad: the fight's periods' medians):
  r244d 33.7 (one helper, core 0); r245c 37.3 (poll 1000); r246b 30.0 (one helper on core 2 at 170: skin 4%, the draw
  thread did the groups); r247a 33.0 (247: the timer woken by the draw thread, poll 2000: timer 3%, no faster than
  r244d, so r245c's 37.3 was mostly the fight's own spread); r247b 32.9 (+ core 2 helper at 170: it hardly ran); r247c
  41.8 (one helper on core 2 at 150, as r245b's 42.2); r247d 43.4 (core 2 at 150 + core 0 at 170); r247e 44.8 (cores 0
  and 2 both at 150: draw thread 93% busy, cores 66/93/95/71, skin 14% + 19%). Build 249: r247e's the default.
- With the skinning on core 2 above the game, the game's drawn steps grow (r247c: 23.6 ms, its tasks 22.5) and steps
  go undrawn for the clock as well as for the draw thread: at ~45 the draw thread (~17.7 ms a picture, 93% busy) and
  core 2 (95%) are both near full. Next for 60: the skinning's own cost (~0.5-0.7 us a vertex run, ~6500 a step, its
  stores waiting), and the draw thread's flat 17.7 ms.
- r249a (249c, the defaults): 44.6 pictures a second, the draw thread 17.75 ms, cores 66/93/95/69 (as r247e).
- Build 250: the skinned vertices by the core's LDM/STM through a stack slot (IW_SKIN_STM 1 at once, 2 a vertex
  later; A/B by steps with IW_SKIN_STM_B): the Vita's own start-up line "NEON copy 136 MB/s" against memcpy's 1495
  (stores to memory not in the cache). PC: IW_SKIN_CHECK differs as often with it as without (36-39% of the calls
  the same: that check is noisy now). Queued r250a (STM_B=1), r250b (STM_B=2).
- r250a / r250b: the core's block stores (at once / a vertex later) +20 / +21 ns a vertex (924 / 931 NEON): no.
  Build 251: the places asked for by PLD or an unused load (IW_SKIN_PLD 1 / 2; r251a queued with 2).
- Build 252: the skinning's page marks (g_skin_pages, set once, never cleared) written only when not set: they were
  written every vertex while the draw thread reads them on core 1 (gs.c's still references, gs_vu1.c's arena
  strips), a line taken from its cache and waited for at every vertex; the ~930 ns a vertex in the fight (300 before
  it) whatever else changed. Queued r252a (A/B by steps, both halves the same: the ns a vertex), r252b (plain).
- r251a (unused loads for the places): 908 against 897 ns a vertex: no. r252a (the page marks fixed): the fight 46.2
  pictures a second (r249a 44.6), the draw thread 17.20 ms a picture (17.75), cores 68/93/96/70; the skinning still
  915 ns a vertex. r253a (the arena's lookup without a DMB) queued.
- Build 248 (asked by the user): the Vita Settings page shows three rows (y 234, 282, 330), as the game's Screen page:
  the fourth (y 378) put its value over Pan's head.
- r253a (no DMB a vertex): skinning 702 ns a vertex (915), the fight 46.0 pictures a second: the draw thread (~17.2 ms
  a picture, 93% busy) is the cap now. The user chose (2026-12-03) to release at ~45 in fights with a setting, true 60
  in a later update.
- Build 254: "Fight frame rate" in Vita Settings (Up to 60, as before / Even: tasks.c's even pace, 60 or a steady 30;
  settings.txt fight_pace=fast|even; IW_DEC_EVEN=0/1 still overrides it). Queued r254a (the page: the row to Even and
  back), r254b (the fight, IW_DEC_EVEN=1), r254c (the fight, IW_DEC_EVEN=0).
- Build 255 (asked by the user): the start skipped a piece at a time, as the Tenkaichi 3 port: Cross or START fades the
  logo on the screen out at twice its fade's speed (the logo's alpha step +0x50 doubled, state 3; host trace
  IW_LOGO_TRACE=1: alpha 0-1 at 1/60 or 1/50 a step), the next logo comes as usual; in the opening movie START to the
  game (its own skip: the movie fades out, ~2 s, then the title); the title's intro always plays (host: 6 s, step
  1739 to 2104). No fast black steps after the logos any more (g_start_fast 2 unused). Also: the Menus values
  "4:3 border" / "4:3 black bars" (no comma), and the border's help without "(art by z3xox)" (the README credits him).
  More asked by the user for 255: the row "Screen" (was "Game's Screen page") without a value, its help "Press X to
  open the Screen page: ..." (the game's page has all three of its options: Brightness, Screen Display Mode, No
  Flicker Mode, host); "At the sides" (was "At its sides"); Aura Burst glow and Mission clock On / Off with a help for
  each value (vspage.py keys "key:value", the row's own when none); the page's preview (row highlighted, page not
  open) darker and duller (vp_blit's s_vp_dull: half way to grey, 150/256) as the game's own previews (Controls);
  the Options open on Vita Settings from their first picture: until the game's own move (the DOWN at the first read
  of 0x2d1540) the bar is put on the first row, Save/Load's panel (state +0x94 / +0x98 / +0x9c) left out, the help
  id 5; the preview only once the main page takes buttons (it was drawn over the opening's fade from black), its help
  text 14 steps after (Pan's bubble fading in). Writing the cursor alone (+0x374 = 2) left Save/Load's panel handler
  (+0x368 0x2cc7a0, Menu_RenderScreenHandleInput) setting its help each picture: the help flickered 5 / 0.
- Build 256 (asked by the user): the Menus value "4:3 borders" (was "4:3 border"), its help "gold borders". The
  release folder (iw-results/release) moves to 256; 255's rounds r255a-d set aside as .hold, r256a-d the same on 256c.
- Saving and loading checked on the PC (255's host build, an empty card IW_MC): New Game, "create a save file?"
  Yes (the default is No): the folder and its three files written (icon.sys 964, icon0.ico 45062, the save 17184);
  the title's Load Game read it and went to the main menu; Options > Save/Load > Save Game Data, "Overwrite?" Yes:
  "Checking data", the save written again (its md5 changed); Load Game Data, "Current settings will be lost ... OK?"
  Yes: read back. Queued r256e (the same on the Vita, a test card of its own: IW_MC=mcsl256, the player's mc0 not
  touched).
- Build 257 (asked by the user: Save/Load still highlighted as the Options open, the highlighting glitchy on the
  Vita): the game lights the cursor's row's label too, Save/Load's while its cursor was 0 before the move (host, frame
  by frame: ~40 steps lit). Now the cursor is held at 2 (Vita Settings) from the Options' first step and put back to
  0 only in the pad read that gives the DOWN, so the game's own move (0 to 2) still switches its panel; a DOWN not
  taken in 10 steps is given again (3 at most); the help is 5 while it waits. The rows' labels are also put at their
  rows as they are drawn (hle_tex_render, options_label_fix), not only once a step, so no picture shows a row the
  game put back between two steps' fixes. Host (IW_OPT_TRACE=1, IW_SHOW=1): Vita Settings lit from the first visible
  picture, no Save/Load frame, help 5 only, moves and the pages as before.
- Build 258 (players' feedback on Reddit, 2026-12-04): Vita Settings > Controls > L2 / R2: Rear touch (as before) or
  Front touch (the screen's halves; settings.txt l2r2=rear|front, IW_L2R2); Display > Resolution: 100 / 90 / 80 / 70%
  (settings.txt resolution=, IW_RESOLUTION; gs_gles.c res_init reads it once: the targets' scale 1.875 x 1.214 times
  it; from the next start; host: 80% drew at 1.500 x 0.971). A player measured the planet seen from space (Frieza's
  Death Ball; "the planet destroyed" against Nappa and Recoome): the screen black, 16 fps, and a crash
  (C2-12828-1). Not reproduced yet: none of our 725 Vita logs ran a VU1 program that was not compiled; the Vita
  build now writes any such program's image to ux0:data/iw/vu1dump (once each, at most 16) for the next build to
  compile. Measured profile (r253a): the draw thread 92% busy, the render thread 39%: fights are bound by the CPU's
  drawing, so the resolution may give little speed (r258a/b measure it).
- r258c / r258d (the same fight at 100% / 70%, targets 1.875 x 1.214 / 1.312 x 0.850): the fights' pictures a second
  the same (both ~44-46): the Resolution setting only softens the picture. test-258c (the user's try at the planet
  scene, both players' ki infinite, two fights): no crash, no core dump; in fights the GPU's video memory had 12-23 MB
  free, main 37 MB.
- Build 259 (asked by the user): L2 / R2 moved from Vita Settings to the game's own Controls page, a third row under
  Square Mash (ux.c ctl_*: the page's two rows brought closer, each node's drawn copy *node +0x60 / +0x64 moved as it
  is drawn: labels 243 -> 238 and 347 -> 326, values 297 -> 284 and 401 -> 372 (screen y); ours at 414 / 460, its
  label and value ours (vspage.py ctl:..., fitted to the PC's picture of the page: Nunito Black widened 1.22 for the
  label, Inter Black widened 1.42 for the values "REAR" / "FRONT"), drawn as the page picture (ux_page_pixels, its
  place per buffer now), left of Pan; the game's box and arrows moved to it, the arrows beside our value. The game's
  cursor stays on Square Mash while ours is chosen (ctl_pad: DOWN there, UP back, LEFT / RIGHT, START the default;
  the game's own sound by calling Menu_CursorStepWrapRange once more, ctl_cursor_step; help 5, the empty picture,
  ours over it). Host nodes (IW_CTL_LOG=1): labels +0xec (116,201) +0xf0 (116,286), values +0xf4.. (136,245),
  +0x100/4 (136,330), boxes +0x22c (115,219) +0x230 (115,306): single nodes, colour 0.5 dull / 1.0 lit at their
  picture part's +0x50.
- r259a (Vita, the Controls page: down to our row, right, left, right, up, down, START, back): the row, REAR / FRONT,
  its help in Pan's bubble, the game's arrows beside it, Square Mash dull while ours is chosen, out to the main page;
  no change saved (REAR at the end, as at the start). r259b (a CPU fight, Rocky Desert): 40-59 pictures a second, no
  crash. PC: Dragon Duel's ultimates (Kamehameha, Spirit Bomb, Super Spirit Bomb, Dragon Fist, Double Sunday, CPU vs
  CPU with infinite ki, Plains and Rocky Desert) never started the planet task; the user's Frieza vs Frieza (CPU,
  infinite ki) showed no Death Ball either: the planet scenes are Dragon Mission's story scenes, it seems.
- Build 259 diagnostics for the planet scene: tasks.c logs the planet task's runs (0x1d9b50, s_Planet's "Planet")
  with the GPU's memory; gs_gles.c logs a texture or render target the GPU could not make (GL errors) with it.
  qte.c IW_TEST_PLANET=step,kind (PC) starts the planet task in a fight (s_Planet 0x1dea10, the script command group
  4's 7th, table 0x4578e0): nothing seen (the fight's camera), no VU1 program left to the interpreter.
- Build 260: the planet scene's crash found and fixed (PC). Reproduced without a save: ux.c IW_DM_FORCE=n makes the
  mission menu's battle Dragon Mission record n (36: Goku vs Frieza on Namek), IW_CHEATS="a=b;c=d" sets cheats over
  settings.txt; Frieza's ultimate comes soonest with IW_CHEATS=p2_ki=infinite (or p2_health=onehit). The host's
  pad script (scratchpad hf/dmf36/seq.txt, = r260a's): title, an empty card, Dragon Mission, the map's left part,
  the mission menu, the film skipped, a button loop. At the first Death Ball: "VU1: program not compiled 512..589
  (called at 0)", unimplemented upper instructions, then the GS given floats as registers (DTHE, FBA, PABE, FRAME
  with FBW up to 63): targets of up to 7560 x 622, the screen black. PC debug (IW_PC_DEBUG only): gs_vu1.c the
  last 32 program uploads with a miss and IW_VU_DUMP micro memory; gs_core.c a ring of the last 96 VIF1 codes /
  pieces, dumped at an MPG beyond micro memory (one of vertex floats: cafbxxxx = MPG 251 at 0xf6xx); hw.c a ring of
  the last 1M VIF1 tags / pieces / normal transfers (hw_chain_find: where a piece came from, with the kicking task,
  CHCR and pc). The piece: a normal transfer of 6 quadwords from WAVE DRAW's Effect_RenderRingShockwaveExpanding
  (0x1ef1b0: *(gp-0x7f28)+0x70, the screen-copy packet that Effect_CaptureScreenToTexture_ makes once a step with
  0x129840 in the step's packet buffer, 0x128150). WAVE AFTERDRAW (0x1d1210) puts that place back to 0 and is in the
  draw band (prio 3xxx): an undrawn step left it out, while WAVE MAIN (0x1d1250, named MAIN, also draws waves:
  0x1f3c80(0x80)) ran and set it: the next drawn step sent the place's new contents (a matrix). Fix: tasks.c
  task_skippable never leaves WAVE AFTERDRAW out. Guard: gs_gles.c state_for sends draws to a FRAME wider than 1024
  pixels (FBW > 16; the game's widest is 8) to one small target (7fff), no target of the game's noted or widened.
  Host dmf36n (p2_ki=infinite): four Death Balls, the planet from space, the destroyed Namek after, no miss, no
  garbage, no new target. Not the cause (tested): the second packet buffer (IW_PK_DUAL=0 the same), the program
  upload caches (IW_UPMEMO_CHECK / IW_VU_SIG_CHECK / IW_VU_UPCACHE_CHECK clean), references changed (IW_DMA_CHECK).
- Build 261 (asked by the user: the L2 / R2 highlight not over Pan): the game's box moved under our row was 192 x 96
  game pixels round x 115 (screen 35-335), behind Pan from x 246. Its part's corners (+0x30 / +0x38 = -96 / 96; +0x34
  / +0x3c -48 / 48; texture rectangle +0x40 .. +0x4c = 200,0 - 392,96; z +0x28) now -64 / 64 round x 83 while ours is
  chosen (screen 35-235, the picture squeezed), the game's put back for Square Mash; our label and value centred at
  x 142 (from 185 / 174). Screen x = 1.5625 * game x + 5 on the stretched page (host). The game's own Square Mash box
  still reaches x 335 at y 297-395 (Pan's bandana from y 365): its own design, the rows above moved up 25 px.
- Build 262 (asked by the user: Square Mash's highlight and arrows not over Pan either; our arrows shown properly):
  the rows made shorter. The game recomputes a part's corners each picture (seen: -96 / -48 / 96 / 48 at each draw),
  so they are set at each draw. Both boxes' +0x34 / +0x3c -34 / 34 (96 -> 68 game pixels high); on the screen:
  Config.'s box 212-278 (label 230, value 260, arrows 260), Square Mash's 282-348 (300, 330, arrows 330: its right
  arrow 295-320 at y 320-340, Pan's bandana from y 368), ours 353-421 x 32-240 (corners -66.5 / 66.5 round x 85.5;
  label 370, value 400). Our arrows at fixed places as the game's own (CTL_AGAP_L / _R: screen 43-67 and 206-231,
  FRONT's letters 84-189, REAR's 96-177) instead of 12 px from the value's edge (FRONT's arrow touched its F on the
  Vita, r259a). The overlay 860 x 200 from y 340. Host check (ctl5, IW_CTL_LOG=1): Pan's pixels (x 242-440, y
  340-544) the same with each of the five highlights (Config., Square Mash ON / OFF, ours REAR / FRONT).
- Vita rounds of 262c (2026-12-05): r262a the Controls page as on the PC (Config., Square Mash ON / OFF, L2 / R2 REAR
  / FRONT: nothing over Pan, our arrows apart). r262b (IW_DM_FORCE=36, IW_CHEATS p1 health / ki and p2 ki infinite):
  Dragon Mission's Goku vs Frieza, Frieza's Death Ball six times or more in 420 s, the fight on the destroyed Namek,
  no crash, no "not compiled", no FRAME refused, no new render target; drawn 30/s during the Death Ball's struggle
  (the screen-copy waves), 50-60 between. r262c Dragon Duel: 40-60 drawn, as r259b. Released as 1.1 (262p).
- Publishing (asked by the user): the history rewritten (git filter-repo) without the user's Windows user name
  (in handoff/ and NEXT.md; the scripts now find their own folder: IW_RESULTS, PSP2_TOOLING, BT3_QUEUE) and without
  re/ (the Ghidra decompiler output used as reference: kept locally, /root/keep/iw-re, and in the old bundles);
  LICENSE (AGPL-3.0), THIRD_PARTY.md, CHANGELOG.md, the README in the Tenkaichi 3 Vita port's layout.

## The Vita's uploads (2026-12-03): the client's 20 s reply limit

- r243a/b, r246a: "Upload failed during commit: Vita response timed out". va-diag.txt (iwtest.sh now lists the
  client's time limits): client/server.py makes its ServerClient with timeout=20, a reply's limit; committing a
  ~14.5 MB package takes ~19 s on the Vita (242c's 18.7 s) and goes on after the client gives up: the data list of
  later rounds had iw-243c.vpk whole (14706651 bytes). iwtest.sh's upload_vpk now, after a commit's time-out: 25 s
  later the pending command recovered, then the file looked for at its full size in ux0:data; there whole, the round
  goes on (r246b: "the commit finished on the Vita after the client's wait").

## Build 244 (2026-12-03): the skinning's prefetch distance, A/B by steps; a smaller package

- r243a / r243b: 243c never reached the Vita: the upload's transfer and verify went through, its commit timed out
  four times a round (the commit's time grows with the package: 242c's 14.42 MB took 18.7 s; 243c was 14.71 MB, the
  words' picture 285 KB). The words now a 256-colour PNG and the help lines set from letters at run time (vspage.py:
  Liberation Sans' 95 letters at four quarter-pixel pen phases; ux.c vp_text): 59 KB, 244c 14.49 MB, uploaded at the
  second try in r244c. iwtest.sh's va-diag.txt now lists where the client sets its reply time limits.
- r242d (core 0's samples): the skinning helper's 89.6% inside skin_group_, 60% of its samples on the instruction
  after each vertex's two stores (the output's place, asked for with PLDW 4 vertices ahead, not in the cache: the
  loop runs at the memory's latency, ~0.5 us a vertex, 3.3 ms a step for ~6500). IW_SKIN_PF now up to 32 (the inputs
  twice as far ahead); IW_AB_STEP=skinpf: IW_SKIN_PF_B every other step, each half's ns a vertex in the decimation's
  report ("skinning: A/B by steps"). Queued r244a (4 vs 12), r244b (4 vs 24).
- r244a (4 vs 12 ahead) / r244b (4 vs 24): no gain (12: +0-3%, 24: +2-3%): 4 kept. In the fight ~900-1000 ns a
  vertex by the clock, ~300 before it (the same vertices' count): 3x slower while the fight's threads run, though the
  helper's run clocks (skin 20% of core 0 at 30 pictures a second, 3.3 ms a step) say half of that wall time it is not
  running: on core 0 it shares with audio (64), the timer (96) and prof (96) above it. The timer polls every 200 us
  while a decimated game waits for its flip (kernel.c s_dec_poll_us, IW_DEC_POLL_US): up to 5000 wakes a second, and
  r242d's samples put 35% of core 0 in the timer thread (kernel time the run clocks do not count).
- r244d (the draw thread's core, 12 s of the fight; lines through a -g twin made in a worktree at 10a4fc4, /root/iw244g:
  its .text 1360 bytes shorter (105 functions of the recompiled game a few bytes apart: the LTO's inlining of the
  runtime's -g bitcode), so samples mapped by function and offset where a function's size is the same in both,
  scratchpad iwprof_lines_map.py): core 1 73% the draw thread, 26% idle. Of the draw thread's samples: ring_spin
  15.8% (waiting for the game's next entry), then flat: vif_body 4.7, nv_strip_dir 3.7, ska_strip 3.4, qcopy_pf 2.4,
  mix_process 2.1, vif_strip_run_ 1.8, GsVu1_UnpackCont 1.8, gs_stage_gif 1.8, mix_pf_step 1.8, vif_idiom 1.7,
  gif_scan 1.7, lr_replay_ 1.6, GsVu1_Program 1.6. Outermost: GsRef_Vif1 16.7, ring_next 16.5, GsVu1_UnpackCont 8.9,
  gs_stage_gif 6.7, nv_strip_put 5.3, ref_process 4.5, GsVu1_Program 4.3, lr_replay_ 2.3. ~20 ms of work a picture:
  60 needs ~16, with every core near 80-100% at 60 (core 0 render 2 x 25% + skin 20% + audio 7% + timer 6%; core 2
  the game 77% + 4%; core 3 the GS thread 82-100%).
- r245a (the place by the core's load, A/B by steps): no difference (both ~1000 ns a vertex in the fight).
- r245b (IW_SKIN_CORE=2, the helper on core 2 above the game): the fight's pictures 42.2 a second against 33.7 (r244d,
  same build line): the draw thread 90% busy (73), its picture 17.5 ms; but core 2 96% and the game's drawn steps 21 ms
  (13): steps undrawn now because the game is behind the clock. On core 0 the helper ran only half the time it had
  work and the draw thread did 6-44% of the groups itself at its fence.
- r245c (IW_DEC_POLL_US=1000): 37.3 pictures a second against r245a's 32.4, the draw thread's picture 17.06 ms (18.11),
  the timer 3% (6%); whole periods drew every step (49 pictures a second).
- Build 246: IW_SKIN_HELPERS=2, a second helper on core 2 at priority 170 (below the game's 160). Build 247: the draw
  thread wakes the timer as it passes the step's mark (the one condition the timer polled for without a wake); the
  poll 2000 us. Queued r246a (two helpers), r246b (one, core 2, priority 170), r246c (core 2 at 150 + core 0 at 170),
  r246d (two helpers + poll 1000), r246e (poll 2000, no wake), r246f (core 2 + poll 1000).
- Build 245: IW_SKIN_AT (the vertex's place by an ARM load, not out of the NEON vector: vmov r, d[1] waits for the NEON
  queue on the A9), IW_SKIN_CORE (the helper's core). Queued: r244d (the draw thread's profile, core 1), r245a
  (IW_SKIN_AT_B=1 A/B), r245b (IW_SKIN_CORE=2), r245c (as r245a with IW_DEC_POLL_US=1000).

## Build 243 (2026-12-03): Vita Settings as its own page in the game's Options, its own look

Done (PC shots: scratchpad hf/vsp7, hf/vsp8 4:3): CROSS on the Vita Settings row is given to the game, which opens
its own Screen page (its sound, the title band lit, input 0x2d1330 then 0x2cee50); while that page is up ours takes
its place (ux.c s_vs_page 2): the Screen page's contents (hle_opt_screen_page), its highlight bar (node state +0x260,
hle_tex_render) and its help (0x2c6f90 hooked: hle_help_set gives the main page's number for the Vita Settings row,
5, whose picture is ours and empty) are left out, and the page is drawn by gs_gles.c page_draw from ux.c's 800 x 430
picture at (160, 100) of the stretched menus' 960 x 544 (4:3: the same, narrower). The game gets no buttons; Up / Down
rows (titles passed over), Left / Right values, CROSS confirms Unlock All or shows the game's own Screen page that is
open underneath (s_vs_game: as the game's till its main page again), CIRCLE / TRIANGLE give the game a TRIANGLE (its
own back). On the main page with the cursor on the row (s_vs_page 1) the page is shown dimmed under the band, as the
game previews a page. Measured from the game's Screen page and matched: rows 48 apart from y 234 (4 shown), the lime
bar (113,172,46) 34 rows high, solid x 458-652, faded in from 430 and out by 690; help lines in Pan's bubble 33 apart
centred on (462, 464), black Liberation Sans 18.5-pixel capitals widened 1.12, set 1.2 closer, 0.45 heavier.
tools/replace/vspage.py draws every word (vspage_atlas.h, 1024 x 839 PNG; words framed around their capitals' middle).
vitasettings.py no longer renames the panel title (VS_TITLE=1 would): the game's page keeps "Screen".
r242d (core 0 psp2prof): the sampler puts the timer thread at 35% of core 0 (kernel time), but the log's run clocks
say timer 6%, render 25%, skin 20%, audio 7%: core 0 ~60% busy at 30 pictures a second; the draw thread 72% of core 1.

### The plan as it was

The user: "nest the vita settings menu inside its own screen with the game's own menu text and assets with options
and toggles that you can scroll sideways through, the way Controls opens into a new screen with its own list".
The game's Screen page (shot: scratchpad screenpage_full.png): the right panel (green grid scope) with the page's
title on a lime band (red lettering: our "Vita Settings" title picture already), rows in olive lettering with a dark
outline (the row under the cursor on a lime gradient bar fading right), values at the right in teal lettering ("ON"),
the help line in Pan's bubble below. Plan:
1. CROSS on the Vita Settings row opens our page instead of the 800 x 440 settings screen (SELECT keeps the old
   screen for fights): the game's input held back (0) while it is open; CIRCLE / TRIANGLE back to the main page.
2. The panel's own contents for row 2 (the Screen page's preview: Brightness / Screen Display Mode / No Flicker Mode
   and its picture; state +0x2c0 is the shown page's node, changed with the cursor) hidden while our page is open
   (its nodes' drawn copies moved away, or the per-cursor render dispatch skipped for row 2), the panel and its
   title kept: the game's own assets.
3. Our rows drawn over the panel (ux.c's overlay picture, placed by the game's 640 x 448 layout through the menus
   mode's stretch / 4:3): label and value pictures pre-rendered at build time in lettering fitted to the game's
   (tools/replace style: olive with outline for labels, teal for values, "< value >" arrows), an atlas PNG of ours
   in the program (stb_image as bars.c); the lime bar under the selected row; 5-6 rows shown, scrolling; the
   sections as rows of their own (Display / Extras / Player 1 / Player 2); Left / Right change a value at once.
4. The help line drawn in Pan's bubble (a white panel over the game's text there, ours in the fitted help
   lettering), per row.
- Found: the panel's contents under each main row are drawn by Menu_RenderScreenByState378 0x2cc620's dispatch by
  the cursor (3 Menu_RenderOptionsScreen = Sound, 2 Menu_RenderMainMenuScreen 0x2ca3a0 = Screen, 1
  Menu_RenderTitleBarTransition = Controls, 0 Menu_RenderScreen98Dispatch = Save/Load). Menu_RenderMainMenuScreen is
  hooked (ux.c hle_opt_screen_page, config/hle.txt): left out, the panel keeps its green grid and the title's lime
  band, without the title's text and the three rows (PC: IW_OPT_HIDE=2, opt9c). Menu_TextureRenderFunc_ recurses
  through the hook (8 calls of hle_tex_render in it): a subtree can be left out by its root node.
- The page's layout in the stretched menus (960 x 544, scratchpad screenpage_full.png): the title band centre y 143,
  its text centred at x 683; rows centred at y 236, 284, 331 (47.5 apart: 4 rows fit above Pan's bubble at ~398);
  labels from x 455; values centred at x 815; the lime bar under a row from x ~440 fading out by ~700. In the game's
  640 x 448: x / 1.5, y / 1.214 (4:3 menus: x = 117.3 + x_game * 1.133).
- r242c (psp2prof cores 0x8): only the profiler's own sampler thread on core 3 (8992 samples): core 3 cannot be
  profiled this way. r242b failed (the Vita off Wi-Fi at its start); r242d (cores 0x1) queued again.

## Build 242 (2026-12-03): a game-thread A/B by steps

- r242a (IW_AB_STEP=skel, 20 fight periods): drawn steps' tasks native 13.01 ms, recompiled 13.23: -0.17 ms (spread
  0.17, median -0.10). The native bone chains kept; small, as their 6% share said.
- The other pending picture A/Bs: r234e dqpf +0.14 (0.21), r235c picmemo -0.03 (0.28), r235d gscan -0.21 (0.25),
  r235e lhint -0.44 (0.22, on better): all left on.
- The budget for 60 in a fight, per drawn picture (r238f, 30-34 pictures a second): core 1 the draw thread 17.4 ms
  of work; core 0 the render thread 9.95 ms a list + the skin helper ~6.6 ms a picture (20% at 30) + audio / timer
  ~2.2 ms a 16.7 ms frame = ~18.8; core 3 the GS thread ~14.3 ms (busy 41-51%; sampled: GIF 17%, homogeneous
  blocks 10%, draw states 11%, uploads 4-5%); core 2 the game 12.9 + 0.4. All four cores' work ~64 ms of the 66.8 a
  60 Hz frame gives: 60 needs the picture work cut by some 15-20% and kept balanced: core 0 (the render thread's
  GXM calls: 946 state calls and ~400 draws a list) and core 1 most.

- r241a (native bone chains) / r241b (IW_NATIVE_SKEL=0), separate rounds: drawn steps' tasks 12.86 / 12.54 ms in the
  fights' periods (33 / 23 periods: different moments of the fight, the noise bigger than the gain). So tasks.c's
  IW_AB_STEP=<name> (skel): the native code and the recompiled one step by step in turn in the same round, each
  half's tasks' time kept (drawn and undrawn steps), in the decimation's report ("A/B by steps"). Queued r242a.
- Where 60 stands (r241a / r238f): the game thread's drawn step is 12.9 ms of tasks (+0.4 the other threads), under
  16.7 already with every step drawn; the draw thread's 17.4 - 17.8 ms a drawn picture is the gate (the game's packets
  in two buffers by turns: the two run a picture apart). Its profile is flat (r238d: ring_spin 17% waiting for the
  game; then nothing above 4.4%: VIF parsing, strip lookups, quadword copies, staging, upload tokens). So the game
  thread's decompilation (hle_skel.c, then the beam particles 0x273320: its rare death path calls F_00276b20 and keeps
  a ring of 1920 free slots at 0x559450) shortens the time to a picture (the draw thread waits on the game's entries)
  but not the draw thread's own work. Next for 60: take work off core 1: the GS thread (core 3, 53% busy) and core 0
  (render 28% + skin 21%) have room; candidates are the draw thread's late stages (gs_stage_gif / stage_raw, the
  upload tokens' fingerprints tok_fp) handed to the GS thread, or the VIF parsing of the next entry done ahead.

## Build 241 (2026-12-03): the game thread's decompilation, from its profile

- r238d (the draw thread by line, 238g twin: its .text the same as 238c's, 03d6581b803a): ring_spin 17.1% (waiting
  for the game thread's next entry), then flat: vif_body 4.4, nv_strip_dir 3.6, ska_strip 2.7, qcopy_pf 2.4,
  mix_pf_step 1.8, lr_replay_ 1.8, UnpackCont 1.7, vif_strip_run_ 1.7, gs_stage_gif 1.6, GsVu1_Program 1.5.
- r238e (the game thread): Effect_UpdateBeamParticles 0x273320 6.5%, Skel_ApplyParentChainMatrices 0x262970 6.3%,
  F_001384f0 3.3, F_0013a1f0 3.2, Effect_UpdateLineParticles 0x274a60 2.5, CharacterWheelPoses2 0x136a60 2.0,
  F_00137b50 1.9, Model_SolveBoneChainIK 0x22b3d0 1.9, Stage_GetGroundHeight 0x1e7070 1.8, dma_kick 1.7,
  Model_CollectNodeFlagsRecursive 0x200900 1.5, hle_qcopy64 1.4, Effect_DrawBeamParticles 0x272d90 1.4.
- r238f (238c plain): 17.43 ms a drawn picture in the fights (r235a 18.00). r238b (IW_AB=sparse): on - off -0.48 ms
  (median -0.93, spread 0.35): the sparse samples kept. r240a: the Options' Vita Settings on the Vita (opened, the
  game's Screen page reached).
- runtime/hle_skel.c: Skel_ApplyParentChainMatrices native (with FUN_00262b00, FUN_00136060, FUN_0013cbb0 /
  FUN_0013cbd0): the chain walked once, done from the root in a loop, the matrix in NEON registers, every operation
  the recompiled code's own macros in its order. PC: IW_SKEL_CHECK=30000 (sk1, the fight): 30000 calls both ways,
  0 differed (the matrix, vf1 - vf7, the accumulator, f0 - f19, r2, r12 - r14). IW_NATIVE_SKEL=0: the recompiled code.

## Build 240 (2026-12-03): the Options' rows in the order Vita Settings, Controls, Sound, Save/Load

- Asked by the user. The game keeps its rows (cursor 0 Save/Load, 1 Controls, 2 Screen = Vita Settings, 3 Sound): what
  each does, its panel, its help line and its name's brightness stay keyed by them. Moved: each row's label (its drawn
  copy *node +0x60 / +0x64, node at state +0x18 + 4 * row: y 140 + 40 * the row shown), the highlight bar (node state
  +0x28, its two pieces' picture parts at *(node + 0x30) and 0x60 after: the game sets their y from the cursor as it
  brings the menu's tree up to date each picture, so it is moved just before the tree is drawn: Menu_TextureRenderFunc_
  0x1b87e0 hooked, the menu's root state +0x10 or the bar), and the cursor's steps (Menu_CursorStepWrapRange 0x2c7550
  hooked: from the row shown up / down, for the Options' page only). The page opens on Vita Settings: a DOWN given to the
  game once its page takes buttons (from Save/Load, now the last row, to the first: the game's own move, its panel,
  help line and sound). PC: opt7 (the four rows, the bar, the panel and the help line in step as the cursor moves).

## Build 239 (2026-12-03): the settings screen in the game's Options menu ("Vita Settings")

- Asked by the user: the port's settings as part of the game's own Options, as the Tenkaichi 3 Vita port has them.
  The Options' main page (state *(gp - 0x716c); rows Save/Load, Controls, Screen, Sound at +0x374; its input
  function at +0x340 is Options_MainMenuInput 0x2d1540 while the page takes buttons) has its third row, Screen, as
  "Vita Settings": CROSS there opens the settings screen (ux.c options_vita_row) instead of the game's Screen page
  (Brightness, Screen Display Mode, No Flicker Mode), which the settings screen's new "Game's Screen page" row opens
  (the screen closed, CROSS given to the game for 4 reads). Hold SELECT still opens it anywhere.
- The name and the help line drawn by tools/replace/vitasettings.py (runtime/upload_replace_vs.h): "Vita Settings" in
  the list and the panel title (Nunito Black in the game's red lettering, the band of rows "Screen" had, all ours),
  "Settings for the PS Vita: / the menus, the HUD, / extras and cheats." (Liberation Sans fitted to the help
  lettering). upload_replace.c now applies every edit of a picture in turn (controls.py's then these). PC: opt3 (the
  flow: opened, the game's page reached), opt4 (IW_REPLACE_CHECK: the four pictures "as made"; the captures).
- The Vita turned off during r238a (the log ends in the fight at 158 s, nothing wrong in it); r238f queued again.

## Build 238 (2026-12-03): extras and cheats in the settings screen (Grognougnou's codes)

- Asked by the user (grognougnou.com's codes for Infinite World and Budokai 3, "everything that could serve as an
  improvement", each switched in the options as the Tenkaichi 3 Vita port has them). His USA file (E90DC5C9.pnach,
  SLUS-21842) made into runtime/cheats.c: Aura Burst glow off; destroyed stages (Namek, Island, City, Rocky Desert);
  hidden characters as seven costumes; the missions' clock stopped (his one instruction code, 0x2f3a6c, is a hook of
  GroundMinigameTimer 0x2f39d0 instead: config/hle.txt, the time gone by kept); and for each player health
  (infinite / one hit KOs / up to 7 bars), ki (infinite / none / never drains), fatigue (never / after a hit),
  Ultimate Body, speed (1.5 / 2 / 2.5) and unlimited fusion / Aura Burst time. Not taken: his widescreen (wide.c's
  own) and unlock (Unlock All) codes. The Budokai 3 file is kept for that port (scratch tools tarball, cheats/).
- Words written each step while on (the fighters' only in a fight); settings words put back when switched off; the
  game's tables kept from the first write and put back. The speed only replaces the game's 1.0 (its 0 while it holds a
  fighter still is left alone), and is put back to 1.0 only where the port wrote it.
- His player 2 fatigue code wrote 0x5327cc, the gauge's most (1000.0); the gauge is at +0x18 for both players
  (IW_CHEAT_PROBE=1 on the PC: the gauge rising with the hits and falling slowly; ch1, ch3).
- The settings screen is a list now: DISPLAY / EXTRAS / CHEATS: PLAYER 1 / PLAYER 2, 11 lines at a time, scrolling,
  a choice not at the game's own shown in yellow; 800 x 440. settings.txt keeps them by word (p1_health=infinite...).

## Build 237 (2026-12-03): the 4:3 menus' border as the Tenkaichi 3 ports have it

- Asked by the user: z3xox's gold border from the PC Tenkaichi3Decomp (port/assets/bars: trim.png 34 x 720 along the
  picture, fill.png 126 x 720 the panel; AGPL-3.0, credited in the new README.md), the player's own trim.png /
  fill.png in ux0:data/iw/bars (or ux0:data/iw), either alone. runtime/bars.c decodes them (stb_image 2.34, PNG
  only), lays them over black by their alpha and resamples them on the CPU to the screen's pixels (26 x 544 and
  91 x 544 on the Vita), once; gs_gles.c draws them texel for texel at whole pixels (the sides: the pixels whose centres
  the picture's draw leaves out), mirrored on the right. The blurred border (four GPU passes a picture) is gone.
- PC: bd237 (the gold), bd237b (a made-up trim, a broken fill: the built-in fill instead, logged).
- r234f (IW_AB=l2pf): on - off -0.14 ms a drawn picture (spread 0.19); r234g (gqpf): +0.30 (spread 0.26): both noise,
  left as they are. r234h (IW_RES=1): the render thread's time a list in the fights 8.95 ms against 10.5-12.2 at the
  full size, the draw thread no faster (19.8-20.3 ms): the GPU's fill is not what holds the fights at 30.
- Queued (on 238c, which has all of 237 and the extras off): r238a (plain), r238b (IW_AB=sparse), r238c
  (IW_MENUS=border, the border's captures). Vita3K (v238-1): the gold sides drawn at the title with IW_MENUS=border.
- r235a (plain 235c): the draw thread 18.00 ms a drawn picture in the fights' periods (31). r235b (IW_AB=upld):
  on - off -0.69 ms (median -0.54, spread 0.20): the deferred uploads earn their keep, left on.

## Build 236 (2026-12-03): the samples sparse once a piece or a picture has been the same 30 times

- The draw thread's two samplers of the game's memory, nvs_check (the still pieces: the stage's streams) and tok_hash
  (the upload tokens: the materials' pictures), took a 32-byte block every 256 bytes each picture; their loads'
  misses were 2.3% and 3.4% of the draw thread's samples (r230e). Once a piece or a picture came out the same 30
  times in a row, it is sampled sparsely (a block every 2 KB and the last 32 bytes) fifteen times in sixteen, in
  full the sixteenth; a sparse sample that differs falls back to the full one at once. What the game writes there (a
  stage or a character read in) changes far more than one block in 64; a change that sparse is seen at the next full
  sample (half a second at most). Uploads under 4 KB in full always. IW_AB=sparse (the third mask's bit 25): in full
  by turns. The report: "samples: still pieces' ... in full, ... sparse ...; uploads' ... in full, ... sparse".
- PC: dq3 replayed, the 58 pictures the same as 234's; a picture's uploads 21 sampled in full, 18 sparse (averaged
  over the replay; past its 30th picture nearly every upload of 4 KB or more).
- 234's prefetch rounds: dqpf (r234e, the draw queue's read-ahead) +0.14 ms (0.21): nothing either way, kept.

## Build 235 (2026-12-03): the VIF read-aheads off (1.1 ms a drawn picture); the still pieces sampled once a picture

- The prefetches' A/B by pictures on 234c (IW_AB_PIC=1, the Rocky Area's fight, abpic.py; "on - off" a drawn
  picture, the mean's spread): vifpf (r234b, every VIF data read-ahead in gs_core.c) +1.11 ms (0.21, 38 periods):
  they cost more than they gave: since the native strips most of a fight's vertices are not read by the draw thread
  (the still region's, the arena's), and the A9's few line fills taken by the PLDs held up the loads it does make.
  Off by default now (IW_VIF_PREFETCH=1: on). mixpf (r234c, the mixed entries' pieces' heads) -0.26 (0.18): kept.
- nvs_check: a still piece walked again in the same picture takes the sample of its first walk (s_dst's gen); only
  a piece already still (a buffer written again between two kicks of one picture is sampled each time);
  IW_AB=picmemo by turns; the report's "still pieces' samples" line. The same memo for the upload tokens was tried
  and dropped: dq3's ~39 sampled uploads a picture are all from different places.
- PC: dq3 replayed, the 58 pictures the same as 234's.

## Build 234 (2026-12-03): the settings screen's closing press kept from the game

- r233a (233c, the test card mcu's save loaded with Load Game: "getdir -> 5" now, Unlock All on then off from the
  settings screen): the save loaded; "every capsule (1372) owned, 9999999 Zenni (... slots 1)"; off: "put back
  (slots 1)". But SELECT, which closed the screen, reached the game as it was let go (a press, to ux_pad, once the
  screen was down): character select's Guide opened (the captures; the PC's unl2 the same). Now the buttons held as
  the screen closes are kept from the game until let go (ux.c s_ov_swallow; CIRCLE too, character select's back).
  PC (unl3): closed, no Guide.
- r234a (234c, as r233a): the save loaded, Unlock All on (1372 capsules, the roster full in the captures) and off
  from the screen; closed with SELECT: no Guide. r233b (233c, the Rocky Area fight): 18.6-21.4 ms a drawn picture.

## Build 233 (2026-12-03): Load Game on the Vita (the memory card's folder listing)

- r232d (232c, a test card mcu with a save r232c made, Load Game with Unlock All): CROSS on Load Game did nothing,
  again and again; the log: "mc: getdir /BASLUS-21842DBZIW/* -> 3" each press, where the PC lists 5. A PS2 card's
  folder lists "." and ".." first (the PC's readdir has them); the Vita's (sceIoDread) has neither, and the game
  found its folder short of two entries and did not load. mc.c's hle_sceMcGetDir now gives "." and ".." first below
  the card's root itself, readdir's own left out (the PC: the same 5). Every save on the Vita's own cards was
  affected (Load Game; the boot's check of the card too), not only the tests'.
- r232b (IW_MENUS=border, the settings screen in the fight): character select 4:3 with the border on the Vita; the
  screen opened twice in the fight, the HUD to the middle (captured) and back; the fight's pictures 20.3-21.3 ms.
  r232c: a save made on the test card mcu.

## Build 232 (2026-12-03): the port's settings: the menus in 4:3 (a border or black bars), the fight's HUD unstretched, Unlock All, a settings screen

- runtime/ux.c (new): ux0:data/iw/settings.txt (menus=stretched|border|black, hud=edges|middle|stretched,
  unlock_all=0|1; read by every build, the play builds too; IW_MENUS / IW_HUD / IW_UNLOCK_ALL override for tests).
- The settings screen: SELECT held 0.7 s, anywhere (a shorter press goes to the game on its release: IW's menus use
  SELECT for their Guide); drawn by the port over the picture (gs_gles.c overlay_draw: an 800 x 304 picture made on
  the game thread when it changes, the PSPSDK 8 x 8 font doubled, runtime/ux_font.h); while up the game gets no
  buttons and the sticks at rest; Up/Down a row, Left/Right a change (the menus and the HUD at once), Unlock All waits
  for CROSS; SELECT or CIRCLE closes it and writes the file. PC (ux3): opened in a fight, HUD to middle and back.
- The fight's HUD: the game's 2D goes through its immediate-mode batches (0x131350 / 0x130d80 begin: DMA tag, GIF tag,
  A+D writes; 0x132310 ends: config/hle.txt hle_prim2d_end on all 168 calls). In Battle_HudDrawAll 0x2562a0 and
  Battle_TimerDrawSprites 0x2428b0 (hle_hud_draw / hle_timer_draw) and in the fight's popup tasks (the hit and damage
  counters, the moves' names, the icons: 0x244e80 .. 0x246de0, tasks.c's task_call -> ux_task_start) each batch's XYZ
  X is narrowed by 725.3 / 960 as it ends, about the screen's left or right edge by the half it is in (hud=edges) or
  its middle (the timer; hud=middle); batches 3/4 of the screen wide or more left alone. The screen is 512 wide in
  the fights (gp-0x75bc; the fills span 1792..2304 in GS units). PC: the timer's circle round again, the panels at the
  edges; the other 2D in a fight (the stage's flares Stage_DrawHookC, the fades, the end banners) untouched
  (IW_UX_STATS=1: the fight's other batches by task in the log).
- The menus in 4:3 (menus=border / black): outside a fight and a Dragon Mission field (pad_dm_field) the picture is
  shown 725 wide in the middle; the projection 4:3 (wide.c: hle_screen_matrix, and the cameras' set-ups 0x12ac30 /
  0x12b360 hle_cam_set: a camera keeps its own copy of the projection's parameters, built when it was made, so its
  factor and width scale (+0x10, +0) are set to the current mode each step; character select's models keep their
  shape); the films stay full width. The border: the picture blurred (4 x 4 box to 160 x 112, 2 x 2 to 80 x 56, a
  9-tap Gaussian each way) and darkened at the sides, a thin grey line along the picture's edges. PC (ux2, ux3): the
  title, the menus and character select 4:3 with the border; the fight 16:9 from its first projection.
- Unlock All: IW's unlocks are capsules (a byte each: 0xe0 owned; the fighters, stages and costumes too), in the
  progress 0x5c0c90 (+0xc4, 0x580 bytes; Zenni +0xbc) and the memory card slots' saves 0x5cb090 + 0x4320 * slot
  (+0x671, Zenni +0xbf4; the character select's and the shop's checks read these). While on and a save is loaded
  (a slot's save the same as the progress's), twice a second outside fights every capsule is owned and the Zenni
  9,999,999; first the save's own capsules and Zenni go to unlock-backup.bin; off puts them back from it.
- Smaller: model_slide_wide (character select's slide) only with a 16:9 picture; config/hle.txt five entries.
- Vita3K (v232-1, IW_MENUS=border): the title, the menus and character select 4:3 with the border (its blur passes
  in vitaGL's FBOs), no error. The Vita, r232a (232c, the Rocky Area, the defaults: settings.txt not there): the
  draw thread 19.3-21.5 ms a drawn picture in the fight (as 230's 20.3-20.7); the captures: the panels at the
  edges in their shape, the timer round, the counters and the moves' names narrowed at their sides.

## Asked for next (the user, 2026-12-03, after the 230 rounds' analysis)

- Menus: a choice of stretched (the default: as now), 4:3 with a border, 4:3 with black bars, as the PC version of
  Tenkaichi3Decomp's UI tab (Menus in 4:3, Side bars: Border / black). Needs: a "menu or gameplay" signal (the
  game's task: BattleMain 0x20d100 is a fight; tasks.c's menu pacing knows menus), the projection's widening off
  while a menu is up in 4:3 (wide.c), present at 725 x 544 in the middle (plat_vita.c 757), the sides black or a
  border. IW (PS2) has no border art of its own and no game file may ship: a border made at run time (the menu's
  own picture's edges, blurred and darkened, a thin line) unless the user supplies art.
- The fight's HUD (health bars, gauges, timer) not stretched in 16:9: its 2D draws (screen pixels, not through the
  projection) narrowed by 3/4, as the PC version's HUD Style (in the middle as in 4:3; or at the edges, each element
  kept to its side). Needs the 2D draws told apart (the sprite queue, re/spriteq.c; Sprite_BuildDrawEntry 0x1b25e0,
  SprAnim_DrawAtTime 0x1b7520) and their X narrowed at the GIF packets or the GL draw.
- Unlock All, as the BT3 Vita port's (src/menu/menu_x_c.c: Save_UnlockAll and the most Zenni, given to each save
  loaded while on; the save copied aside first; off gives the save's own unlocks back from the copy). IW:
  Char_BuildUnlockMasks 0x2db4d0, Capsule_UpdateUnlockFlags 0x2aaf00, MemCard_ReadSlotSaveData 0x2b2800,
  MemCard_ConfirmSave_BuildData 0x2b4510: the save's unlock flags to be decompiled.
- The settings in game: IW has only env.txt (IW_WIDE ...); a SELECT overlay drawn by the port (its own font, no
  game file), the settings kept in ux0:data/iw/settings.txt.

## Build 231 (2026-12-03): a freeze at a fight's end fixed (the deferred chains' jobs)

- r229g (229c, the island) froze ~190 s in: the pictures the same from 200 s, the log's reports with 0 pictures,
  "ee thread, sampled: the mirror 100%" (gs_dq_shadow), the game's core 67%, the draw and GS threads waiting, no
  interrupts taken; WATCH "task 0020d100" (BattleMain), "where 1" (PERF_GS: gs_dq_shadow_body's walk of the entries,
  not its waits for the draw thread); just before, one period at 49 pictures a second (the fight's end) and 7 disc
  reads. The cause (gs.c, build 219's deferred chains): a job's states 1 queued, 2 walked, 3 walked through, 0 free
  (the draw thread's defer_process sets 0 once it has worked it); the game thread's dj_shadow (the mirror) called
  dj_finish, which, when the job was not 1, spun until it saw 3; a draw thread that had taken the job itself set 3,
  worked it and set 0 while the game slept between its spins (20 us after 20000), and the game then spun forever on a
  free slot (only the game reuses slots), the draw thread out of work. Now dj_finish ends on 0 too (-1: dj_shadow has
  nothing to copy, the draw thread through it); "the mirror's waits ended on a freed job N so far" in the models'
  chains' report. WATCH also gives g_ee_where (rt.h EEW_: 9 the mirror).

## Build 230 (2026-12-02): the Vita's samples by line; the samples' loads asked for ahead; the pieces counted

- The Vita's profiles by line: an ELF with -g whose .text is byte for byte the profiled build's (the build folder
  copied, the runtime objects made again with VITA_EXTRA+=-g from that build's sources, relinked: build/vita-228g's
  .text md5 5e77d7ccd390 = 228c's, vita-229g's 551e9bb82ca0 = 229c's) and tools/prof/iwprof_lines.py (llvm-symbolizer
  --inlining: by the innermost function, the line, the outermost). r228j (the Rocky Area, 12 s, the draw thread's
  6755 samples): ring_spin 17.1% (gs.c:448, the draw thread spinning for the game's next entry), nvs_check 4.3%
  (4.2% on the line calling nvs_fp: its samples' loads, each a miss the next waited behind), vif_body 4.3%,
  vif_prefetch 3.7% (2.3% on the prefetches themselves: 32 a batch at 1 KB), ska_strip 2.9%, nv_strip_dir 3.0%,
  tok_fp 2.7% (2.6% on its loads), mix_pf_step 2.4% (1.9% reading the next segment's head, a line the game thread
  wrote), UnpackCont 2.0%, lr_replay_ 1.6%, gif_scan 1.6%, gs_stage_gif 1.6%, vif_strip_run_ 1.6%, qcopy_pf 1.5%,
  vif_idiom 1.4%, GsVu1_Program 1.2%, nvs_find_ 1.2%, sr_note_replayed 1.1%, hash_blocks / blk_upload 0.9% each.
- The game's thread at 60 (229's logs, the Rocky Area: "decimation:"): 60 steps a second, every other drawn
  (undrawn "because the draw thread was busy"); a drawn step 16.8 ms (its tasks 14.3, the EE idle 1.4), an undrawn
  one 16.6 (tasks 3.6, idle 12.0): the drawing's tasks ~10.7 ms of a drawn step on the game's core. At 60 every step
  drawn: ~16.5 ms, at the edge: the game thread's drawing work (the node walks, the matrices, the packets, the DMA
  kicks) needs cutting too, beside the draw thread's 21 ms.
- The game thread's drawn step in the ARM model of 228 (hbuild/arm-228 -g; scratchpad armg228.sh: armgame.sh ADDRS=1
  1200:16 1 IW_SKIN_PAR=1 IW_SKIN_ASYNC=1, 5 drawn steps): 1.85 M instructions, 7.8 ms modelled. The renderer's share
  ~2.9 ms: hle_mesh.c's native (the mesh packets) 0.99 (1.86 K L2 misses a step), F_0013a1f0 (the characters' node
  walk) 0.33, F_001384f0 0.23 (25 instructions, called per node), the skinning's chain 0.22, F_001324a0 0.22,
  F_00139dc0 (the stage's walk) 0.18, hle_qcopy64 0.16, dma_kick 0.14, F_00137b50 0.13, F_001413b0 (the texture
  lookup) 0.125, __wrap_F_0013b760 0.11, F_0013ae40 0.09; then the poses and bones (CharacterWheelPoses2 0.17,
  Skel_ApplyParentChainMatrices 0.15), collision (Coll_RayTriangleIntersect 0.11, Coll_SegmentVsStageCollect 0.11).
  The walks and their helpers are the game's unoptimized code (every value through the stack frame): native
  replacements as 220's packets (checked both ways on the PC) are the game thread's decompilation targets, first
  F_001384f0, then the walks F_0013a1f0 / F_00139dc0 / F_00138d30 and F_00137b50 / F_0013ae40.
  In the model the packets' worst line is hle_mesh.c's copy of the 30 constants into the packet buffer (4.35% of the
  step): store misses the model counts in full (the A9's stores go through its store buffer to the L2: maybe less on
  the Vita). r230g (queued): the game thread's core 12 s from 100 s, to map by line with 230's -g twin before
  choosing.
- nvs_fp (the still pieces' samples) and tok_fp (the uploads'): the samples asked for ahead (nvs_fp: the first eight
  at once, then eight on; tok_fp, which asked eight on already: its first eight too). IW_FP_PF=0: nvs_fp's not;
  IW_AB=fppf (the third mask's bit 23): neither, by turns.
- mix_pf_step: the entry's buffer asked for 256 and 512 bytes on (IW_AB=mixseq, bit 22: not, by turns).
- The Vita's 230 rounds (each with IW_REBOOT=1, the Rocky Area unless said; abpic.py): fppf (r230c) on - off -0.44 ms
  a drawn picture (median -0.45, the mean's spread 0.24, 33 periods): the samples' prefetches pay, kept; mixseq
  (r230b) +0.05 (0.30): nothing either way, kept (harmless); pfhalf (r230a) the half distance 0.35 faster (0.32):
  within the noise, the distance left at 1 KB. The exact draw time a drawn picture in the fights: the Rocky Area
  20.3-20.7 (r230a-c; r230e with the profiler 20.6, r230f with IW_PIECE_STAT 21.5), the Time Chamber 19.0 (r229h),
  the Plains 18.3 (r229i). r230f's "pieces:" on the Vita: 89.6-91.1% of a fight picture's ~3550 VU1 calls in ~455
  referenced pieces the picture before had too, ~750 new pieces (as the PC's).
- r230e (the draw thread by line, 230's -g twin): ring_spin 9.9% + rt_now_us 7.2% (its clock reads: the same 17% of
  waiting as r228j's ring_spin alone), vif_body 4.8, vif_prefetch 3.9, tok_fp 3.4, ska_strip 2.9, nv_strip_dir 2.7,
  nvs_fp 2.3 (r228j's line 4.2), gs_stage_gif 2.1, qcopy_pf 1.9, UnpackCont 1.8, mix_pf_step 1.7 (its head's read
  1.9 -> 0.5), vif_strip_run_ 1.7, gif_scan 1.7, vif_idiom 1.6, lr_replay_ 1.5.
- r230g (the game thread by line): 48% of its core; by its own code the renderer's ~30%: F_0013a1f0 5.3%, hle_mesh_pk
  3.7, dma_kick 3.3, F_00137b50 2.8, hle_qcopy64 2.4, F_001384f0 2.1, F_001324a0 2.1, chain 1.7, F_001413b0 1.5,
  gs_vif1_mix_tag 1.4, F_0013ae40 1.4; then the fight's own (F_00274a60 2.3, live_scan_body 2.1, F_00273320 1.6,
  collision, animation): flat, the native replacements pay in pieces.
- The ARM model of 230 (hbuild/arm-230, armbench ADDRS=1, dq3): 4.33 M instructions, 20.9 ms a picture (228: 4.31 M,
  21.0): the model counts a prefetched line's miss at the prefetch, so it cannot show the misses overlapping; the
  Vita's A/B by pictures (r230a-c) decides.
- re/ (the earlier decompiles: sound, AFS, the HUD, the sprite queue, the shadow, the mesh packets) and
  pgo/iw-mix225w / iw-mix226w.profdata (226-230's builds' profile) were never tracked: now in the repository.
- IW_AB=pfhalf (bit 21): vif_prefetch half as far (512 bytes), by turns.
- IW_AB_PIC=1 now flips a first-mask A/B by pictures too (e.g. IW_AB=mixpf), not only the third mask's.
- IW_PIECE_STAT=1 (above, the renderer's plan 3a): the "pieces:" line.
- PC: the dq3 GS stream the same as 228's (180 pictures); dq3 with the GL drawing and the arena: the same 58 pictures.

## Build 229 (2026-12-02): the draw thread's time a picture measured exactly; the A/B by pictures

- The perf line's "draw thread busy" times one queue entry in 64 and multiplies by 64 (gs.c draw_thread), and the
  entries' costs are anything from a few us to a mesh's whole chunk: the 1-second periods' draw ms swung 12-32 within
  a fight (228's rounds), more than any feature's effect. Now kernel.c's "draw:" line each period: the drawn pictures'
  own draw time (from the last drawn picture's end to this one's, the waits for work left out: what g_draw_pic_us
  already measured for tasks.c's pace, not reported), a mean over the period's drawn pictures.
- IW_AB_PIC=1 with a third-mask IW_AB (gs_vu1.c ab_pic, gs.c g_ab_pic_bit3): the feature flipped by the draw thread
  at each drawn picture instead of each period, each half's draw time kept apart: "[A/B by pictures: on X ms (n), off
  Y ms (n)]". Neighbouring pictures are nearly alike, so the scene's own swing mostly cancels. For the draw thread's
  features (the render thread's, hoistp / zbias / ixr, read a list after: their GPU / render figures stay mixed).
  PC (host, the Rocky Area, IW_AB=srep): the halves split the pictures evenly (42 / 41, 55 / 56).
- The ARM model of 228 (hbuild/arm-228, -g; armbench ADDRS=1, armlines): 4.31 M instructions, 21.0 ms a picture;
  25% in glibc's memcpy (no symbols: the harness's copies of the recording among them; the Vita's memcpy < 1%),
  qcopy_pf (the unpacks' copies into VU memory) 8%, gif_scan 5.3%, vif_body 3.8%, NativeLean 3.8%, vif_idiom
  3.5%, vif_prefetch 2.9%, tok_fp 2.7%, vif_strip_run_ 2.6%.
- The Vita's 229 rounds (each with IW_REBOOT=1; scratchpad abpic.py: the fight periods' "draw:" halves, the period's
  pictures/s 20-35, both halves >= 5 pictures): the Rocky Area's fight ~21 ms a drawn picture exactly (r229a 21.06,
  r229b 22.91 with the still region off half the time). r229a srep: on - off -0.44 ms (median -0.64, the mean's
  spread 0.24; 41 periods); r229b nvstill: -3.50 ms (median -3.63, 0.26). r228j (228c, the draw thread's core 12 s
  from 100 s, 9069 samples): draw 74.5% of the core, GsRef_Vif1 13.6%, ring_next 13.2% (waiting), gs_stage_gif
  6.0%, GsVu1_UnpackCont 5.9%, nv_strip_put 3.6%, nvs_check 3.4%, mix_process 3.0%, GsVu1_Program 2.6%,
  SceLibKernel 2.2%, lr_replay_ 2.1%: as the 4 s captures.
  The rest (on - off, a drawn picture, the fight periods' mean; median; the mean's spread): r229c lrep -0.80 (-1.14,
  0.18), r229d stagef -4.90 (-5.44, 0.42), r229e idiom -0.55 (-0.87, 0.32), r229f nvlean -3.17 (-3.42, 0.21). Every
  feature pays; the native programs the most (the stage's own 4.9 ms): the native renderer's way below. r228k (the
  demo, 228c): 58.9-59.9 pictures a second. No crash dumps; no freezes with a reboot before each round.
- The way on (the user, 2026-12-02: decompile as much of the game as needed for full speed): the game's own code is
  not the gate (the game thread ~half its core); the PS2 way of drawing is: the game builds VIF / VU1 / GS chains and
  three threads translate them (draw ~19 ms, GS, render). The renderer decompiled and drawn natively:
  1. Done: /root/gusa, a Ghidra project of the USA executable (SLUS_218.42, the EE extension r5900:LE:32:default,
     headless: 118 s), 6399 of the Rage-lab names put on it (ghidra/ApplyNames.java from
     /root/iwusa/iw_funcs_usa.csv; the PAL project /root/gproj has the same code addresses below 0x1fc448, other
     data addresses: pal2usa.map). re/usa/model_render.c: 0x132000-0x13c000 decompiled (115 functions, USA
     addresses; ghidra/DecompRange.java -readOnly).
  2. The model renderer: Battle_DrawAllCharacters -> Model_DrawWithFogPasses -> FUN_00138900 per character
     (FUN_00138d30 / FUN_0013a1f0 walk the node tree from the model's +0x14 with the nodes' matrices at param+8),
     the stage Stage_DrawHookD -> Task_DrawAnimModelB -> FUN_00138830 (FUN_00139dc0's walk); each mesh's packet by
     FUN_001327f0 (native since 220, hle_mesh.c): its 30 constant quadwords (0x485700: matrices, lights), one or two
     20-quadword headers (GIF tags, the lights' colours, the texture's registers), the program's tag, then CALLs of
     the material's, the textures' and the strips' chains, which lie in the model's data (their layout the model's;
     the fighters' vertices rewritten by the skinning each step, the stage's not); the walk's chain sent by
     FUN_0013b760(0,1,1,1,chain,...).
  3. Next: a mesh's strips chain drawn from a record (the draw thread): at the CALL of a chain seen before (its
     address, its VIF codes' sample unchanged, its model not loaded again), its native blocks given from the record
     with this step's constants (native_consts from VU memory after the header's unpacks) and its vertices where
     they are (the still region, the skinned strips' arena), the VU's registers left as the walk leaves them; no
     per-batch walk (~3400 batches a fight picture, ~85% the fighters'). The model loader decompiled for when a
     model's data is loaded / freed (the records dropped).
  3a. Measured (build 230's IW_PIECE_STAT=1, gs.c mix_process: per picture the referenced pieces' (address, size) in
     two tables by turns, each piece's walk's VU1 calls by whether the picture before had it; kernel.c's "pieces:"
     line). PC, the Rocky Area's fight (hf/pst1): of a drawn picture's 2100-3800 VU1 calls 87.4-92.5% in ~240-520
     referenced pieces the picture before had too (~6.6 calls a piece), 7.5-12.6% in ~370-870 new ones (~1.4 calls
     a piece: the step's own pieces), none in the copied entries (the packet buffer's headers carry no MSCAL). So a
     record a piece (address, size), across pictures, covers ~90% of the batches.
     The record's design: (a) the piece's entry state as its key's other half: the VU1 program loaded, the VIF's
     STCYCL / MODE / MASK / ROW / COL, BASE / OFFSET / TOPS (the double buffer's side), the native kind switches;
     (b) its walk's outputs as the lean runs' records (s_lr's LrRec: a strip's count, place in the piece, the end of
     its codes) plus each batch's native head made again from VU memory (the step's constants, unpacked by the header
     pieces before it), the vertices read where they lie (the still region, the arena with its stamps: the fighters'
     rewritten in place each step, the same address and size); (c) the state it leaves (the VIF's registers, TOPS,
     ITOP, the VU memory the walk wrote that the next pieces read: the native kinds write none but the double
     buffer's side); (d) replay only when the piece's VIF codes' sample (the record's code positions) is unchanged,
     else walk and record again; a piece with anything not native (an interpreted program's GIF output, an upload)
     never recorded. Checked on the PC as the still replay was: the dq3 pictures and the GS stream the same.
  3b. What a piece's record would save, from the interpreter (gs_core.c): a strips piece is NOPs, an UNPACK V4-32 and
     MSCNT through GsVu1_UnpackCont, then vif_strip_run_'s loop of GsVu1_NativeLean (one a batch); the walk a record
     would skip is that loop's decode and checks (the ARM model of 228: vif_strip_run_ 2.6%, part of vif_body's 3.8%:
     ~0.6 ms), not worth a build alone. The model's bigger shares: the step's own header pieces 22% (vif_idiom 3.5,
     qcopy_pf 8: the constants' and headers' unpacks into VU memory, gif_scan 5.3: their DIRECT GIF, tok_fp 2.7 +
     hash_blocks 1.6 + blk_upload 1.0: the materials' texture uploads' fingerprints); the native per-strip work on
     the Vita (r228j): nv_strip_put 3.6, nvs_check 3.4, lr_replay_ 2.1, nvs_find 0.9, rec_match 0.8, lr_after 0.6,
     lean_from_hint 0.5: ~13% of the core (~4 ms a picture). A fight's picture: ~3300 batches in ~430 native blocks
     (~7.6 a block; r229a's "native:" 98 K batches / 13 K blocks a second): the GPU's draws are already a run each.
  3c. So the next: a native block's record across pictures. A block whose strips are those of the last picture's
     same block (the same piece, its code words the same, the same places in GPU memory: the still region's slots;
     the arena's places but for the copy's base) is sent as "record R's strips, these constants" (no strips put, no
     nvs_check / nvs_find a strip); the GS thread keeps R's index list in GPU memory (a pool of its own beside the
     index ring) and draws it again (no ix_seq). The stage first (the still region: fixed places); then the
     fighters (the arena's four copies: the indices against the copy's base, the attributes' offsets per draw).
  4. Then the fighters' skinning on the GPU (bone matrices in the vertex program) instead of the helper's skinning
     and the arena's copies.
  Each step checked on the PC against the walk (pictures and GS streams), as 220's packets were.

## Build 228 (2026-12-02): the projected texture native; the still pieces' strips across pictures; the arena's every vertex

- The Vita's 228 rounds (r228a-h; r228i not run: the Vita gone): the fight periods (20-35 pictures a second) all at
  30 pictures a second; the draw thread a picture (its busy share over the pictures, the periods' median): the
  Rocky Area 19.3 ms (r228a; r227a 21.7), the island 19.7 (r228c; r227b 22.4), 22.1 (r228d, with the profiler),
  the Time Chamber 18.1 (r228f), the Plains 18.3 (r228h). The arena's check on the Vita: r228b 77-600 strips a
  second past the three in the periods with super attacks (227 drew those stale); the screenshots' fighters whole.
  - The A/B rounds: the log no longer says which half a period is in (gs_vu1.c's ab_was unused): the mask flips at
    each vu1 report, period k on when k is odd (scratchpad abpar.py; checked against r228b's still-pieces line, 50
    of 52). The periods' draw ms swing 12-32 within a fight, so ~1 ms is noise: srep (r228b) 18.7 on / 20.1 off
    (adjacent pairs' mean +1.7 the other way), hoistp (r228e) 18.3 / 21.4 with the GPU 17.1 / 16.2 ms a list,
    stagef on the Time Chamber (r228f) 18.1 / 18.1. Nothing decided by these; a steadier measure is needed (the
    draw thread's own ms a drawn picture, timed, not the busy share).
  - The draw thread's profiles (psp2prof, core 1, 4 s at 120 s): r228a (the Rocky Area) GsRef_Vif1 15.1%, ring_next
    13.2% (waiting), GsVu1_UnpackCont 6.4%, gs_stage_gif 6.3%, nv_strip_put 3.9%, nvs_check 3.6%, mix_process
    3.1% (the queue's mixed entries walked: the VIF data, not sound), GsVu1_Program 2.7%, lr_replay_ 2.3%;
    r228d (the island) the same order: 16.9 / 11.3 / 7.0 / 5.8 / 4.3 / 3.9 / 3.5 / 2.5 / 1.8. The VIF walk and its
    unpacks and stages are the draw thread's next ~30%.
  - r228g (the island, the GPU in 12 chunks a list): ~1 ms a chunk of 18-38 draws whatever its draws (the scene
    switches the chunks make), so the chunks say the scenes' cost, not the draws'; unchunked fight lists 14-17 ms.
  - The Vita froze twice (16:11 and 18:39), each ~1.5 minutes after a round's game was closed normally, during the
    next round's checks (ux0:data listed, then ur0:data timed out / "No route to host"); no crash dump either time;
    the agent then holds an uncertain command until it is restarted and recovered (iwtest.sh's recover does not
    clear it). Rounds after such a freeze run without their settings: a stop file in the queue keeps them.

- The Vita's 227 rounds so far: r227a (the Rocky Area's fight sequence, the draw thread's core): 30 pictures a second,
  the draw thread 21-23 ms a picture; its profile without the stage program's fast path now (vd_15b82280 0.4%):
  ring_next 16.4% (idle), GsRef_Vif1 15.0%, gs_stage_gif 7.0%, GsVu1_UnpackCont 6.7%, nv_strip_put 3.5%, nvs_check
  3.2%, mix_process 3.2%, GsVu1_Program 2.5%, rec_match 1.4%, nvs_find 1.4%. r227c (IW_AB=stagef): the draw thread
  20.4-22.7 ms a picture with the native kinds 6 / 7, 25.0-27.8 without: ~4.5 ms. r227b (the island, core 0): the
  profile mostly the fight's end (KO) and its kernel side swollen by the sampler itself (the timer thread 32% with
  psp2prof on core 0, 6% without); the render thread 62% busy at 30 pictures a second, 580-690 draws a list; the GPU
  12.7-15.9 ms a hoisted list. r227d: no data (the Vita's agent had an uncertain command pending: the settings not
  sent); queued again as r227k.
- r227c's screenshot of a super attack's close-up (cap26) and the user, watching: a fighter's geometry glitchy
  (shards, a sliver past the face). The characters' strips come from the skinned strips' arena (218) when the step's
  skinning stamped the strip's first, middle and last vertices; a vertex between them that this step's skinning did not
  write is drawn from the copy's older contents (four steps back) while the guest's memory has the newest. Fix
  (gs_vu1.c ska_strip; IW_SKA_ALL=0: the three as before): every vertex's stamp looked at; a strip with one not written
  is copied from the guest's memory as before (the report: "of them only past the first, middle and last vertices").
  PC (the Rocky Area's fight sequence, IW_SKIN_PAR=1 IW_SKIN_ASYNC=1 IW_SKA_CHECK=1 IW_ARENA_HOST=1; the PC's arena
  is only used with the skinning's helper on): IW_SKA_ALL=0 (skp3x) 455 of 320 K references unlike the guest's (the
  stamps logged: runs of middle vertices from older steps, the three current); 228's default (skp3fix, 420 s)
  1.22 M references, none unlike; 28-54 strips a second caught past the three in the periods with super attacks.
- Native kind 8 (hv_block.h NV_PROJ, k_vs_nat NATK 8, u_l0-u_l3): 97a70143, a texture projected on the stage (the
  island, the Tournament: the stage's ground drawn again with the players' shadows on it): s t q VF5-8 times the
  position, the colour M73, the fog byte 1 (the program's FTOI4 of w times 1 / w). PC check (pj2chk, the attract
  demo's stage that has it): 17.8 K kind-8 batches, the positions, s t q and colours the same; the fog byte 1 against
  the fast path's 0 for ~1 vertex in 3 (w times 1 / w rounding just under 1). The sweep in Vita3K (the Vita's compiler):
  kinds 3, 6, 7, 8 with fragment programs 019 / 0d9, all built (kind 8: 36-40 vertex instructions).
- The still pieces' strips recorded across pictures (gs_vu1.c s_sr, sr_note_replayed, lr_after, lr_replay_; IW_NV_SREPLAY=0
  / IW_AB=srep, the third mask's bit 20): see the comment above sr_on. PC (dq3's recorded fight with the GL drawing,
  IW_ARENA_HOST=1, 58 pictures shot): the same pictures bit for bit on and off; on, 760 more strips drawn from the
  still region (22771 -> 23531) and the later passes' records 64221 -> 63749 strips (the still pieces' runs taken
  first). The dqplay summary now prints the still pieces' totals and why a still strip is not followed by its
  record (g_sr_why, after 228's Vita build): dq3 9507 strips (67 K vertices, 164 a picture) taken from records in
  1136 runs, 288 recorded; not followed: 25 the last of their run, 17 the replay's checks, 8 a recording open, 280
  never recorded (put in the still region where no record was made), 0 unlike.
- The PC's replay with the GL drawing and the arena (IW_DQPLAY + IW_ARENA_HOST=1) needs IW_DQPLAY_GS=1: by default
  dqplay's GS thread throws its queue away, so nothing frees the raw ring and the draw thread waits for it forever
  ("waited 2 s for the raw ring ... the GS thread's furthest 0"). Not a fault of the builds (226 and 227 the same).
  scratchpad dqz228.sh sets it.
- Vita3K (228c, the Rocky Area's fight sequence, 420 s): to the stage's intro, drawn right; the still pieces' replay
  on there (379 strips a second from records); no crash (the one sceSysmoduleLoadModule error 227's run has too).
- The files (iw-results, md5 checked): iw-vita-228c 9670caa4, 228p 577be7c2, 228m f44d60d5; elfs 228c c4c40e37,
  228p d007b596, 228m 56e04019; iw-src-228.bundle 1123cf59, tools 228 5016c168. Rounds r228a-i queued (r227g-k set
  aside as .superseded; r227f had been picked up): a / d the draw thread's core at 120 s (the Rocky Area / the
  island), b IW_AB=srep, c the island, e IW_AB=hoistp, f the Time Chamber IW_AB=stagef, g the island's GPU in 12
  chunks, h the Plains, i the demo.

## Build 227 (2026-12-02): two more stage programs native; why the side targets stay in the frame

- Native kinds 6 and 7 (hv_block.h NV_STAGEF / NV_STAGEU; gs_vu1.c native_kind, native_consts, nv_ok, nv_lean_entry;
  gs_gles.c k_vs_nat NATK 6 / 7 and their uniforms): 15b82280 (the fog max(min((M70.w - w) * M70.z, M70.x), M70.y),
  its whole part the GS's fog byte: u_l0 = M70) and 2d19851e (s t + M65.xy: u_nk), every entry (8, 78 / 82, 152 /
  159; the lean strips 152 / 159). IW_NV_STAGEF=0: through the fast path as before; IW_AB=stagef (the third mask's bit
  18): by turns.
  - PC (hbuild/host-227, IW_NATIVE=0 IW_NATIVE_CHECK=1: every batch through the fast path, its vertices against
    nv_vertex): the Rocky Area (sf3chk, 300 s) 207 K kind-6 batches, the Time Chamber (sf1chk) 189 K kind-7 batches,
    no position, s t q, colour or fog different. The check now takes only batches read where their unpack has them, as
    the native path does: 2d19851e's entry 8 writes its moved s t back into VU memory, which the check read moved twice.
    Drawn natively (sf3nat, sf1nat): the stages right, the Rocky Area's distant rocks in their fog.
- Why a list keeps a side target in its frame (gs_gles.c hoist_why / hoist_why_runs; IW_HOIST_WHY=0: not): the first
  8 such lists of more than 100 ops and every 300th after, with each run's target, length, first op (prim, count,
  blend, DATE, alpha test, masks, depth) and whether it clears, what it reads; or the op that stopped it (an upload, a
  copy) or more than 64 runs. On the PC's fights (the Time Chamber, the Rocky Area) it showed at once: [070 ~400 ops]
  [150: shadow map 1, clears] [070 reads 150] [150: shadow map 2, clears] [070 reads 150] [150: 1 op, the frame copied
  into it (clears, reads 070)] [070: a grid of 912 vertices reading 150, a screen effect] (...). The copy reads the
  frame, so it cannot go first, and before 227 one such run kept all of 150's runs in the frame.
- A side target's runs hoisted as far as they go (gs_gles.c hoist_segments; IW_HOIST_PART=0: all or none, as before;
  IW_AB=hoistp, the third mask's bit 19): from its first run, each cleared run that reads no target is taken; the
  first that is not, and the runs after it, stay where they are, drawing into the target itself (the last taken run
  draws into a copy then, unless the run after it does not clear: then into the target itself, as that run finds
  it). Each target judged once, at its first run. PC (IW_TWICE=20,hoist, the frame and the shown target compared with
  and without: hw1 / hw3, 330 s each in the two fights): 137 lists, none different; IW_TWICE=1,hoistp (PC only: every
  list hoisted in part, build 227's twice_check; hp3, 420 s, meant for the Rocky Area's fight but the attract demo's:
  hostfight2.sh reads ENVF after its cd, a relative path is not found): 30 such lists, none different.
- The report: "native:" a line of its own; a strip's first time (sNvDirVerts) told from those truly copied into the
  raw ring (sNvRawVerts): the stage's still region's and the arena's hits had been counted as copies (r226a: ~22 K
  vertices a picture "copied", ~1.2 K of them were).
- Vita3K (v227rocky, 227c, 480 s, the Rocky Area's fight sequence: stg/env3.txt's): the native vertex programs 6 and 7
  compiled by the Vita's compiler and linked, the Rocky Area's stage intro drawn right (its fog, its rocks).
- iw-vita-227c.vpk (md5 22fc1bb1), 227p (play, 3ed1c7bb), 227m (play, 4x multisampling, 98426772), APP_VER 02.27, 226's
  profile (pgo/iw-mix226w.profdata), the shader bank unchanged (131 programs; kinds 6 / 7 compiled on the Vita when
  first wanted). iw-src-227.bundle 793a077f, the tools 227 5016c168. b227.sh: the objects of 226 renamed with their
  directories (the .d files' targets too: play / msaa had vita-226's, so gs.c and gs_core.c were missed at first and
  compiled again before the VPKs went out).
- Rounds (the fight sequence on fixed stages, stg/envN.txt's IW_PAD_SEQ, so that profiles land in a fight: the fight
  from ~60 s on): r227a the Rocky Area, psp2prof of the draw thread's core at 190 s; r227b the island, core 0 (the
  render thread); r227c the Rocky Area IW_AB=stagef; r227d the Rocky Area IW_AB=hoistp; r227e the Rocky Area with the
  GS thread on core 0 (IW_GS_CORE0=1), core 0's profile (psp2prof cannot sample the fourth core: r226l); r227f the
  island, the GPU by chunks; r227g the Time Chamber IW_AB=stagef; r227h the island; r227i the Plains; r227j the attract
  demo as before.

## Build 226 (2026-12-02): fewer saves in the recompiled game code; the stack's accesses unchecked

- Where the game's thread goes (the ARM model's drawn step, 224's code, by the recompiled line each instruction
  comes from: tools/prof/armgame.sh ADDRS=1 and the symbolizer): 10% of its instructions are loads and stores
  relative to sp, 7% the quadword saves and restores of s0-s7 / fp (SQ / LQ: the upper half read from or written to
  the CPU state, the address checked) and 2% ra's (SD / LD); ~4700 calls a step, ~20 K saves and restores.
- The callee-saved registers' saves left out (tools/iwrecomp/emit.py --cs-elide, cs_elide_set; gen-usa made with it):
  a function that saves s0-s7 / fp in its frame, restores them at its returns and never hands the CPU state a value
  of one of them (no callee reads it (sin) or changes it without restoring it (sout), no indirect call or tail jump,
  no system call) leaves the state's copy as it found it, its caller keeping the register in a C local anyway
  (analyze_cs): the save, the restore and the store of the restored value at the return do nothing anyone sees.
  Also required: the slot touched by nothing else (sp- or fp-relative accesses; the frame's address taken only
  below the save area), every return restoring the register in straight-line code with nothing reading or writing
  it after, the saves before anything writes the register, no instruction writing its upper 64 bits, no call into
  the function's own middle. ra too, unless a callee may return with ra changed in the state (analyze_ra_out: a
  tail jump stores ra into the state and the piece it jumps to restores it only into its local, 0x14b490 ->
  0x14b9d8; HLE calls; anything unknown). 3517 functions, 8737 registers; in the fight's drawn step ~9.6 K of the
  ~20 K saves and restores.
  - Checked (PC, emit.py --cs-elide-check, runtime/calltrace.c iw_cs_check): the code made as before, and at each
    restore the elision would leave out the state's copy compared with the slot. The first rules (ra by the same
    tests as the others) failed there: 42 K of 354 M restores in a fight run, the 40 logged all ra in F_0014afe0
    (its callee 0x14b490's tail jump), hence analyze_ra_out (and the check's log now each function and register
    once). With the final rules: the fight sequence 1500 s (the fight looped 9
    times, step 86518) 706 M restores checked, none wrong; Dragon Mission 1200 s (step 6230) 341 M, none wrong.
  - hbuild/host-226 (gen made with both, IW_SP_RAW): the dq3 replay's GS stream the same as 224's (120 pictures); the
    fight sequence with the GL drawing (f226, 1100 s): the fight looped 7 times (step 61129), drawn right; the PC
    binary 296 -> 262 MB.
- The stack's accesses unchecked (emit.py --sp-names: sp-relative loads and stores through LWs / SWs / LDs / SDs /
  LQs / SQs / LWC1s / SWC1s; iwcpu.h with IW_SP_RAW, the Makefile's SP_RAW=1 by default: no address check, no
  uncached mirror; without it the checked helpers). Every guest thread's stack is in main memory (the PC's log:
  0x1f00000 the main thread, 0x424a00-0x49c700 the others, the interrupt stack below the main one); kernel.c's
  CreateThread logs a stack outside it.
- vif_idiom's mesh unpacks (gs_core.c, the constants' and the header's UNPACK V4-32 after STCYCL 4 4) through
  GsVu1_UnpackV4 (gs_vu1.c: GsVu1_Unpack's V4-32 case without its checks, sampling and statistics): 225's profile no
  longer inlined GsVu1_Unpack into the VIF loop (+21 K instructions a picture in the ARM model).
- The ARM models (hbuild/arm-226: gen made with both, IW_SP_RAW): with 225's profile the game's thread 8.9 -> 7.8 ms
  a drawn step (2.16 -> 1.83 M instructions, L1I misses 34.1 -> 25.4 K: its functions smaller), the fight's steps
  from 1200 run under qemu as before, the draw thread 16.2 -> 15.9 ms a picture (L1I misses 36.6 -> 29.9 K); with
  226's own profile the game's thread 7.9 ms (1.87 M), the draw thread 16.0 (GsVu1_UnpackV4 inlined into the VIF
  loop now, NativeLean's helpers out of it: L1I 36.2 K), the GS thread 10.2.
- The PGO profile retaken on 226's code (vpgo226, 1800 s: the stage intro (item 67) reached; the PC's records with the
  Vita's name and hash 60.1% of its counts, as with 225: the elision leaves the functions' hashes as they were, no
  control flow changed).
- Vita3K (226c, 450 s each): the fight sequence to the Plains' stage intro (item 67, step 3607), Dragon Mission to item
  57 (step 5127), both drawn right; no stack outside main memory logged.
- iw-vita-226c.vpk, 226p (play), 226m (play, 4x multisampling), APP_VER 02.26, pgo/iw-mix226w.profdata, the shader bank
  unchanged (131 programs); .text 25.89 -> 20.87 MB (the VPK 16.4 -> 14.2 MB). Rounds held in iw-results/queue:
  r226a-l as r225a-l on 226c (r226a the fight; r226k IW_AB=ixr; r226g the game's core's profile); r225b-l
  superseded, r225a kept (225's fight, the comparison).
- Where the game's thread still goes (224's model by recompiled line): the lines with a call (the arguments stored
  into the CPU state, the call, the results read back) 20% of its instructions, the returns' 4.8%, the entries' loads
  2.5%: the calling convention's traffic through the CPU state is the next lever (the registers' upper halves stored
  at every call whether the callee reads them or not).
- Next (from the models; the Vita's rounds decide): the calling convention's traffic (the registers' upper halves
  stored at ~34 K argument stores a drawn step whether the callee reads them or not: an analysis of the upper halves
  read, hin, and stores of the low word alone, with the upper half's own dirty state); the GS thread's native indices
  (ix_seq 7% of its model: 16-bit indices would halve the ring's uncached stores, but vitaGL's
  glDrawElementsBaseVertex adds the base to the index format (draw.c), so a base would mean per-op attribute
  offsets); the skinning on the GPU (the game's thread ~7% and the helper).

## Build 225 (2026-12-02): the native draws' indices written straight into GPU memory; the models' TLBs and pipeline

- The native draws' index ring (gs_gles.c s_ixr, ixr_reserve; IW_IXR=0: not; IW_IXR_K: its size in thousands, 512
  = 2 MB by default; IW_AB=ixr, the third mask's bit 17: not every other period): the GS thread writes the native
  strips' indices (GsGpu_NV) into GPU memory the element buffer reads where it is (vglBufferData on
  GL_ELEMENT_ARRAY_BUFFER), not into the list for the render thread to copy into vitaGL's pool with glBufferData on
  core 0. A list's indices before: 52 K (204 KB) a fight picture (PC replay, IW_LIST_BYTES=1), 45 K of them the native
  draws'; now 7 K (27 KB) copied. Freed by the arena's fences (s_fq's iend); a list past half the ring keeps the rest
  of its native indices in ix (it never waits on itself); a strip's join index kept, not read back from uncached
  memory; an op's indices from either place for the CPU's passes (OPIX). The render thread binds the ring's or the
  list's element buffer per op (ebo_for). The kernel's perf line: "index ring: waits/s, lists/s too big".
  - PC (IW_ARENA_HOST=1, the dq3 replay with GL, 58 pictures shot): the same pictures bit for bit with the ring
    (512 K), without it, and with a 64 K ring (lists over half of it, the ring wrapping). The GS stream the same as
    224's with and without (120 pictures).
  - Vita3K (vpgo225, the instrumented build, 1800 s): the ring allocated ("on", 2 MB), no waits, the stage intro and
    the fight drawn right; v225bfight-1 (225c, 450 s): to the Plains' stage intro (item 67, step 3608), drawn right.
  - The ARM model of the GS thread (gs225 against gs225x, IW_IXR=0, the replay with the arena and the ring where the
    Vita has them, uncached): 10.0 ms a picture both; the ring's stores +0.18 M uncached cycles, the list's indices'
    L1D misses -6 K and L2 -0.7 K: a wash there, the render thread's copy (core 0, ~0.75 ms a picture estimated:
    204 KB read cached, written uncached) gone.
- The upload memo's 64-bit masks from two tables (gs_vu1.c upmemo_bits: bits a and up AND bits b and down; checked
  against the shift's for every lo / hi to 0x4400).
- PC: IW_LIST_BYTES=1 (gs_gles.c GsGpu_FrameEnd): what a list hands the render thread, a mean over 60 lists.
- The ARM models of 225 (its own profile, pgo/iw-mix225w.profdata; TLB=1): the draw thread 16.2 ms a picture (224:
  15.9; 3.93 M instructions, L1I misses 32.1 -> 36.6 K): the new profile's inlining moved, GsVu1_Unpack no longer
  inlined into the VIF loop (vif_idiom +21 K instructions a picture) and a cold part of GsRef_Vif1 run (1.8 K
  instructions a picture); the GS thread 10.0 (224: 10.2); the game's thread 8.9 ms a drawn step (224: 8.8). The
  profile's layout moves the draw thread by +-0.3 ms from build to build.
- The PGO profile retaken on 225's code (vpgo225: mixed weight 240, the PC's records with the Vita's name and hash 60.5%
  of its counts).
- iw-vita-225c.vpk (md5 0b3fbe06), 225p (play, 5e87013a), 225m (play, 4x multisampling, 48125b2f), APP_VER 02.25,
  pgo/iw-mix225w.profdata, the shader bank unchanged (131 programs); .text 25.89 MB. iw-src-225.bundle 8f57bc99, the
  tools 225 5016c168. Rounds held in iw-results/queue: r225a the fight; r225b IW_GS_ALONE=0; r225c IW_AB=idiom;
  r225d IW_AB=meshpk; r225e IW_AB=defer; r225f / g / h psp2prof of the draw thread's / the game's / the render
  thread's core (0x2 / 0x4 / 0x1); r225i IW_GS_CORE0=1 with core 0's profile; r225j the GPU's profile
  (IW_GPU_PROF); r225k IW_AB=ixr; r225l psp2prof of the GS thread's core (0x8). r224b-j superseded; kept: r222a,
  r223a, r223k, r224a (the earlier builds' fights).
- The models:
  - tools/prof/qemu/iwcache.c tlb=on (armbench.sh / armgame.sh TLB=1, TLBW=cycles a walk, 80 by default): the A9's
    micro TLBs (32 + 32, fully associative) and main TLB (2 x 64, LRU), 4 KB pages; walks counted per instruction
    and function. 224's code: the draw thread 7.2 K data + 1.4 K instruction walks a picture (+1.5 ms at 80 cycles,
    +0.5 at 30), the GS thread 1.3 K (+0.2 ms), the game's thread 1.9 K + 1.0 K a step (+0.5 ms). Not the game's
    1.7 times on the Vita.
  - tools/prof/armmca.py BIN ADDRS: the model's per-instruction counts through llvm-mca's Cortex-A9 model block by
    block (dual issue, latencies): the draw thread 0.78 instructions a cycle one pass a block / 1.47 looped, the
    game's 0.79 / 1.33: the same, so the game's code is not slower per instruction than the draw thread's. What the
    Vita's game core does beyond the model (the waits it spins in: the skinning's helper on core 0 behind the render
    thread; the sound's work on core 2) is for r224 / r225's profiles of the game's core.

## Build 224 (2026-12-02): the profile taken again on the fixed code; small things off the draw thread

- The PGO profile retaken on 224's code (pgo/iw-mix224w.profdata): its instrumented build (VITA_PGO_GEN=1,
  build/vita-pgogen224) in Vita3K with the fight sequence (vpgo224, 1800 s), mixed with the PC's (tools/pgo/pgomix.py,
  ring_spin and audio_thread dropped), then pgofix.py --unrun-game --warm-loops. The first profile taken with the
  block-scope declarations gone: every function's entry count its own, and the code changed since 221 (222's queue
  pieces, 223's programs' entries) profiled at last.
- The upload memo's stretches' bits kept with each entry (gs_vu1.c sUpMemo[].bits): upmemo_forget worked each entry's
  out again (64-bit shifts by a variable) at every upload over a remembered stretch.
- 16-byte compares inline (gs_vu1.c eq16: the placed strips' s t q checks, the lean hint's quadword): the library's
  memcmp a call each, ~1200 a picture.
- The GIF scan's register position after a PACKED run by a reciprocal (gs.c gif_scan, exact below 2^28 for up to 16
  registers): the library's division ~430 a picture.
- The PC (hbuild/host-221, the dq3 replay): the GS stream the same as 223's (120 pictures).
- The ARM models (224's code and profile, against 223's with pgo/iw-mix223): the draw thread 16.0 -> 15.9 ms a picture
  (4.03 -> 3.89 M instructions; random replacement 18.5 -> 18.4), the GS thread 9.8 -> 10.2 (random 10.3 -> 10.6:
  the texture paths' inlining moved, Gs_GifToken no longer outlined, texture_slot inlined into Gs_TextureIdentity;
  the replay hashes textures by memory where the Vita did not), the game's thread 9.3 -> 9.4: a wash in the model.
  The profile is the Vita build's own (Vita3K), the model runs the PC's code for ARM.
- Vita3K (v224bfight-1, 224c, 450 s): to the Plains' stage intro (item 67, step 3612), drawn right.
- iw-vita-224c.vpk (md5 74936bcd), 224p (play, 5156fa4b), 224m (play, 4x multisampling, fae6378f), APP_VER 02.24,
  pgo/iw-mix224w.profdata, the shader bank unchanged (131 programs); .text 25.89 MB. iw-src-224.bundle 8cec2208, the
  tools 224 f8c19271. Rounds held in iw-results/queue: r224a the fight; r224b-j as r223b-j (superseded) on 224c;
  kept: r222a (222c's fight), r223a (223c's) and r223k (223n's: the outlining's comparison).

## Build 223 (2026-12-02): the profile's hottest functions no longer taken as never run; the running code together

- The profile had the hottest functions as never run (since build 205's profile-guided builds): clang's front-end PGO
  gives a block-scope function declaration (`uint64_t rt_now_us(void);` inside a function) a counter of its own,
  never incremented, under the same key as the function's entry count, so every function holding one got entry
  count 0 from the profile whatever its counts said (checked on a 10-line test: 1000 calls, entry count 0). Among
  them iw_call (2.1 G calls in the profile), dma_kick_body, hw_write32, task_call and dec_flip_due (the game's
  thread), ring_claim_one (the skinning), GsVu1_Call / GsVu1_Unpack / GsVu1_Program / nv_strip_dir / ska_strip /
  ref_process (the draw thread), Gs_Gif / hv_block / texture_slot / transfer_* (the GS thread): 59 functions
  compiled as cold code (for size, their callees kept out of line), and with the outlining below marked cold and
  minsize (Gs_Gif's 64-bit shifts became library calls). The 128 declarations moved to file scope
  (tools/pgo/hoistdecl.py; tools/pgo/nestdecl.py lists any left: none); the profile fitted to the moved code
  (tools/pgo/pgofix.py with tools/pgo/pgogaps.sh: each such function's unused counter, found as the counter with no
  increment in the old code's instrumented IR, taken out of its record: all zero in the profile, the hash unchanged;
  59 records): pgo/iw-mix223.profdata, the same counts otherwise. (r167 found clang's PGO build no faster than gcc's:
  this may be much of why.)
- The game's functions the profile never saw run (8389 of 12727: one fight on the Plains, so another stage's or
  character's code among them) were built as cold code too, and with the outlining would have been built for size
  (minsize: library calls for 64-bit shifts): pgofix.py --unrun-game leaves them without a record, so that they are
  built as the rest (-O2); the runtime's never-run functions stay cold. pgo/iw-mix223u.profdata (the Vita builds').
- The outlining takes a function as cold by its entry count alone (the profile's cold line ~600) and then builds all
  of it for size: a thread's own function, entered once, loops and all (draw_thread, gs_thread, render_thread, the
  timer's, the sound's, the skinning helper's, the game's main loops: 32, none of them in the ARM models' replays).
  pgofix.py --warm-loops gives a function entered under 2000 times whose counters reach a million entry count 2000:
  above the cold line, the rest of its profile as it was. pgo/iw-mix223w.profdata (--unrun-game --warm-loops): the
  Vita builds'.
- The ARM models with the fitted profile (pgo/iw-mix223.profdata, with the outlining and the programs' entries):
  the draw thread 16.3 -> 16.0 ms a picture (4.07 -> 4.03 M instructions, instruction misses 32.7 -> 29.1 K; random
  replacement 18.9 -> 18.5); the GS thread 10.2 -> 9.8 (3.19 -> 3.14 M, 8.5 -> 6.5 K); the game's thread (armgame.sh,
  drawn steps from 1200) 9.4 -> 9.3 (2.16 -> 2.14 M, 34.7 -> 32.4 K).
- make declcheck (a prerequisite of make vita): no block-scope function declaration may come back.
- Where the draw thread's time went after 222 (the ARM model, dq3, FROM=1, 17.2 ms a picture): its code touched
  178 KB a picture, 90% of its instructions in 37 KB, 99% in 92 KB, against the A9's 32 KB 4-way instruction cache:
  48.6 K misses a picture (~2.2 ms), and 37-55 K from build to build as the layout moved.
- The cold blocks outlined (Makefile VITA_HCS=1 / ARM_HCS=1, the default with LTO: LLVM's hot-cold splitting at
  ThinLTO's back end, -mllvm -hot-cold-split=true, from the profile: the blocks it never saw run moved into functions
  of their own, ~1000 in the model's build, so that the parts that run lie together; its own ThinLTO cache folder,
  ltocache-hcs: the option is not in the cache's key). The draw thread's instruction misses 48.6 -> 35.1 K a picture,
  17.2 -> 16.6 ms; with the A9's random replacement in the model (below) 56.6 -> 44.7 K, 19.7 -> 19.2 ms. The outlined
  code run in a picture: 4.7 K instructions (0.1%). The game's thread (armgame.sh, drawn steps from 1200) 9.5 -> 9.4
  ms; the GS thread's the same (its count moves with the replay's polling: clock_gettime and its 64-bit helpers).
- Tried, not used: a symbol ordering file from the model's own counts (tools/prof/mkorder.py BIN OUT ADDRS..., lld
  --symbol-ordering-file through the new ARM_LDEXTRA / VITA_LDEXTRA): the hottest functions first. Without the
  outlining 48.5 -> 39.4 K, with it 35.1 -> 41.3 K (worse); lld's cdsort the same as its default. What lasts across
  layouts is the code that runs taking less room.
- The model's caches: armbench.sh EVICT=rand (the Cortex-A9's L1 replacement is pseudo-random by default, the
  plugin's LRU the default here as before; iwcache.c's random now seeded, so that runs compare).
- The recompiled VU programs' entries in functions of their own (tools/vu/vurecomp.py, gen-usa/vu1_rec.c): a
  program's function loaded all 32 VF and 15 VI registers at its start and stored every one it writes anywhere at its
  end, behind a dispatch on the entry; its subroutines return through JR (a register), so all of its code was
  reachable from every entry. Now each entry whose JRs' targets are known (the return address a BAL or JALR left in
  the register, the same on every path to the JR: followed through the code) gets a function with only that entry's
  code: the registers it reads loaded (the compiler drops the rest), those it writes stored, the JR a jump. 108 of
  the 289 entries, among them every mesh's constants (MSCAL 0, ~226 a picture). VUREC_NO_SPEC=1: as before.
  - The PC (hbuild/host-221, the dq3 replay, 120 pictures): the GS stream the same as before; IW_VU_CHECK=1 (each
    compiled call against the interpreter): the same 32 of 20000 differ as before (5108cf4a from 0, VF1's last
    bits: rounding).
  - The model: the vp_ functions 0.142 -> 0.070 M instructions a picture, their instruction misses 5.1 -> 2.5 K; the
    draw thread 16.6 -> 16.3 ms.
- The ARM models, 222 -> 223 (dq3; the game's thread: armgame.sh, the fight's drawn steps from 1200): the draw thread
  17.2 -> 16.0 ms a picture (4.17 -> 4.03 M instructions, instruction misses 48.6 -> 29.1 K), with random replacement
  19.7 -> 18.5; the GS thread 9.9 -> 9.8 (random 10.4 -> 10.3); the game's thread 9.5 -> 9.3.
- Vita3K (v223bfight-1, 223c, 450 s): to the Plains' stage intro as 222 (item 67, step 3605), drawn right (the
  characters' cel shading and outlines, the stage).
- iw-vita-223c.vpk (md5 edf50209), 223p (play, 932b63d5), 223m (play, 4x multisampling, 74af0422), 223n (223c without
  the outlining, VITA_HCS=0: the round that compares them, e3b56fed), APP_VER 02.23, pgo/iw-mix223w.profdata, the
  shader bank unchanged (131 programs); .text 25.85 MB (223n 26.17; 222p 25.42: the never-run game functions built
  as the rest now). iw-src-223.bundle db2b63c4, the tools 223 f8c19271. Rounds held in iw-results/queue (r222b-j
  superseded; r222a kept: 222c's fight, the comparison): r223a the fight; r223b IW_GS_ALONE=0; r223c IW_AB=idiom;
  r223d IW_AB=meshpk; r223e IW_AB=defer; r223f / r223g psp2prof of the draw thread's / the game's core (0x2 / 0x4);
  r223h psp2prof of core 0; r223i the same with the GS thread there (IW_GS_CORE0=1); r223j the GPU's time by pieces
  (IW_GPU_PROF=300, IW_GPU_PROF_CHUNKS=12); r223k 223n's fight (against r223a: the outlining on the Vita).

## Build 222 (2026-12-02): the four cores rebalanced; the draw queue's mesh pieces taken whole; the models made honest

- Where each core stands (r216a, the last Vita fight, 44 pictures a second; the ARM models since): core 0 50% busy
  (render 44%, the skinning's helper 6%), core 1 97% (the draw thread), core 2 95% (the game 89%, its other threads
  6%), core 3 75% (the GS thread 62%, sound 8%, timer 3%, prof 2%). At 60 the draw thread is the gate (its model ~19 ms
  a picture at 221 against 16.7 to spare), then the GS thread with the sound on core 3 (~97%).
- The cores rebalanced (plat_vita.c role_mask, IW_GS_ALONE, now 1 by default): the GS thread alone on the fourth core;
  the sound, the timer, the sampler, the text screen and the vertical blank's thread beside the render thread on core
  0 (the movies' decoder and sound stay on the fourth: no fight then). At 60 that is ~85% on core 0 and ~85% on core
  3 against ~70% / ~97%. IW_GS_ALONE=0: as before; IW_GS_ALONE=2: the movies' threads on core 0 too; IW_AB=gsalone
  (the second mask's bit 2): the other layout by turns (sceKernelChangeThreadCpuAffinityMask; whether a running
  thread moves is what r222's rounds say).
- The models made honest (no Vita there): the ARM replay's GS reader slept at every entry (it throws its queue away),
  so the draw thread's model counted a condition's signal and a mutex at nearly every publish: ~1 ms a picture the
  Vita does not have (r216a: 141 wakes of the GS thread a second). gs.c ring_spin (IW_DQPLAY_BUILD): the replay's
  GS reader looks again for a while before it sleeps, as the Vita's does. plat_host.c's clock without the 64-bit
  division the A9 makes a library call (the GS thread's model counted 0.11 M instructions a picture in it). Recalibrated
  against r216a: 216's model without those ~19.6 ms a picture against the Vita's ~19.5 (97% busy, 11% waiting).
- The draw queue's mesh pieces taken whole (gs_core.c vif_idiom; IW_VIF_IDIOM=0: not; IW_AB=idiom, the third mask's bit
  16): of a fight picture's ~1800 runs, ~1300 are three shapes: a mesh's constants (FLUSHA, STCYCL 4 4, UNPACK V4-32
  28 to 0, MSCAL 0: 226 a picture), its header (STCYCL 4 4, UNPACK V4-32 11 to 0x30, DIRECT n: 266) and a DIRECT run
  alone (the materials, the uploads' registers, the HUD: 803). Matched word for word (NOPs after them), done as
  vif_body would without its command loop. PC: the dq3 replay's GS stream the same with and without (120 pictures);
  ARM: 222's GS stream hashes the same as 221's.
- The A+D scan four quadwords at a time (gs.c gif_scan, NEON: the register bytes of four quadwords compared at once, a
  FRAME among them one by one), no division for one-register packets; the GS thread's strip indices four at a time
  (gs_gles.c ix_seq, NEON; checked under qemu); nv_take's VU job no longer copied; vertex()'s offsets 32-bit.
- After a strip drawn from the arena or the still region (a fight's characters), only the next strip's head read
  ahead, not a kilobyte of vertices it will not read (gs_vu1.c g_nv_lastplaced; IW_AB=placedpf, bit 15).
- ARM models (dq3, steady state, ska sim): the draw thread 19.3 (221) -> 16.7 ms a picture (5.10 -> 4.19 M
  instructions; ~1.3 ms of it the replay's signals); the queue's pieces 7.5 -> 6.1; the GS thread 10.4 -> 10.0 (its
  0.5 ms of textures hashed by memory is the replay's: r216a hashed none). IW_ARMREP_KIND=k (gs.c, with the range 0:0):
  the copied runs by their first command, to measure each shape.
- Vita3K (v222fight-1, 222c, 450 s): to the Plains' stage intro as 221 (item 67, step 3607), drawn right; there the
  fourth core is not to be had ("fourth CPU core not available"), so the layout is the Vita's to show.
- iw-vita-222c.vpk (md5 90b9c12e), 222p (play, c8da70c6), 222m (play, 4x multisampling, 53c6ef07), APP_VER 02.22, 221's
  profile, the shader bank unchanged (131 programs); iw-src-222.bundle cd0d4f5b, the tools 222 e14b76db. Rounds held in
  iw-results/queue (r221a-e and r220a superseded): r222a the fight; r222b IW_GS_ALONE=0 (the old layout); r222c
  IW_AB=idiom; r222d IW_AB=meshpk; r222e IW_AB=defer; r222f / r222g psp2prof of the draw thread's / the game's core
  (0x2 / 0x4); r222h psp2prof of core 0 (the render thread, now with the sound: never profiled before); r222i the same
  with the GS thread moved there (IW_GS_CORE0=1: psp2prof cannot sample the fourth core); r222j the GPU's time by
  pieces of a picture (IW_GPU_PROF=300, IW_GPU_PROF_CHUNKS=12: where the 070 scene's ~11 ms go).

## Builds 220 / 221 (2026-12-01): the models' chains walked beside the game (219); a mesh's packets natively; the map's split functions merged (221)

- The models' chains walked beside the game (built as 219, gs.c gs_vif1_defer / DeferJob, IW_DMA_DEFER=0: at the
  kick; IW_AB=defer, the third mask's bit 13): a model's whole chain (~70% of a fight's 2800 tags a step) is no longer
  walked tag by tag on the game's thread at its kick (hw.c's chain walk into the mixed entry: gs_vif1_mix_tag + the
  kick, ~1.7 ms of a drawn step in the game thread's ARM model): the kick queues Q_DEFER with a job (the walk's state as
  the kick found it: the packet buffers' bounds, the transfer's number), the skinning's helper (core 0) walks it into
  the job's own mixed segments between its turns, the draw thread works them at Q_DEFER (walking it itself if the
  helper has not begun), the mirror and a read into main memory wait for the walks.
  - Found on the way: the models' sends (FUN_00138900 at 0x138a0c, FUN_00138830 at 0x1388e0) are in the same file as
    the queue send FUN_0013b760, so the link's --wrap never took them: they were always the guest's send (its system
    calls, the interrupt's delivery), and the deferred walk never happened (the PC's first fight: no job). The
    recompiler (tools/iwrecomp/emit.py) now takes "site <call address> <function>" lines in config/hle.txt: that one
    call to a runtime function standing in for the guest one register for register (hle_qsend_model: the native
    send, marked). A model's chain the guest's send queues (the channel busy: most of them on the Vita, "ended later")
    has its ring slot marked; every call of 0x13b920 (the queue's next entry onto its channel: from the send, the
    guest's or the native DMAC handler) is now hle_qstart ("asguest"), which walks a marked entry beside the game too
    (the entry's chain address must match the mark: a reused slot or a full ring).
  - PC (host fights, IW_DEFER_CHECK=1: each job also walked at the kick, the helper's segments compared): 0 of the
    jobs differed (def1, def2: 60-250 jobs a second, a third of them walked by the draw thread itself); the queue
    sends now native in the fight 1100-2600 a second, the guest's 0 (they were the guest's before); the fighters and
    the stage drawn right.
  - The game thread's ARM model (g219, 2 and 4 drawn steps from step 1200): 3.00 -> 2.64 M instructions a drawn
    step, gs_vif1_mix_tag (1.14 ms) and dma_kick (0.63) gone from it; its modelled misses rose (12.7 -> 13.4 ms): the
    plugin models one cache for every thread (cores=1), the helper's walks now counted against the game's lines.
- A mesh's packets natively (runtime/hle_mesh.c hle_mesh_pk, "asguest" at 0x1327f0; IW_MESH_PK=0: the recompiled
  code; IW_AB=meshpk, the third mask's bit 14): FUN_001327f0 and what it calls of its own (FUN_00133770, the VU1
  program's tag; FUN_001334a0, the textures' CALLs), ~220 calls a fight's drawn step, the game's unoptimized code
  (every value through its stack frame) 2.2 ms of the drawn step in the ARM model (F_001327f0 1.14 + its tail
  F_00132c18 1.04), the biggest after the chains' walk. From the USA executable's code instruction for instruction in
  effect (Ghidra's PAL decompile has other data addresses), the same memory helpers and float products; the texture
  lookups (FUN_001413b0, FUN_00141800) and the two hooks (0x4aae70 / 0x4aae74) stay the game's, called with the
  guest frames they read.
  - PC check (IW_MESHPK_CHECK=N, IW_MESHPK_EVERY: the recompiled code first, main memory's changed pages put back,
    then the native code from the same state; the packet buffer from the cursor, the globals and the registers
    compared): 8000 calls checked in a fight (mpk5, one in two from the fight's start), 0 differed; the fighters and the stage drawn right (mpk4: 2200-4400 calls a second on the PC, all native). (A first check that ran the native code first and put back only the packet buffer
    differed in the textures' CALLs: the lookups' own state, changed by the first run, is not the function's; ra and
    f0 differ by design: the recompiled code leaves the last callee's.)
  - The game thread's ARM model (g220, 6 drawn steps from step 1200): the recompiled code 2.50 M instructions a drawn
    step (F_001327f0 + F_00132c18 425 K, 1.87 ms); a first native version through the memory helpers 2.33 M (its 286 K
    instructions 1.30 ms); this one maps the packet's piece of main memory once and stores through it (g220c, 5 drawn steps): 2.26 M
    instructions a drawn step, its own 117 K (0.63 ms) + the constants' memcpy 61 K (0.54 ms, the packet buffer's
    lines cold: most of what is left is those stores' misses, the recompiled code's too).
- The skinning's helper waited for nothing while the draw thread walked a model's chain itself (gs_defer_pending
  counted a job being walked): it looped, ahead of the render thread on core 0 (priority 150 against 160). Fixed
  before the Vita builds.
- Vita3K (v220fight-2, 220c, 600 s): to the stage intro as 217 / 218 (item 67, step 3608), the chains walked beside
  the game (8 a second there) and the mesh packets native (121 a second), the stage drawn right.
- iw-vita-220c.vpk (md5 b5e90619), 220p (play, b4dc526c), 220m (play, 4x multisampling, 278de838), APP_VER 02.20,
  212's profile, the shader bank unchanged (131 programs); iw-src-220.bundle 93f883e3, the tools 220 e14b76db.
  Rounds held in iw-results/queue (r218a-e superseded): r220a the fight; r220b IW_AB=meshpk; r220c IW_AB=defer;
  r220d / r220e psp2prof of the draw thread's / the game's core (0x2 / 0x4).

## Build 218 (2026-12-01): where the draw thread's picture goes, by data; the skinned strips' arena

- The draw thread's ARM model counted by the kind of VIF data it works (gs.c dqplay_pic, IW_ARMREP_RANGE=lo:hi, hex:
  only the runs read from main memory in [lo, hi), 0:0 only those copied into the queue; dq3, FROM=1): of 20.7 ms a
  picture, the characters' strips (1a00000-1f00000, ~210 runs, 2.1 MB a picture) 7.9 ms (2.05 M instructions); the
  pieces copied into the queue 7.4 (1.85 M; 1356 runs a picture: the meshes' constants FLUSHA STCYCL UNPACK 28@0
  MSCAL@0 226, their STCYCL UNPACK 11@30 DIRECT 7 266, the materials DIRECT 3 (TEX1_1 TEX0_1) 220 + 69, the texture
  uploads' DIRECT 5 (BITBLTBUF TRXPOS TRXREG TRXDIR) 132 and TEXFLUSH 132, the HUD's and effects' sprites; their
  misses overstated: the replay reads them from its recording, cold, the Vita from the queue the game has just
  written); the stage's strips (d00000-f00000) 1.9; the programs' uploads (300000-400000, 96 a picture) 0.9; the rest
  (f00000-1a00000) 0.7. In the characters' strips nv_strip_dir (their copy into the raw ring: the vertices' L1
  misses and the ring's uncached stores) 21%.
- The chain of a model (the PC's IW_CHAIN_LOG, step 5400: 2828 tags, 219 mesh passes): per mesh REF 30 (its
  constants, in the packet buffer), CALL the material (3 qw of the model's data, 0x5exxxx), CALL 19 qw (the packet
  buffer, RET), CALL the strip stream (the model's data, RET), NEXT; each model's whole chain kicked by one
  FUN_0013b760 (the game's DMA queue) from FUN_00138900 (the node walk 0x13a4a0, the packet builders 0x1324a0 /
  0x1327f0 / 0x132c18). The PAL project's code matches the USA's there (bytes compared at 0x1324a0, 0x13a620,
  0x132c18): Ghidra's decompiles in re/mesh/packets.c (ghidra/DecompRange.java on /root/gproj, read-only).
- The PC's call tree (x86): the HUD 0.33 ms a drawn step against the Vita's 1.9; the ARM model of the game's thread
  has the HUD's functions small too: the Vita's own time there unexplained (r217d's profile of the game's core).
- The skinned strips' arena (gs_gles.c gpu_ska_*, gs_vu1.c ska_strip, hle_skin.c ska_put; IW_NV_SKA=0: none,
  IW_NV_SKA_KV a copy's size, 16 K vertices; IW_AB=ska, the third mask's bit 12): four copies after the still
  region. The first time the draw thread meets a strip in the skinning's pages it places it in the arena (the same
  place in each copy, its vertices as they are) and notes each vertex's position quadword (g_ska_tab, per 4 KB page
  of main memory, per quadword); the skinning (beside the game, build 217) writes each position and normal it
  writes for the game into the step's copy too (the step's number mod 4, taken when the draw thread's picture is not
  drawing from it and the GPU is past the last picture that did), stamping each vertex (g_ska_vst, per copy). The fence
  (Q_SKINWAIT) carries the step's number; the draw thread then sends a placed strip by reference into that copy
  when it was placed two steps before or more and its first, middle and last vertices bear that step's stamp
  (the PC's ska3 fight once had 19 K of 720 K references differ from step ~3750 with the pages' stamps first used:
  a page's stamp said nothing of a strip whose own vertices that step's skinning had not written); else it copies
  it as before.
  The game's memory or the decimation's mirror alike (the guest offset). The places forgotten at the decimation's
  end. IW_SKA_CHECK=1 (PC): each reference's vertices compared with the guest's. IW_SKA_SIM=lo:hi (the ARM
  model's replay, which has no skinning): those strips taken from the arena after their first picture.
  - Full (32 K vertices a copy by default; the PC's fight placed 22 K): the places forgotten (every page's quadwords
    none) and none handed out again till the GPU is past every picture that may draw from the old ones. A placed
    strip whose first or last vertex's s t q is no longer what was placed (its model read in again there: the PC's
    fight at its step ~3070, the check's first differences) is placed again.
  - The PC (host fights, IW_ARENA_HOST=1 IW_DMA_COPY=2 as the Vita's DMA, IW_SKA_CHECK=1): 3000-4300 strips a second
    from the arena on the PC's slow pictures, 480 K references checked equal before the model's re-read (fixed),
    the fighters drawn right.
  - The ARM model (dq3, IW_SKA_SIM=1a00000:1f00000): the draw thread 20.7 -> 19.1 ms a picture; the characters'
    strips 7.9 -> 6.4 (their L1D misses 35 -> 24 K, the ring's uncached stores gone).

- Vita3K (v218fight, 218c): to the stage intro as 217 (item 67, step 3609); the arena allocated (32 K x 4).
- iw-vita-218c.vpk (md5 59ddfb27), 218p (play, 55412eba), 218m (play, 4x multisampling, 8d15041c), APP_VER 02.18, 212's
  profile, the shader bank unchanged. Rounds held in iw-results/queue (r217a-d superseded): r218a the fight; r218b
  IW_AB=ska; r218c IW_AB=skasync; r218d / r218e psp2prof of the draw thread's / the game's core (0x2 / 0x4).

### Next for 60 (2026-12-01, after 220)
- The game's thread (the gate in fights, r216a): 219's walk beside the game and 220's mesh packets take ~3 ms of the
  ARM model's drawn step off it (the Vita's own measure awaits r220a). Next (221): the map's split functions. The
  function map ends ~1100 functions too early (their code branches into the next piece, "gap_...", which has no
  prologue): the recompiler made each branch across a tail call, every live register stored into the CPU state and
  loaded again, on every turn of a loop across the boundary (the mesh loop FUN_001324a0 / "gap_00132750": F_00132778
  0.16 ms of the model's drawn step is that glue alone; 287 loops across a boundary in the map, tools/iwrecomp/
  xjumps.py). emit.py --merge-tails extends such a function over the piece (the piece stays a function of its own);
  the generated code 91 -> 69 MB (fewer duplicated tails for the entries in the middle), 14690 -> 12727 functions.
  - PC (hbuild/host-221, gen-221 a link to the scratchpad's gen221): a fight to its second round (m221a, 400 s), drawn
    right, no crash.
  - Step by step against 220 (IW_STEP_HASH): not possible yet. Two runs of 220 itself part ~120-180 steps into the
    fight (the players' blocks) even with IW_DET_CLOCK=1 (kernel.c iw_clock_us, new: COP0 Count and the timers from
    the steps); main memory differs from the fight's start (IW_STEP_HASH_ALL: 20-40 of the 64 KB pieces, the sound's
    and the DMA's buffers among them): what else times the game (the sound's threads, the interrupts' places) is not
    the steps'. 221 against 220 part where two 220s do (180 steps), no sooner.
  - The ARM model (g221a 4 drawn steps, g221b 20): 2.24-2.26 M instructions a drawn step as 220's (g220c), the L1I
    misses 40.6 -> 35.7 K; the merged functions lost their profile (the PGO data's hashes are 212's code): FUN_001324a0
    50 + 50 (its glue F_00132778) -> 78 K, FUN_0013a1f0 52 + its pieces -> 76 K. 220's binary over the same 40-step
    window (g220d) for the comparison; a profile retaken on 221's code before it ships.
  - The profile retaken (pgo/iw-mix221.profdata): 221's instrumented build in Vita3K (vpgo221, 1800 s, the Plains
    fight reached and drawn right: the merged code's first run on the Vita's build), mixed with the PC's (pgomix,
    weight 254; the PC's records with the Vita's name and hash 63% of its counts, 18% another hash).
  - The 40-step window (fight steps 1200-1239, the drawn ones): 220 with 212's profile (g220d, 11 steps) 2.17 M
    instructions, L1I misses 36.2 K, 8.4 ms modelled; 221 with its own (g221c, 10 steps) 2.13 M, 33.9 K, 8.2 ms.
  - The Vita build's .text 26.50 -> 25.42 MB (play). Vita3K (v221fight-1, 221c, 450 s): to the stage intro (item 67,
    step 3611), drawn right.
  - iw-vita-221c.vpk (md5 b1a03017), 221p (play, 4244659b), 221m (play, 4x multisampling, 66abecf4), APP_VER 02.21,
    pgo/iw-mix221.profdata, the shader bank unchanged (131 programs); iw-src-221.bundle c07ea4bd. Rounds held:
    r221a the fight; r221b IW_AB=meshpk; r221c IW_AB=defer; r221d / r221e psp2prof of the draw thread's / the
    game's core; r220a (220's fight) kept as the merge's comparison, r220b-e superseded.
- r220d / r220e (psp2prof of the draw thread's / the game's core) for where the Vita's own time goes.
- The draw thread after 218 (model ~19 ms): the meshes' constants and materials (the copied pieces, 7.4 ms in the
  model, cold misses overstated), the stage's strips 1.9, the programs' uploads 0.9.

## Build 217 (2026-12-01): the skinning beside the game

- Where a fight's time goes (r216a, 216c, the Vita): 44-48 pictures a second; every undrawn step undrawn because the
  game's thread was behind the clock ("behind the clock" 77-80 a period, "the draw thread busy" 0-5): a drawn step
  21 ms (19.7 of it the tasks), an undrawn one 4.7. The game's thread sampled: guest code 75%, the DMA kicks 8.4%,
  the skinning 7.9% (79 ms/s, its groups half on the helper, the game waiting for them), the mirror 1.8%. The draw
  thread 97% (its 2 ms spin counted; sampled, 11% waiting): done with a picture ~21 ms after its step began, as fed.
  The GS thread 62-82%, render 44-49%, the GPU 13.8-15.1 ms a list. The ARM models (216's code, FROM=1: first-pass
  work left out): the draw thread 20.9 ms a picture, the GS thread 10.0, the game's drawn step 12.3 (its biggest:
  chain, the skinning, 1.5 ms; gs_vif1_mix_tag 0.9; the packet builders F_001327f0 0.8 / F_00132c18 0.7; dma_kick
  0.6).
- The skinning asynchronous in fights (hle_skin.c, IW_SKIN_ASYNC=1 the Vita's default; IW_AB=skasync, the third
  mask's bit 11, by turns): the walk notes each bone group with its matrix in a ring (4096) and the call returns; the
  helper (core 0) does the groups while the game goes on; the draw thread meets Q_SKINWAIT (gs.c) after the call's
  groups, ahead of the transfers that send them, and does whatever is left itself. The game's thread waits for (and
  does) what is left before the next step's call, before a drawn step's mirror copy (tasks.c), when the decimation
  ends and before a read from the disc into main memory (gs_ram_will_write). Only where the draw thread runs apart
  and the game writes its queue itself (no copier: gs_skin_fence_ok). The report's skinning line: calls beside the
  game, the groups the draw thread and the game took at their waits, the waits' time. IW_SKIN_PRIO (Vita): the
  helper's priority (150; render 160). IW_SKIN_ASYNC_DELAY_US (PC): the helper held off each turn (the fences tested).
- PC: host fights with the helper held off 4 ms a turn (scratchpad sk.sh): the draw thread did 96-97% of the groups
  at its fences (34-44 waits a second, 1.9-3.0 ms/s on the PC), the fighters drawn right (the intro's poses, the
  stage); no hang. Vita3K (v217fight, 217c): to the Plains' stage intro as 216 (the pad sequence's item 67, step
  3604; too slow there to reach the fighters).
- The call tree of a drawn fight step on the PC (build/host-ct, IW_CALLTRACE=1200:240): Battle_DrawAllCharacters
  1.53 ms, CharacterKibars 1.19, the shadows' pass 0.85, Stage_DrawHookD 0.68, the HUD 0.33 (x86 -O1). Against
  r216a's tasks the HUD stands out: ~6x the PC's time on the Vita (1.9 ms a drawn step) where the rest are ~2x: a
  psp2prof of the game's core asked for (r217d).
- iw-vita-217c.vpk (md5 b9242536), 217p (play, 82a31402), 217m (play, 4x multisampling, 44e83247), APP_VER 02.17,
  212's profile; the shader bank unchanged (131 programs). Rounds (held, in iw-results/queue): r217a the fight as
  r216a; r217b IW_AB=skasync (the skinning beside the game and not, by turns); r217c psp2prof of the draw thread's
  core (0x2); r217d psp2prof of the game's core (0x4).

## Builds 214 / 215 (2026-11-25 / 26): the fighters' and shadows' flicker on the Vita found and fixed

- The user's report (r213a / d): in fights the fighters flicker and their shadows rapidly disappear and come back.
  The Vita's rounds narrowed it to build 207's native draws: 206p clean, 207p and 208p flicker; 213c with
  IW_NATIVE=0 (r213z2, the VU1 programs interpreted) clean, with IW_NATIVE_GPU=0 IW_NV_DIRECT=0 (r213z3, the native
  blocks' vertices made by the CPU) clean but slower, with IW_NATIVE_GPU=0 alone (r213z1) stuck at character select
  (the raw ring never freed: fixed, s_raw_seen taken before that return). 214c's rounds, one suspect each, all still
  flickered: r214a IW_NV_TRI=1 (the strips as triangles one by one), r214b IW_NV_UNIF=1 (every native draw's
  constants sent again: a fresh uniform buffer each), r214c IW_GXM_CACHE=0 (vitaGL's GXM state calls all made).
- The cause: a fight draws parts of its picture again over themselves with ZTST GEQUAL, which the PS2 passes
  because both passes' VU programs give the same integer Z: each player's shadow (the ground pieces drawn again
  with the shadow map, hv 1 from the fast path: the CPU's arithmetic; IW_OPS_DUMP: 24 + 24 draws a list) over the
  ground (the stage's native program, NATK 3: the GPU's), the fighters' shading and highlights (blended, ZMSK 1)
  over their bodies (native, with a few batches the native path does not take among them, made by the CPU). The
  PC's GL computes the native programs exactly as its CPU does (dq3's replay: IW_NATIVE_GPU=1, =0 and IW_NATIVE=0
  give the same picture, every pixel), the Vita's GPU does not (a fused multiply-add, an ulp here and there): each
  such pass from one side over the other tied or fell a hair behind by turns as the camera and the fighters moved.
- The PC shown the same: IW_NV_ZJIT=x (PC test aid, gs_gles.c prog_for_nat) jitters each native vertex's w by
  x / 2 at most (its own amount, the same in every pass), with a float depth buffer (IW_DEPTH_F32=1; the PC's
  24-bit one rounds the ulps away): dq3's replay (60 pictures, IW_DQPLAY_GS=1, every picture shot) with x = 4e-7
  changes 0.026% of the pixels (up to 0.14% a picture, the fighters' bodies), x = 1e-6 0.029%.
- The fix (zbias, gs_gles.c): such a pass is drawn a hair nearer, folded into u_ofs (now a vec4: the scale and the
  offset of z): the fast path's 3D draws (the CPU's vertices) by a step, those that write no depth by two more, on
  GEQUAL draws only, the step 2 millionths of -1..1 (IW_ZBIAS=2: ~17 of the GS's 24-bit Z units, ~30 of the
  float steps near -1 where most of a fight lies) at the far end, less towards the near one, nothing at it (nothing
  pushed out past the near plane). dq3 with it: the jitter's changes 0.003% (x = 4e-7) / 0.005% (x = 1e-6), the
  edges' coverage (the jitter moves x and y too). It also brings back what the PS2 draws and the float depth lost
  on every platform: against the GS reference (BT3_GS=1, the same replay) the red trim of Goku's boots and the
  highlights on Trunks' arm and legs, missing without it (a pass a fraction of a Z unit behind the one under it,
  tied on the PS2 by its integer Z). The step's size against the picture (dq3, against IW_ZBIAS=4): 0.25 0.043% of
  the pixels, 1 0.035%, 16 0.21% (more passes through: tied no longer). IW_ZBIAS=0: none; IW_AB=zbias: by turns.
- The shader sources changed (u_ofs): the bank (vita/shaders) refreshed from 214c's Vita3K fight (v214fight).
- r214d (214c as first built): the shadows held, the fighters still flickered. The fighters' passes go over each
  other between native programs too (IW_OPS_DUMP's new columns nk / cull / date: each body part's colours, kind 1,
  then the cel shading, kind 2 with DATE, depth written, later a blended untextured kind 1 pass over the whole body,
  depth written), and the Vita's compiler may round each program its own way. The PC shown it: IW_NV_ZJIT now
  scales and signs each program's jitter its own way (the shader's text kept: the bank's keys with it): dq3 with
  4e-7, 0.57% of the pixels changed without steps, 0.54% with 214c's first steps (the fighters, as r214d), 0.005%
  with the layers (below); 1.5e-6 0.75% without, 0.006% with.
- Build 215: the steps by layer, each pass a step nearer than the one it goes over: the
  colours 0, DATE passes (cel shading, shadows) 2, other blended 4, no depth written 6, the fast path's 1 more than
  the GPU's of its layer (IW_ZLAYER=0: the first steps). Against dq3's GS reference the layers also keep the
  fighters' outlines (lost with the first steps) with the boots' trim. The shaders unchanged from 214: the bank
  stands.
- r215a (215c, the user watching): the flicker gone, the fighters and the shadows solid. Its pictures 48.2 a second
  on average over the round's reports (r214d 46.3: the same, the steps cost nothing). But "a bit of flickering in
  the background": the far hills and cliffs, parts blinking in and out.
- Build 216: the cause, 215's steps themselves. The depth went through the clip space as 2 d - 1 (d the GS's Z over
  its range), and a fight lies at d under 0.01 (IW_OPS_DUMP's new z for hv 1 and zs: the Plains' stage from d
  0.00007, the fighters ~0.005; the 24-bit Z, a unit 6e-8 of d): floats near -1, steps of 6e-8, so the steps had to
  be absolute, 2e-6 of -1..1, 1% of the far hills' d each, and the higher layers drew the sky's haze over the far
  mountains. The PC (IW_TWICE=25,zbias: each checked list drawn without the steps, then with them, compared; a float
  depth buffer): 7000 to 14000 pixels a fight's picture, the mountains behind the dome house gone.
  - zmap_init: d carried as itself (z / w = d; the viewport's depth the identity: vitaGL's glDepthRangef(-1, 1),
    which it does not clamp; the PC's GL_EXT_clip_control 0..1), the depth buffer's values as before; depth clears
    given vitaGL as (v + 1) / 2 (its clear draws 2 v - 1 through the viewport). The steps: 4 millionths of d and
    one GS Z unit each (IW_ZBIAS, IW_ZUNITS). IW_ZDIRECT=0: as 215.
  - The PC: the steps change a fight's picture by a median 51 pixels a list (398 lists, scattered edges; the far
    hills untouched); dq3 with the GPU's rounding emulated by program: 0.003% of the pixels changed with the steps,
    0.47% without. The menus: the title's selection effect (a green box, part of its animation, seen on the Vita
    in 213's captures too) drawn in a picture where it tied.
- Test switches kept from 214's rounds: IW_NV_TRI=1, IW_NV_UNIF=1 (no use now).

## Build 213 (2026-11-25): the skinning helper's deadlock fixed

- A fight could freeze for good in its skinning (Vita3K's 212p attract run, vplay212long: the game's pictures 0 a
  second from 190 s on, the EE thread sampled in the skinning 100%). The skinning's groups are split between the
  game's thread and a helper (core 0, priority 150, below the audio): the helper read the batch's size, could be held
  off there (core 0's audio and render threads come first), the game's thread meanwhile did that batch alone and
  began the next, and the helper then counted on in the new batch with the old size: a group it took past the old
  size it left undone, and the game's thread waited for it for ever (or one within the old size but past the new it
  did from the last batch's notes). Not the Vita3K's: on the PC with the helper held off now and then
  (IW_SKIN_STRESS=200, random sleeps of up to 200 us where it takes a group; IW_PC_DEBUG builds only), 212's code froze
  the same way (skold, 360 s: 0 pictures a second, the skinning 100%).
- hle_skin.c skin_take: the batch's counter and size carry its generation's low 16 bits above the index, and a group
  is taken only by a compare-and-swap of the whole tagged counter, for the batch the taker was woken for: a helper
  late for a batch finds another tag and goes back to sleep. The PC with the fix (host-212, IW_SKIN_STRESS=200, 600
  s, sknew): never 0 pictures a second (the slowest report 6/s, the PC's own), the groups still split (35 of 54
  calls a second on two cores); with every thread on one core (taskset -c 0, IW_SKIN_STRESS=100, 600 s, sk1c) the
  same, and the split groups' output compared with the groups done in order (IW_SKIN_PAR_CHECK=400): 400 of 400 the
  same.
- Vita3K: 213p's attract run (vplay213long, 1200 s, where 212p froze at 190 s): two fights through, the skinning
  split on two cores in each, never stuck; 213c's r195c sequence (v213fight, 720 s, the PC busy with the tests
  above): the Plains intro reached.
- Vita3K's attract fights (212m, now 213p too: 212p never got that far) show large black shapes over some effects
  (an explosion's dome at 480 s, others at 860-900 s, Super Saiyan Goku's on the island stage). The PC's attract runs
  (host-212 with the fix, attr1 900 s / attr2 330 s / attr3 420 s: other random fights, auras and beams) show none;
  the horizontal smears blackshots.py flags there are the opening movie's own wipes. No draw reads the target it
  draws into (attr3: gs_gles.c now logs any on the PC, "reads its own target"): not the GL's undefined feedback.
  Likely Vita3K's (its colour surfaces are GL textures, matched to the game's by address and format), not proven:
  the user's report from the Vita would settle it.
- The user (r213a / r213d, 2026-11-25): in fights the fighters flicker and their shadows rapidly disappear and come
  back. r213a's log: fights at 39-60 pictures a second (r203: ~26). The shadows: each fighter's silhouette drawn
  natively into the 256-square target 150 (the first into a renamed copy 11500 when hoisted), the ground pieces drawn
  again with it projected (21-24 draws a list, DATE, alpha test, from the arena). Not the game's data changing under
  the draw thread: the PC with the draw thread 30 ms slower a picture and IW_DMA_CHECK=1 (chk1, 300 s): 0 bytes of
  ~2 GB of references changed. Vita3K never shows the shadows (builds 193-213, hoisted or not: v213nohoist): it does
  not read that target back, not a sign. Rounds r213x1-x5 queued (held) for the user to watch, one cause each:
  IW_ARENA=0 (no arena / raw ring: copies), IW_DEPTH_KEEP=1, IW_HOIST=0, IW_SKIN_PAR=0, IW_NATIVE=0.
- r213e / f / g's profiles: the Wi-Fi profiler stalled the game 3-5 s in (e, f); g's capture missed the port.
- iw-vita-213c.vpk (test), 213p (play), 213m (play, 4x multisampling), pgo/iw-mix212.profdata. APP_VER 02.13. Rounds
  (held): r213a / d / e / f / g as r212a / d / e / f / g (r212 superseded): r213a (IW_GPU_PROF=120, IW_AB=flip),
  r213d (IW_AB=deven), r213e / f / g (psp2prof of cores 1 / 2 / 3). The rest of r212's rounds answered by the ARM
  models (build 212's sweep: every feature on).


## Build 212 (2026-11-25): the lean halves remembered across blocks; the profile retaken on 212's code

- The draw thread's ARM model (the dq3 replay, the raw ring on): 211's 5.19 M instructions a picture -> 5.08 M,
  modelled 21.4 -> 20.8 ms (mix212's profile; 20.9 with mix210's: the profile about neutral on the draw thread).

- The lean entries' halves remembered across blocks (gs_vu1.c s_lean_hint, nv_lean_note, lean_from_hint): each native
  block learnt again which halves of VU memory its strip entry's vd_ took strips at, and how many vertices at most,
  from NativeNext strips (each a vd_ run and its checks: the block's first strip, the first in the other half, every
  strip longer than the longest yet), though a lean entry's vd_ (6fcc31fd_150, 19b3e9d3_160, 5108cf4a_153,
  9d7b9307_150, d8bfbb85_180) takes a strip by n and top alone (its span checks) and by M74 (hv_tag_okm, the GIF tag
  it checks and writes with the count): the halves and their longest strips now kept by entry, and a block's first
  strip taken lean when its entry's vd_ took strips at this half before with the same M74 and the block's flags, its
  tag and tail written as the vd_ writes them and checked against the block's as NativeNext checks them (nv_same_tag,
  co_block_ok). The replay (dq3, 120 pictures): lean strips 171 K -> 202 K, NativeNext's strips 59 K -> 28.5 K (the
  rest: the stage's entry 78, whose vd_ has four variants, not a lean entry), 15.8 K blocks' first strips lean by
  the hint, strips taken from the records 108 K -> 128 K; the GS stream the same (IW_GSHASH, 120 of 120). IW_LEAN_HINT=0
  / IW_AB=lhint (the third mask's bit 9): learnt anew each block.
- The replay's loop (lr_replay) in one pass with the tags and tails, the halves' values in locals (73 -> ~30
  instructions a strip).
- PC: NativeLean's refusals by why, NativeNext's strips by reference or not, the hint's refusals (nv_stats_log).
- The Square button's patch (tex_patch.c): once its HUD picture has been met, 32 of the box's alphas compared first
  (spread over it), and only a picture with all 32 the same hashed further: the characters' 256 x 256 textures (~11
  decoded a fight picture) each had the sparse hash's 5760 alphas read before being turned away. A picture that is
  the patch's has the same alphas, so none is turned away that the full hash would take.
- The PGO profile retaken on 212's code (pgo/iw-mix212.profdata, used by 212's Vita builds; 210 and 211 had
  iw-mix205): 212's instrumented build (build/vita-pgogen212) in Vita3K with the fight sequence (vpgo212, 1800 s,
  the fight reached), mixed with the PC's profile (tools/pgo/pgomix.py, weight 251; ring_spin and audio_thread
  dropped: 21.3% of the Vita's counts).
- Vita3K (v212fight, 212c, the r195c sequence): the Plains fight drawn right (the intro's "Ready?", the characters'
  cel shading and outlines, the auras, the stage's windmills).
- iw-vita-212c.vpk (test), 212p (play), 212m (play, 4x multisampling), all with pgo/iw-mix212.profdata. APP_VER 02.12.
  Rounds (held): r212a-j as r211a-j (r211a-j superseded, not run): r212a (IW_GPU_PROF=120, IW_AB=flip), r212b
  (IW_AB=lrep), r212c (IW_AB=refpf), r212d (IW_AB=deven), r212e / f / g (psp2prof of cores 1 / 2 / 3), r212h
  (IW_AB=pkdual), r212i (IW_AB=nvstill), r212j (IW_AB=native).


## Build 211 (2026-11-24): a mesh's later passes replayed; smaller pictures as tokens; the GIF scan's register lists

- The draw thread's ARM model (the dq3 replay, the raw ring on): 210's 5.49 M instructions a picture -> 5.19 M (the
  replay alone 5.40 -> 5.19 on one binary, IW_NV_REPLAY=0 against 1, the GS stream the same 120 of 120 pictures),
  modelled 22.1 -> 21.4 ms (the first-level instruction misses up from 44 K to 50 K a picture: the changed functions
  have no profile yet, the Vita's builds still use pgo/iw-mix205.profdata as 210's, for the rounds' comparison). The
  GS thread 13.1 -> 12.8 ms (the tokens). The host's fight (f211a, IW_ARENA_HOST=1 IW_DMA_COPY=2, 900 s): ~20000
  strips a second replayed, nothing else changed.
- The PGO profile retaken on 210's code (pgo/iw-mix210.profdata; not used yet): 210's instrumented build
  (VITA_PGO_GEN=1, build/vita-pgogen210, 27 MB) in Vita3K with the fight sequence (vpgo210, ~1500 s, the fight
  reached), mixed with the PC's profile of 197's sources (pgo/iw.profdata; the game's recompiled code has not changed)
  by tools/pgo/pgomix.py (ring_spin and audio_thread dropped: 25.8% of the Vita's counts; 17227 PC records with the
  Vita build's name and hash, 66.4% of its counts; weight 356). The ARM models with it: the draw thread 22.1 -> 21.6
  ms a picture (5.49 M -> 5.38 M instructions; its hot code grew with the profile's inlining: GsVu1_UnpackCont 1 KB ->
  20 KB, hfp_call_x 5.5 -> 9.4 KB, the L1 instruction misses still 41 K a picture against 209's 27 K), the game's
  thread 12.7 -> 13.1 ms a drawn step (5 drawn steps measured against 7: within the model's noise). Not worth a
  build of its own; kept for the next one that changes the hot code anyway.
- IW_PK_MIRROR=0 (a test, off): the game's packets not copied into the mirror (read from main memory, MixSeg flags
  8 | 4; the change of buffer waiting for the draw thread instead). The PC, the draw thread made 30 ms slower a
  picture: waits at nearly every change, 170-420 ms a second (the next step began before the draw thread was through
  the picture before): the mirror's copy stays (1, the default).
- Smaller pictures as tokens (IW_TOK_MIN_QW, 64 quadwords: 1 KB; 256 before): the draw thread's short runs copied into
  the GS queue (gs_stage_gif) were 155 KB a picture in the dq3 replay, 63 KB of it pictures of 1-4 KB (the fight's
  CLUTs and small textures, the same every picture: IW_STG_KINDS=1 on the PC, by their first GIF tag), each copied
  and hashed again by the GS thread. Now they go as tokens as the bigger ones do, hashed whole on the draw thread
  (never by the sample under 4 KB: a CLUT changed between the sampled blocks would keep its old colours). The replay:
  short runs 155 -> 90 KB a picture, tokens 34 -> 72 a picture; the pictures the same (dq3 with real GL, 58 of 58
  pictures, 0 pixels differ against IW_TOK_MIN_QW=256). The ARM models: the draw thread 21.6 -> 21.6 ms a picture, the
  GS thread 13.1 -> 12.8 (the same binary, IW_TOK_MIN_QW=256 against 64).
- The GIF scan's register lists (gs.c gif_scan, the draw thread's look for FRAME_1 / FRAME_2 in what it sends the GS
  thread): a PACKED tag's registers looked at once (gscan_mode: all A+D, none, or some, by nibbles in 32 bits), an
  all-A+D tag's quadwords then only their address byte tested, a tag with none passed over whole; only a mixed tag is
  walked a register at a time as before. A fight's short runs are ~85% register lists (8-15 A+D a tag). The replay:
  gif_scan's instructions 25.8 M -> ~17 M (120 pictures); the pictures the same (58 of 58, 0 pixels against
  IW_AB_MASK3=40, the old walk). IW_AB=gscan: the old walk by turns.
- A mesh's second to fourth passes (the cel shading, the outline, the shadow: their strips sent as references to the
  first pass's) no longer read their strips' vertices ahead (gs_core.c vif_strip_run_: after a strip sent as a
  reference, g_nv_lastref, gs_vu1.c nv_strip_dir): 3 in 4 of a fight's character strips need only their codes, ~1.2 MB
  a picture read ahead for nothing (and on the Vita each read ahead holds one of the core's few line fills).
  IW_AB=refpf: read ahead anyway by turns.
- A mesh's later passes replayed (gs_vu1.c GsVu1_LeanRun, gs_core.c vif_strip_run_): a character's mesh is drawn by
  four programs a picture from the same strips, the second to fourth sending each strip as a reference to the first
  pass's, yet walking each strip's VIF codes, checks and lean bookkeeping again (~300 instructions and a line of codes
  a strip). The lean strips of a run are recorded as they go (s_lr: the strip's entry, where it lies, where its codes
  end; the dedup's s_nvid entry points at it); a later pass whose lean strip is a reference to a recorded one takes the
  strips after it from the record with NativeLean's own checks (the half's most vertices, the block's room, the 64th
  call, the piece's end), its TOPS turns and its two quadwords of VU memory a strip, the last one's registers for the
  flush, without reading their codes. Only within a picture (its ids), only strips the dedup holds (the game's memory or
  its mirror). The replay (dq3, the raw ring on: IW_ARENA_HOST=1): 53877 of the 99140 strips sent as references (60
  pictures) taken so, in 6116 runs; the pictures the same (58 of 58, 0 pixels against IW_NV_REPLAY=0) and the GS
  stream the same (IW_GSHASH, 120 of 120 pictures). IW_NV_REPLAY=0 / IW_AB=lrep: walked as before.
- Vita3K (v211fight, 211c, the r195c sequence): the Plains fight drawn right (the cel shading, outlines, shadows, the
  auras, a transformation); ~450 strips a second taken from the records at Vita3K's ~0.6 pictures a second.
- iw-vita-211c.vpk (test), 211p (play), 211m (play, 4x multisampling); pgo/iw-mix205.profdata as 210's. APP_VER 02.11.
  Rounds (held): r211a (211c's fight, IW_GPU_PROF=120, IW_AB=flip), r211b (IW_AB=lrep: the replay by turns), r211c
  (IW_AB=refpf: the references' read ahead by turns: the model cannot see a read ahead, the Vita can), r211d
  (IW_AB=deven: the even pace), r211e / r211f / r211g (psp2prof of cores 1 / 2 / 3: the draw, game and GS threads),
  r211h (IW_AB=pkdual), r211i (IW_AB=nvstill), r211j (IW_AB=native). r210a-i superseded (not run).


## Build 210 (2026-11-24): the game's packets referred to where they lie; the stage's strips kept in GPU memory

- The game's packets in two buffers by turns (IW_PK_DUAL, on by default; IW_AB=pkdual by turns, the third mask's bit
  4): the game builds its DMA packets in one 1 MB buffer (F_00128030: start, end, a cursor up from the start and one
  down from the end at gp-0x77d0 / -0x77cc / -0x77c8 / -0x77c4), both cursors put back at each step's start
  (F_001281a0, wrapped: gs.c __wrap_F_001281a0). The decimated fight's mixed entries copied what lay there into the
  draw queue (the game thread's memcpy, 1.7 ms of a drawn step's 14.9 in the ARM model: 91% of its memcpy), because
  the next step writes there from its start before the draw thread is done (207's IW_MIX_PK_REF test). Now the
  cursors go to one of two buffers: the game's, or main memory below the executable (0x1000-0x100000: the PS2
  kernel's, nothing of the game's or the port's there; seen all zero through a whole fight, IW_PK_USE=1, but for the
  first 4 KB): the same one until a step queued references into it (a drawn one), the other from the step after.
  D's packets so stay till the step after the next drawn step D', whose first draw task copies what the draw thread
  has not read yet of D into the mirror (the packets now with the rest: MixSeg flag 8, never left to main memory).
  Checked at each change: the draw thread past the last reference into the buffer it goes to, or that in the mirror,
  else a wait (the report's "packets" line); each reference marks the buffer it points into, whichever is being
  written. Halves of the game's buffer would not do: a fight's step used up to
  ~430 KB of it (IW_PK_USE=1, PC). The second buffer not all zero when first wanted, or a step using more than 15/16
  of it: copied as before, for good. dma_ref (the non-mixed transfers) copies the second buffer's pieces as the
  first's. PC (the host's fight, IW_DMA_COPY=2 as the Vita, the draw thread made 30 ms slower a picture,
  IW_DMA_CHECK=1): ~15-22 changes a second, 120-260 KB a change referred to where it lies instead of copied, no
  waits, no referenced byte changed before the draw thread read it, at most 378 KB of the second buffer used.
- The still strips (IW_NV_STILL, on by default; IW_NV_STILL_KV, 64: the region's size in thousands of vertices, 3
  MB; IW_AB=nvstill by turns, the third mask's bit 5): the draw thread copied every native strip's vertices into the
  raw ring every picture (16.1 K vertices a picture in the dq3 replay, 21% of the draw thread's model, its biggest
  item: the source's cache misses and the uncached stores), the stage's too, which never change. Now a strip whose
  vertices lie in a reference of the game's memory (the draw queue's piece being walked: gs.c sets g_nvs_* around
  GsRef_Vif1 in ref_dma_data, mix_process and the replay) of 512 bytes or more, outside the pages the skinning writes,
  whose sample (gs.c still_fp's: a 32-byte block every 256 bytes and the last 32) came out the same the last two
  pictures, goes once into a still region after the raw ring in the same buffer object and is drawn from there after,
  found by where it lies, its count and its piece's sample (gs_vu1.c nvs_find; new bytes there sample differently
  and the strip is copied again). The VIF's read-ahead is off in such a piece (its vertices are not read). Full: no
  strip goes there or is drawn from there till the GPU is done with every list before (the raw ring's head at that
  frame's end freed; every direct block now takes a vertex of the ring when it took none, so that each block's
  NvHead.pad is past the one before), then it is emptied (nv_still_frame). A change that no sampled block sees would
  keep the old vertices (as the mirror's still references since build 206). PC replay (dq3, IW_ARENA_HOST=1): the GS
  stream the same, 0 of 120 pictures differ; 9.2 K vertices a picture drawn from the still region (57% of what was
  copied), 11 K vertices of it used. The report: "[still strips: ...]" in the VU1 line.
- The ARM models (210 against 209): the game's thread a drawn step 14.9 -> 12.7 ms (armgame.sh, 3.26 M -> 3.15 M
  instructions, L2 misses 14.8 k -> 8.7 k; memcpy gone from its top, the packets' 1.7 ms); the draw thread a picture
  24.8 -> 22.1 ms (armbench.sh UNC=1, L2 misses 22.8 k -> 14.9 k, uncached stores 0.77 M -> 0.33 M cycles; the GS
  stream the same as 209's, 0 of 60 pictures differ). What the draw thread has left (lines-d211-1): the library's
  memcpy and the replay's own ~13%, the character strips' copy 9%, vif_body 9%, the constants' unpacks into VU
  memory 7.5% (204 KB a picture: 28 + 11 quadwords a mesh pass, from the packet buffer), gif_scan 6% (the A+D
  packets' first read: passing over PACKED data without A+D did not help, there is little), the read-ahead 3%,
  the still pieces' sample 2.7%, the lean strips 2.7%.
- Vita3K (v210fight, 210c): the Plains fight drawn right (the intros, READY?, the characters closing in as the
  host's fight has them too), the packets in two buffers (~270 KB a change, at most 307 KB of the second one), the
  game's flip left out.
- Rounds held for 210c (iw-results/queue): r210a (IW_GPU_PROF=120, IW_AB=flip), r210b (IW_AB=pkdual), r210c
  (IW_AB=nvstill), r210d (IW_AB=deven), r210e / r210f / r210g (psp2prof on core 1, the draw thread / core 2, the
  game's / core 3, the GS thread's), r210h (IW_AB=nvlean), r210i (IW_AB=native). The 208 / 209 rounds are
  superseded by them.

## Build 209 (2026-11-24): a native pass's strips without their checks; the game's flip left out (to try)

- The lean run of strips (IW_NV_LEAN, on; IW_AB=nvlean by turns, the third mask's bit 2): within a native block, the
  next strip of the same pass goes in without its program's vd_ (the batch's checks, the job's registers, the last
  vertex's transform) once a strip with as many vertices or more had its vd_ run in the same half of the double
  buffer (gs_vu1.c GsVu1_NativeLean, from vif_strip_run). Only the five programs' strip entries (6fcc31fd 150, 19b3e9d3
  160, 5108cf4a 153, 9d7b9307 150, d8bfbb85 180: their vd_ touch no VI register; the entries 76 / 83 / 93 / 78 count
  in VI13 and are not taken), whose vd_ writes two quadwords of VU memory, the GIF tag at TOP + 205 (M74 with the
  count) and the tail at TOP + 206 + 3n (M72): written here for every strip (n-dependent: skipping them left stale
  vertices there that a later program read: a NOP packet's data differed, no picture did); the block's tail packet
  taken from after each strip as NativeNext does; the registers come from the last strip, so its vd_ runs at the
  run's end (GsVu1_NativeLeanFlush, before anything else touches the VU). The PC replay: the GS stream byte for byte
  the same as without (IW_GSH_DUMP=file: every hashed byte written out, for cmp), 85 K of 149 K batches lean. The
  ARM model: 25.9 -> 24.8 ms a picture (6.18 M instructions -> 5.64 M), the GS stream the same (0 of 60 differ).
- The game's flip left out (IW_FLIP_ELIDE, on by default, =0 off; IW_AB=flip by turns): a fight's list ends with the
  game's copy of 070 into the displayed buffer 000, eight 64-pixel columns, each drawn again blended from a row lower
  (the deflicker, itself not drawn since build 185 unless IW_DEFLICKER=1): the GPU's "000" scene. The GS thread finds
  it at the list's end (gs_gles.c flip_detect: those draws exactly, nothing else drawing into 000 in the list); the
  render thread leaves the draws out and present shows 070 itself (the deflicker's average there when
  IW_DEFLICKER=1); the copy is made after all, one draw, only when the next list needs 000 (reads it, draws into it
  before its own flip, or has no flip of its own: a picture shown again comes from 000) - 070 still holds the picture
  then (flip_resolve). The report's render line: the flips left out and made after all.
  The PC: the host's fight (hf/flip1) drawn right with it, ~110 flips left out a report period, none made after
  all; the dq3 replay's pictures differ from the flip's (its 000 target was made 640 GS pixels wide at the
  recording's start, and the copy into it is stretched there: the replay's, not the game's). tools/cg/cgcheck.py
  passes the two new programs (k_defl_fs, k_defl_grade_fs).
- Vita3K (v209fight, 209c before the fix below): the Plains fight drawn right (the stage, both characters, the
  transformation's flash, the aura, the HUD), the game's flip left out 2-3 times a report period there (Vita3K's
  ~2.4 steps a second), made after all 0 times; two new GPU programs cached (the flip's present), added to
  vita/shaders. IW_AB=flip did nothing in 209 as first built ("flip" missing from gs_vu1.c's names3): named, and
  209c built again with it (209p / 209m have it too; only the test rounds use IW_AB).
- PC debugging: IW_GSH_DUMP=file (the GS stream's hashed bytes), IW_VIF_LOG=n (the first n VIF commands from the 3rd
  picture), IW_FLIP_LOG=1 (flip_detect's verdicts). A mesh pass's VIF commands (the replay): MPG x3 (the program,
  each pass), BASE / OFFSET, FLUSHA, STCYCL, UNPACK 28 to 0, MSCAL 0, DIRECT 3 (the material), STCYCL, UNPACK 11 to
  0x30, DIRECT, then the strips (UNPACK V4-32 to TOPS, MSCNT).

## Build 208 (2026-11-24): the native strips' vertices copied once, straight into GPU memory

- 207 rebuilt and checked first: Vita3K (v207cfight-2, 207c with the strips' indexed triangle strips, the executable's
  own small packets copied, the Square button kept): the Plains fight drawn right (Kaioken's red, the outlines and
  shadows, the HUD), "render: native draws per list" ~310 from ~333 native blocks. 207c / 207p / 207m, their ELFs,
  iw-src-207.bundle and the tools on the PC again (the earlier ones renamed .superseded2).
- IW_NV_DIRECT (on by default): a native strip's vertices (48 bytes each) were copied by the draw thread into its GS
  queue and again by the GS thread into the GPU's arena (the second copy 44% of the GS thread's model). Now the draw
  thread copies them from the game's memory straight into a ring of GPU memory after the arena's records in the same
  block (gs_gles.c gpu_raw_take: one buffer object, a strip drawn by its index from the buffer's start), and its
  native blocks carry each strip's place (hv_block.h NV_DIRECT: count | q 1 << 15, index; NvHead.pad the ring's
  vertices handed out so far). The strips drawn again in a picture are the same vertices (the draw thread's table by
  address now holds their place in the ring). The ring's space is freed by the render thread's fences as the
  arena's (each list's furthest, List.raw_end); the draw thread waits for the GPU when short (the report's "the ring
  waited for"), and a picture past half the ring sends the rest as before. 128 K vertices (6 MB, IW_NV_RAW_KV), the
  arena 256 K records with it (9 MB; 18 before): 15 MB of GPU memory against 18. IW_NV_DIRECT=0: as 207;
  IW_AB=nvdir: by turns (a third mask, names3, IW_AB_MASK3 for the replay). The q 1 test (the GPU's cheaper s t q)
  is the draw thread's now, as it copies.
- The PC replay with the GL (nv/run.sh, IW_ARENA_HOST=1): the same pictures as 207's (8 pixels in 58); 967 K vertices
  copied into the ring over the 60 pictures (16 K a picture), 1.47 M sent as references. (The PC's arena upload missed
  an op's vertices when the arena went round inside it: a red triangle across picture 19 with IW_ARENA_HOST=1; the
  PC's alone, the Vita reads the arena where it is: fixed by uploading it whole then.)
- The ARM model: iwcache.c leaf=LO-HI / leafout=FILE (armbench.sh LEAF="sym ..."): a function's costs counted for its
  call sites too (the last instruction run outside it: the .iplt stubs the static C library's memcpy goes through
  taken as the leaf too), by-caller-TAG.txt; uncached=LO-HI (armbench.sh UNC=1, the arena at IW_ARENA_AT=60000000):
  the Vita's uncached GPU memory modelled as such (a store a cycle a byte, the write buffer; a load 40 cycles), not
  as cache traffic: without it the model counted the ring's writes as misses filling the caches (37 ms a picture
  against 25.5). The draw thread's model so: 25.4 ms a picture with the GS thread copying (IW_NV_DIRECT=0), 25.9
  with the ring (its uncached stores 0.77 M cycles a picture, 1.7 ms; L1 data misses 115 k -> 88 k: the queue no
  longer written), after the copy and the q 1 test were made one NEON pass (26.5 as two; the same GS stream either
  way, IW_NV_FUSED=0: 0 of 60 pictures differ). The GS thread's (UNC=1): 17.9 ms with its copies, 13.4 with the
  ring (4.81 M instructions -> 4.21 M, L1 data misses 73.5 k -> 44.3 k, its uncached stores 0.96 M cycles -> 0.18 M).
- Vita3K (v208fight, 208c): the stage intro and the fight's start drawn right; "[native: ... 14452/s copied into the
  raw ring ... the ring waited for 0 times/s]", "render: native draws per list" ~343.
- The model of the draw thread's memcpy by caller (207's 23% "C library"): the native strips' vertices 68%, the
  unpacks' and the GIF data's copies (plat_copy) 18%, nv_take / nv_close the rest.
- Found on the PC (IW_OPS_DUMP_V): the game's flip (the 000 scene, 1.5-2 ms of the GPU's a picture) is 16 draws,
  each 64-pixel column of 070 copied into 000 twice: opaque (vertex alpha 0x80), then blended at alpha 0x40 from one
  row lower (t + 1/1024): the PS2's deflicker, a two-row vertical average. To do, once the Vita's GPU numbers (r208a)
  say the GPU limits: the screen pass showing 070 itself with the same average (two samples), the flip's draws left
  out when the next list neither reads 000 nor draws into it before its own flip (the render thread has the whole
  next list by then; else they are drawn first, 070 still holding the picture).
- The fight's chain, mesh by mesh (host IW_CHAIN_LOG=4500-4502, hf/chain1): REF 30 quadwords (packet buffer:
  FLUSHA, the 28 constants' UNPACK to 0, MSCAL), CALL -> RET 3 (DIRECT 3: the material, the game's static data, e.g.
  0x5dd930), CALL -> RET 19 (packet buffer: STCYCL, the 11 constants' UNPACK to 0x30), CALL -> RET n (the strip stream,
  e.g. 0xe03c20 142 / 0xe045a0 2346 quadwords for the stage), NEXT: ~240 mesh passes a step in that window.
  The next step (209): the draw thread's mesh passes without the VIF and VU emulation where it is not needed: the
  strip stream's parse kept by (address, length), checked by its code words, its strips straight into the open native
  block (the last one through NativeNext for the VU state it leaves); then the constants' unpacks and entry 8's run
  skipped for a native program's pass (its NvHead made from the copied constants), the VU memory made as they would
  have left it only when something emulated comes next. The model's draw thread: the strips' per-strip work ~10%, the
  constants' unpacks and entry 8 ~10%.
- tex_patch.c: every 256 x 256 texture decoded hashed the Square button patch's whole box (240 x 96 alphas: 5% of the
  GS thread's instructions in the model); a sparse hash learned from the patch's texture turns the others away.
- IW_DEC_EVEN=1 (off by default; IW_AB=deven by turns): an even pace in fights (tasks.c): the drawn steps the same
  number of steps apart, the fewest the game's thread (its steps' own work, averaged) and the draw thread (its time a
  picture) fit with a tenth to spare: 0 (60 pictures a second), 1 (30), 2 (20), 3 (15); up at once when they do not
  or when a step due to be drawn could not be twice in 60 steps, down after 240 steps of the lower gap fitting. The
  report's "an even pace" line: the drawn steps by gap, the gap now, the steps' work, the draw thread's time.
- iw-vita-208c.vpk (test), 208p (play) on the PC with the ELFs, iw-src-208.bundle and the tools; 208m (4x
  multisampling) after. APP_VER 02.08. Rounds held: r208a (208c, IW_GPU_PROF=120, IW_AB=nvdir), r208b (IW_AB=native),
  r208c (IW_AB=deven), r208d (psp2prof on core 2, the game's thread, 4 s from 170 s); r207a-d and r206b cancelled.

## Build 207 (2026-11-24): native draws, the first step of the 60 fps rewrite

- The fight's five VU1 programs, every entry (6fcc31fd: the characters' colour pass; 19b3e9d3: their cel shading;
  d8bfbb85: the outline, the position pushed out along the normal by M72.w; 9d7b9307: x and y not divided by w, the
  shadow's map; 5108cf4a: the stage, colour = quadword 2 times M73), ~88% of a fight's batches, are no longer run a
  vertex at a time on the draw thread. gs_vu1.c nv_call: the batch's checks, registers and stores (the program's vd_,
  the fast path's split without its loop), then its quadwords 1-3 (48 bytes a vertex) and the program's constants
  (hv_block.h NvHead: VF1-4, the ramp's VF5-8, M73, M155.w / M72.w, the fog word) in a native block, one per mesh
  pass (batches with the same program, tag and constants, nothing between them in the GS stream, up to 480
  vertices; a run of strips' next batch appended without looking at the constants again). Entry 8 (a mesh's first
  batch) copies the constants from 48-52 first: they are read after the call. The program's VU-memory loops are left
  to the fast path (the cel one writes its ramp's coordinate back there).
- A character's mesh is drawn by four of the programs a picture from the same strips: a strip sent earlier in the
  picture goes as a reference (its id: the strips sent in full numbered from 0 each picture by the draw and GS
  threads alike, hv_block.h; only for data in the game's memory or its mirror). The replay: 60% of the vertices.
- gs_gles.c GsGpu_NV: one op per block, merged with the op before when the constants match (List.nu), the raw
  vertices into the arena (four records hold three) or the list's own (s_rawbo), each strip's triangles as indices
  (lists too: the stage's are). The render thread draws it with k_vs_nat's kind (prog_for_nat: the hv draws'
  fragment programs; 17 made at the start). Anything the GPU path does not take goes through gs_core.c nv_block:
  each strip's vertices made as the GPU would (hv_block.h nv_vertex), a fast-path block of its own.
- Checked on the PC: IW_NATIVE_CHECK=1 (with IW_NATIVE=0) makes every fast-path batch of the five again from its raw
  vertices and constants: 147 k batches, 2.3 M vertices, 0 differ (position, s t q, colour, fog and ADC). The
  replayed fight (dq3, IW_DQPLAY_GS=1, real GL, IW_SHOW=1 IW_SHOW_SEQ=1, tools: scratchpad nv/run.sh, cmp.py) drawn
  with and without: 8 pixels differ in 58 pictures (edges, rounding); IW_NV_SKIP=1 (the native draws left out) takes
  the characters away, so they are drawn. tools/cg/cgcheck.py passes the native programs.
- The ARM model of the draw thread (armbench, the replay): 30.5 ms a picture -> 25.3 (7.45 M instructions -> 6.18 M,
  L1 data misses 167 k -> 115 k). Left: GsRef_Vif1 (the VIF's codes, the runs of strips) 1.8 M instructions a
  picture, hfp_call_x with nv_call 0.8 M, gs_stage_gif 0.56 M, the raw copies 0.44 M, the programs' vd_ ~0.4 M.
- GsVu1_NativeNext (gs_core.c's run of strips, a native block open): the run's next batch straight into the block
  without StripNext's and hfp_call_x's layers; a mesh's entry-8 batch and its strips in one block (by the program's
  hash: entry 8 and 150 are two VuNativeProg entries of one program); the replay's blocks 34152 -> 20013.
- The model by source line (build 207): iwcache's addrs=FILE (every instruction's counts), tools/prof/armlines.py
  (llvm-symbolizer-18 over a -g build: make armrep ARM_EXTRA=-g; armbench.sh / armgame.sh ADDRS=1 write
  lines-TAG.txt). 207's draw thread (5.97 M instructions, 25.5 ms modelled a picture): the C library (memcpy: the
  raw vertices) 29%, vif_body 8%, the constants' unpacks (28 quadwords to 0 and 11 to 0x30 a mesh pass, ~370 a
  picture, IW_UNPACK_STATS=2) 6%, gif_scan + tok_fp (the uploads' hashing) 7%, NativeNext 3.5%, vif_strip_run and
  vif_prefetch 5%, the vd_ functions ~2%, hv_tag_okm 1.7%, nv_strip_ref 1.6%, co_block_ok 1%.
- The GS thread's model (armbench.sh GS=1: armrep_gs_on / off around each entry the GS thread works, IW_DQPLAY_GS=1,
  IW_ARENA_HOST=1; its misses on what the draw thread wrote are counted as main memory's, so it reads high): 207's
  27.6 ms a picture, 5.0 M instructions; the C library (the raw vertices' copies into the arena) 44%, GsGpu_NV 14%
  (two thirds of it the indices: 3 a triangle, ~444 KB a picture), Gs_Gif 4.5%, the texture uploads' bookkeeping
  (pend_write, rect_blocks, Gs_PagesHash, Gs_DecodeTexture) ~13%, the Square button painted into the HUD's picture
  each time it was decoded 2%, nv_q1 2%. Then: native strips as one indexed triangle strip an op (degenerate joins:
  ~half the indices; the GPU turns every other triangle for the culling itself), the button painted once and kept,
  nv_q1 by the bits. Pictures the same (8 pixels in 58).
- IW_NATIVE=0: as 206; IW_AB=native: by turns (bit 31 of the second mask); IW_NATIVE_DEDUP=0: strips sent in full
  every pass; IW_NATIVE_GPU=0: the GS thread makes fast-path vertices of the native blocks (nv_block).
- Vita3K (v207fight, 207c, the r195c sequence): the 17 native programs built by the Vita's shader compiler (0.2-1.2 s
  each the first time: now in the bank, vita/shaders, 77 programs), the Plains fight drawn right (Kaioken's red, the
  outlines, the shadows); "render: native draws per list" ~220-250 from ~630 native blocks.
- The screen's last pass (the colour grade onto the screen, r203a's "screen" scene 2.2-3.4 ms of the GPU's): not
  cleared first when the picture covers the screen (IW_SCREEN_CLEAR=1: cleared as before).
- iw-vita-207c.vpk (test), 207p (play), 207m (play, 4x multisampling); pgo/iw-mix205.profdata still (206a's Vita
  profile not taken yet). APP_VER 02.07. Rounds (held): r207a (207c's fight, IW_GPU_PROF=120), r207b (the same with
  IW_AB=native: native and not by turns in one run). r206c / r206e cancelled; r206a (206g's profile), r206b (206c's
  fight: the baseline), r206d (the multisampling's cost) kept.

## Build 206 (2026-11-24): the attract fight's hang in Vita3K (references overwritten by a load); kept uploads

- 205p in Vita3K left idle at the title (v205p: no play build had run past the opening there before): after the
  HD opening and the title, the attract fight began, "VU1: program at 0 did not end" (a call to address 0 with no
  program ever uploaded), programs of garbage uploaded and called, the GS thread stuck in garbage textures, the game
  waiting for room in the draw queue: nothing drawn for the rest of the run. dm193-1 (Dragon Mission, build 193)
  had the same. 206c's first idle run (v206idle) went through; its second, with IW_DMA_CHECK=1 (v206chk), hung the
  same way and said why: as the attract fight loaded, six references in the draw queue (1 KB to 268 KB, 0x8f4990 -
  0xa232e0) changed before the draw thread read them. The decimation's undrawn steps run the game's logic while the
  draw thread finishes the picture before (hybrid transfers end at once), and that logic loaded the fight's data
  from the disc over what the queued picture still referred to: the draw thread read the new bytes as the old VIF
  codes. In Vita3K the draw thread is ~700 ms a picture behind, so it shows every time the timing lines up; on the
  Vita (35 ms) the window is a step or two, at a fight's loads (a transformation's model, a stage's start).
- gs.c gs_ram_will_write: every reference notes the 64 KB blocks it reads (s_rblk_xfer: the transfer that made it),
  each transfer's end the draw queue's position after it; a read into main memory (cdimage.c's disc reads, iop.c's
  file reads, any thread) first waits for the draw thread to be past the last transfer that referred to the blocks
  it writes (at most IW_RAMW_MAX_MS, 1000 ms; IW_RAMW=0: not). Other writers (the game's own code unpacking what it
  read) are not seen. On the PC the attract fight's loads never had to wait (the draw thread there is quick); how
  often a Vita fight's do: the rounds' "gs csr" line.
- hw.c: an undrawn step's VU1 program uploads (VIF1 MPG in its dropped transfers) are kept: copied into an image of
  micro memory as the drop scan walks them, the instructions written sent to the draw thread at the transfer's end
  as MPGs of their own (gs_vif1_keep, copied into the queue). The game uploads a program when it changes programs
  and calls it later while it holds it is there; dropping the upload with the rest left micro memory without it.
  The PC's attract fight and Vita3K's had none in dropped transfers (the draw tasks, left out of undrawn steps, are
  what upload), but a fight's setup task or character select's dropped steps (their tasks all run) could.
  IW_DROP_MPG=0: dropped as before. The drop scan also reads a tag's two VIF codes as part of a command's data when
  one is not done (as the VIF does), as the drawn path does.
- The perf report's "gs csr" line: the kept uploads (instructions scanned, sent) and the guarded reads (waits a
  second, ms a second, given up).
- Vita3K with it (IW_DMA_CHECK=1 for the first two): v206g1 / v206g2 idle into the attract fight, no reference
  changed under the draw thread, no hang (v206g1: one read waited); v206p (the play build idle) the same; v206fight
  (the r195c sequence) into the Plains fight drawn right, two reads waited, one past 300 ms (a 512 KB read at
  0xcd82c0: Vita3K's draw thread ~700 ms behind), so the cap is 1000 ms. Before it: v205p and v206chk hung, v206idle
  did not (2 of 3).
- iw-vita-206c.vpk (the test build), 206p (play), 206m (play, 4x multisampling), 206g (instrumented, for the Vita's
  own profile): clang 21, ThinLTO, pgo/iw-mix205.profdata (205v's). APP_VER 02.06.
- Rounds (queue, held): r204a (204c's fight: the last baseline, already a request), r206a (206g: the fight sequence's
  profile, 480 s, the profile fetched as test-r206a/iw-r206a.profraw), r206b (206c's fight), r206c (205c's: clang 21
  with the PC's profile), r206d (206c with IW_MSAA=4: what the multisampling costs a fight), r206e (206c again).
  r204b / r204c, r205g-m cancelled (superseded). Next: build 207 with the Vita's profile mixed in.

### The GPU's fixed costs a fight picture (r203a's gpu lines; the replay's ops, IW_GPU_AREA=20 on the PC)
- A fight list's scenes: 11500 (the shadow's map, ~1.2 ms), 150 (~1.1), 070 (the picture, 6-12 ms), 000 (1.5-2 ms),
  screen (2.2-3.4 ms). The 000 scene is the game's flip: eight sprites 64 x 448 copying 070 into 000 (no blend, the
  depth test always, linear, 1:1), the vertical blank handler's copy of the drawn picture into the displayed buffer;
  the screen scene shows 000 with the colour grade. Two full-screen copies a picture. To do: the flip's copy left
  out (the list shown from 070 itself) when nothing else draws into 000 in the list and nothing reads 000 before the
  next flip (or the copy made when something does): ~1.5-2 ms of the GPU's ~15 a picture.

### The game's packet buffer by reference? (IW_MIX_PK_REF=1, PC, build 207: no)
- The game's DMA packets are built in one 1 MB buffer (0x7af980-0x8af980 in the Plains fight; IW_PK_LOG), rewritten
  from its start every step; the decimated fight's chains copy what lies there into the draw queue (the game
  thread's memcpy, ~1.7 ms of a drawn step's 13.5 in the ARM model, tools/prof/armgame.sh ADDRS=1). By reference
  instead, with IW_DMA_CHECK=1: no change while the PC's draw thread keeps up, but with IW_TEST_DRAW_MS=30 (the draw
  thread behind, as the Vita's) the buffer's first pieces (0x7afbb0, 368 bytes) changed before the draw thread read
  them: the step after a drawn one writes there before its first draw task, where the mirror is taken. Guarding it
  would mean the mirror at every step's start, copying more than the packets do now: left as it is.
- Elsewhere: a mixed entry's reference at 0x486460 (80 bytes, in the executable's own data) changed before the draw
  thread read it in the PC's fight, the draw thread keeping up (IW_DMA_CHECK=1): a few times a minute. It is a
  picture read back's setup (task 0x1ddea0: DIRECT 5, A+D BITBLTBUF / TRXPOS / TRXREG 512 x 448 / TRXDIR 1), its
  source buffer written from 0x0e00 (070, the picture just drawn) to 0 (000) right after the kick, so the draw thread
  read back 000 instead of 070. Fixed (207): the executable's own pieces of 1 KB or less are copied into the queue
  (gs_vif1_mix_tag, dma_ref; main.c notes the image's place, g_elf_lo / g_elf_hi), as the packet buffer's are.

## 60 pictures a second in fights: what it takes (2026-11-24, the user: "rewrite how the game draws as much as necessary")

Where a fight's time goes now (r203a on the Vita; the PC models below), against 16.7 ms a step for 60:
- The game's thread: a drawn step 26 ms (22.4 in the tasks), an undrawn one 8.5 (4.3). The ARM model of a drawn step
  (tools/prof/armgame.sh, 206, the fight's steps 1200+): 3.15 M instructions, 13.1 ms modelled (the Vita's 22.4 adds
  the mirror's copy and waits, 2.4 ms, and the memory the draw and GS threads share). By function: memcpy 1.64 ms
  (the packets copied into the queue's mixed entries), gs_vif1_mix_tag 1.12, chain (the skinning's dispatch) 1.04,
  the game's packet builders F_00132c18 0.76 + F_001327f0 0.73 + F_001324a0 / 1325e0 0.33, dma_kick 0.60, then guest
  code thin (bone chains, IK, poses, the HUD's sprites). The port's own DMA path is ~3.6 ms of it.
- The call tree of a step (PC: make host HOST_EXTRA=-DIW_CALLTRACE, IW_CALLTRACE=from:n, tools/prof/ctree.py; x86
  -O1 times): drawn 2.4 ms against undrawn 1.1. Drawing: Battle_DrawAllCharacters 0.50 (Model_DrawWithFogPasses:
  FUN_00138900 per character, the node walk 13a620 and the mesh packets: FUN_001324a0+140 x30, FUN_001327f0,
  gap_00132c00+18 x42 a step; PhysGroup_Update 0.19: hair and cloth), Stage_DrawHookD 0.40 (Task_DrawAnimModelB ->
  FUN_00138830), the shadow pass 0.22 (Shadow_RenderToTexture_), Aura_DrawAll 0.07; logic:
  CharacterKibars_MiscPropertiesScript 0.74 (animations, poses, foot IK), the HUD 0.14, the camera 0.10.
- The draw thread: 35-39 ms a picture (Vita), ~31 modelled; ~3500 VU1 batches a list, 97% of them five programs:
  the characters' 6fcc31fd (~1150 a list), 19b3e9d3 (~600), d8bfbb85 (~550), 9d7b9307 (~550) and the stage's
  5108cf4a (~570). Each body part: its program uploaded, 28 quadwords of constants to 0 (MSCAL 0), 11 to 0x30, then
  one batch a triangle strip (UNPACK V4-32 to TOPS, 1 + 3 quadwords a vertex, from main memory: the skinning's
  output, ~0x1b4xxxx, rewritten every step; the stage's from its static data, ~0xe0xxxx), 7-51 vertices. The
  programs: 6fcc31fd_150 a 4x4 matrix times the position (quadword 1), s t q from quadword 3, a constant colour
  and fog; 19b3e9d3_160 the same plus (a second matrix times quadword 2: the normal) + 1 times a scale, clamped:
  the cel shading's ramp coordinate (written back to quadword 3 too); 9d7b9307_150 the position and s t q times 1;
  d8bfbb85_180 a clip test that culls whole strips; 5108cf4a_78 the position, s t q, colour = quadword 2 times a
  constant.
- The GS thread 51% busy and the render thread 38% at ~26 pictures a second: at 60 both would be over a core. The
  GPU 13-22 ms a picture (r203a's gpu lines).
So every stage must roughly halve: tuning the emulation will not do it. The plan:
1. Native draws for those five programs (the draw thread): a strip run's raw vertices (or, for the stage's static
   data, a GPU buffer kept by address and checked) and its constants go to the GPU, whose vertex programs do the
   programs' arithmetic; no VU work, no 36-byte vertex records, one GPU draw a body part and program instead of one
   a strip; the GS and render threads handle a draw a run instead of thousands of vertices.
2. The game's thread: no copies of its packets into the queue (its packet buffer used where it lies, two of them in
   turn), the mirror not needed once the draw thread keeps up, then the recompiled code's own costs (PS2RC's
   measured levers: narrower registers, fewer saves).
3. Then the meshes drawn from the game's own data without their packets (the packet builders and the DMA path for
   models skipped), the skinning on the GPU, and every step drawn with an even pace.
Each step checked picture by picture against the emulated path on the PC (IW_TWICE-style, the GS stream hashes).

### Native draws, the design (from the PC's chain log: make host, IW_CHAIN_LOG=step[-step], "CL" lines on stderr)

A fight list's VIF1 chain, mesh by mesh (hw.c's tags): REF 30 quadwords from the game's packet buffer (the constants:
UNPACK 28 to VU address 0, MSCAL 0 ...), CALL a 3-quadword DIRECT (the material: GS registers), CALL 19 quadwords
(STCYCL, UNPACK 11 constants to 0x30, ...), CALL the mesh's strip stream (one CALL, e.g. 0xe03c20, 142 quadwords
for a stage piece; 0x1d551d0, 1479 quadwords for a character's body part: each strip's UNPACK V4-32 to TOPS of 1 + 3n
quadwords and MSCNT, its vertices between the codes), NEXT. A character's part is drawn twice: its program uploaded
(CALL 0x3ab4b0, 297 quadwords of MPG), constants, the stream; the other program (CALL 0x384750, 304), the constants
again, the same stream again (the cel pass and the outline). Its textures go up in the same chain (CNT DIRECT 5 + REF
2050 quadwords of IMAGE + CNT 2). The streams are model data: the stage's static (0xe0xxxx), the characters' written by
the skinning every step at their vertices' places (hle_skin.c: each vertex to the address its position's w holds),
the VIF codes between them never changing.
1. The draw thread meets a strip stream as one queue segment (one tag's data). A cache by (address, length) of its
   parse: the strips' places and vertex counts, checked by its code words (one per strip). A stream drawn by a
   program the GPU can run (6fcc31fd_150, 19b3e9d3_160, 5108cf4a_78 / _8 / _153 to begin; 9d7b9307 and d8bfbb85 after)
   goes as: its vertices copied once a picture into a raw arena (48 bytes each: quadwords 1-3), and each pass one
   block to the GS thread: the program's kind, its constants from VU memory (the matrix columns R_V1-4, for the
   cel ramp R_V5-8, M155.w, M72.w; colour M73, fog M70), the arena's place, the strip table.
2. The GS thread: one op a pass (its state as the fast path's block sets it: the same tag), indices from the strip
   table (each strip's triangles, every other one turned when culling), the constants as the op's uniforms.
3. The render thread: vertex programs for those kinds: the position the matrix times quadword 1, then the hv path's
   own formula (u_xy, u_ofs, the GPU dividing); s t q quadword 3, or the ramp (clamp(((R_V5-8 x quadword 2).x + 1)
   x M155.w, 0, 1), M72.w, 1); colour the constant (the stage: quadword 2 times it); fog the constant. The fragment
   programs as they are.
On the PC first, each kind checked picture by picture against the fast path (IW_SHOW frames), then the Vita's Cg.

## A model of the Vita's draw thread on the PC (build 206, 2026-11-24): make armrep, tools/prof/armbench.sh

- make armrep: the PC build's program compiled as the Vita's code is (clang, Cortex-A9, NEON, -munaligned-access,
  the Vita's profile, ThinLTO; IW_NO_PC_DEBUG: the PC's checks out, IW_DQPLAY_BUILD: the replay in) for ARM Linux,
  static, GL as nothing (tools/prof/armrep_glstub.c). It runs the draw thread's recorded fight (scratchpad dq3,
  fight.dq: 60 pictures of the Plains fight, build 197's IW_DQREC) under qemu-arm.
- QEMU 8.2.2 built with plugins (/root/src-ext/qemu-8.2.2/build/qemu-arm; the system's has none) and
  tools/prof/qemu/iwcache.c: QEMU's cache plugin counting only between armrep_on / armrep_off (each picture's
  replay, gs.c dqplay_pass), each instruction's executions too: instructions and misses by function. Caches as the
  Vita's: L1 I and D 32 KB 4-way 32-byte lines, L2 2 MB 16-way (the draw thread's alone here). Cycles modelled as
  instructions + 20 an L1 miss + 120 an L2 miss: 206's 30.8 ms a picture against the Vita's 35-39 measured (203c):
  close enough to rank builds and options. A run ~50 s. The GS stream hashed (IW_GSHASH): the byte counts match the
  PC's recording, the hashes do not (the NEON paths' floats are not the PC's); REF_GSH=another ARM run's to compare.
- A picture (7.4 M instructions, 168 k L1 data misses, 37 k instruction misses, 21.6 k L2 misses): GsRef_Vif1 1.6 M
  instructions (15 k L1D, 6.9 k L2 misses), gs_stage_gif 0.56 M (6.4 k, 3.6 k), the VU programs' bodies ~25% of the
  instructions and most of the L1 data misses (vf_5108cf4a54c9c88b_78: 15 k L1D), memcpy 0.18 M (14 k L1D).
- Compilers and profiles (model, ms a picture): clang 18 + the PC's profile (204c) 31.4; clang 21 + the PC's (205c)
  31.1; clang 21 without a profile 31.6; clang 21 + 205's mix (206c) 30.8: the draw thread gains ~2% from them (the
  instruction misses 41.6 k -> 36.5 k), the rest is memory. The game thread's share is not in this model.
- tools/prof/armabsweep.sh BIN TAG name...: each IW_AB feature off for the whole replay (IW_AB_MASK / IW_AB_MASK2,
  gs.c gs_dqplay) against the build as it is.
- The sweep on 206 (model, ms a picture; base 31.1): off, these cost: tokens 36.5 (upload tokens), vsig 36.1, vcall
  35.2, vdsrc 34.6, kinl 34.5, vfused 32.7, vlazy 32.5, upc 32.3, hvaos 32.3, hvco 32.3, strip 31.9: all kept, and
  r204e / r204f (strip, vfused by turns on the Vita) cancelled as answered. No change (not reached by the replay, or
  nothing to gain): gqpf, bake, tail, evb, vifpf2, vifnext, vmpgpf, gssig, hvmerge, qw1, dsend, gsmall. vifpf off
  30.2 (its 0.35 M instructions gone), upld 31.0: QEMU's model does not see a prefetch (PLD) fill a line, so what
  the read-aheads gain is not in it: those (r204d vifpf, r204g-l the L2 thread and the queues' read-aheads, r204m/n
  the queues' sizes) stay for the Vita.

## Build 205 (2026-11-24): clang 21, and a profile taken from the Vita build itself

The user pointed at Grarak's psp2-tooling commit bed2efd ("pgo: LLVM's profile runtime for the Vita, for clang
profile-guided builds", tested with clang / llvm-profdata 21.1.8). Until now the profile for -fprofile-instr-use came
from the PC build's runs (make host-pgogen, x86): the same C, but every function whose code differs on the Vita
(PLATFORM_VITA, the NEON paths, plat_vita.c, the GPU code) had no counts, and the counts were the PC's.
- clang 21.1.8 (LLVM-21.1.8-Linux-X64 from llvm-project's releases, cut down to clang, lld, llvm-ar / nm / objdump /
  profdata / cov and lib/clang: /root/llvm21, 692 MB) builds the Vita code (VITA_CLANG=.../clang).
- LLVM's profile runtime for the Vita: tools/vita/build-profile-rt.sh (Grarak's, plus EXTRA_INC), his
  InstrProfilingPlatformVita.c and vita_profile_shims.c, and tools/vita/pgo-include/sys/mman.h (the VitaSDK here has
  none): build/pgo-rt/libclang_rt.profile-vita.a, from compiler-rt 21.1.8's source. Saved on the PC
  (iw-results/tools/iw-pgo-tools-205.tar.gz).
- make VITA_PGO_GEN=1 (Makefile): -fprofile-instr-generate (counts only, no value profiles) -DIW_PGO_GEN, the runtime
  linked (lld, -z nostart-stop-gc). plat_vita.c plat_pgo_tick (the perf thread, every 5 s): from IW_PGO_FIRST (60) s,
  every IW_PGO_SECS (60) s, the runtime's buffer into a memory block and into ux0:data/iw/iw.profraw (through a .tmp;
  the system ends an app without an exit, so nothing writes it at exit). The instrumented build: 3.0 MB of counters,
  0.9 MB of records (build/vita-pgogen, 205g, 27 MB VPK).
- iwtest.sh: a round with IW_PGO* in its settings gets ux0:data/iw/iw.profraw as test-NAME/iw-NAME.profraw.
- The profile is taken two ways: in Vita3K (the same ARM code, the same game; its timing is not the Vita's, so the
  draw thread's share of the steps differs) and on the Vita (rounds r205g, the fight sequence, and r205h, character
  select, held). llvm-profdata 21 merges them; 205v is built with it, 205c with clang 21 and the PC's profile.
- (Files over ~20 MB do not go through the device bridge: the 205g VPK went in two parts, joined on the PC.)
- 205c (build/vita-c21): clang 21.1.8, the PC's profile, ThinLTO: .text 24.43 MB (204c, clang 18: 24.05).
- The profile in Vita3K (vpgo205: 205g, the r195c fight sequence, 1800 s; at 0.4-0.6 pictures a second, the
  instrumented build being slow there; written every 120 s; the fight reached): pgo/v3k-205g.profraw, 19669
  records, 9.0e9 counts. gs.c:ring_spin alone 30% of them and audio.c:audio_thread 3% (how long those threads
  spun: Vita3K's timing, not the code's). Against the PC's profile (19781 records, 1.64e12): 17254 records the
  same (name and hash: 73.5% of the PC's counts); 2306 the PC has with another hash (the Vita's code differs
  there: the VU native code's NEON paths, the GPU's, 8.3%) and 221 the Vita build does not have (18%: the PC's
  scalar VU helpers, ftoi1 / VLD..., the PC's hottest). Those 26% only raised the profile summary's hot threshold
  for the Vita build (a function below the 95% cut is optimised for size with instrumented profiles).
- tools/pgo/pgomix.py mix PC.txt VITA.txt OUT.txt --drop REGEX: the PC's records the Vita build has, plus the
  Vita's (ring_spin and audio_thread zeroed) scaled to the same total on the common records (x217), summed:
  pgo/iw-mix205.profdata (19669 records, 2.5e12). 205v (build/vita-v21) is built with it.
- What the PC's profile left out, weighed by the Vita3K run's counts (ring_spin / audio_thread aside): 14.1% of them
  in functions with no usable record in it (the Vita build's own hashes), and so below the hot cut: the render
  thread's draw_list 0.8%, skin_run_jobs, the VU fast path's vf_5108cf4a54c9c88b_78_v0 and other vf_ bodies, the NEON
  helpers (vu1_native_p*.c bc0-3), qcopy_ahead, __wrap_memcpy. With the mix: 4.0% (functions genuinely cool in both).
  205v against 205c: .text 24.20 MB (24.43); the hot ones grew (gs_stage_gif 7.0 -> 11.2 KB, GsGpu_HV 11.9 -> 14.1,
  draw_list 22.0 -> 27.6, GsRef_Vif1 8.8 -> 9.5), the cool ones shrank; vf_5108cf4a54c9c88b_78 keeps _v0 inline and
  calls _v1-_v3 (rare in the profile). Vita3K (v205v, the r195c fight sequence, 640 s): into the Plains fight, drawn
  right (the same as v204fight-2's), nothing wrong in the log.

## Build 204 (2026-11-17): unaligned loads allowed (clang had made byte loads of them)

- r203f (the GS queue 256 / 512 KB by turns): 512 KB, the draw thread waiting for the GS thread 36 ms/s against 85,
  but the pictures the same (25.95 / 25.96 a second; draw 41.0 / 40.3 ms a picture): 256 kept. r203g (the draw queue
  256 / 512 KB by turns): 25.92 / 25.42 pictures a second, draw 39.5 / 40.6 ms: within the noise; 512 kept.
- r203h (psp2prof, the draw thread, 203c): GsRef_Vif1 12.7% of the core (r197g 15.8), vf_5108cf4a54c9c88b_78 3.4%
  (8.2: the long batches gained most from the L2 left to them), gs_stage_gif 5.6%: half of its samples in tok_fp,
  the upload tokens' sampled hash, which the compiler had made into byte loads (ldrb x 32 for each 32-byte block).
- Why: clang's target here (armv7a-none-eabihf, bare metal) defaults to strict alignment, so every memcpy of a word
  or two from an address it cannot prove aligned is done a byte at a time: the game's ld / sd (iwcpu.h LD / SD,
  memcpy of 8 bytes: 16 byte loads and stores each, the packet builders' GS register writes among them), ld32 in
  the VU1 native code, the runtime's memcpy loads, the hashes. GCC (the VitaSDK's, ARMv7-A) allows unaligned access
  by default, and the port ran on GCC builds for months: the Vita allows it on normal memory (cached or not). 203c:
  188k ldrb and 147k strb in the code. Build 204: -munaligned-access for clang (the Makefile). Every object rebuilt.
- 204c: ldrb 188k -> 13k, strb 147k -> 12k; the game's packet builder F_00132c18 18.9 -> 17.0 KB with no byte
  operations left (190 before), dma_kick 221 -> 47 (its DMA tag read had been 16 byte loads: r197h's hottest spot
  in it), gs_stage_gif's token hash a word at a time. Vita3K (v204fight-2, the r195c fight sequence): through
  character select and stage select into the Plains fight, drawn right; no errors in the game's log.
- The XY offset and UV registers made 32-bit before their float conversions in GsGpu_HV / GsGpu_Packed (a 64-bit
  integer to float is __aeabi_ul2f, a library call on the A9: 4 a block).
- Rounds: r204a (204c's fight) and r204b (203c's, the same sequence, after it), r204c (204c, the opening and
  menus); held until the Vita is free: r204d-f (204c, IW_AB=vifpf / strip / vfused again: do the instruction cuts
  count now that the L2 is the draw thread's and the byte loads are gone?), r204g / r204h (IW_L2PF=1 on core 0 / on
  the game's core, IW_AB=l2pf: the L2 prefetcher (off since build 117: no gain then, with the cached arena filling
  the L2 every picture)).
- dq3's VIF data (tools: /tmp dqreuse.py on fight.dq): 3.4 MB a picture read from main memory, 1.49 MB of it unique
  lines: each line read ~2.3 times (the four passes over the strips); the reuse distance (accesses between, an upper
  bound of the unique lines): median 236 KB, 75% 529 KB, 90% 1.24 MB: past the L1, within the 2 MB L2 only if the
  other cores leave it there (why the uncached arena paid). The replay on 204's host build: the GS stream the same as
  the recording's (passes 1 and 2, 0 of 60 pictures differ).
- IW_HV_DIRECT looked at again: it refuses in-place sources (hfp_call_x: src with the direct arena returns 0) and
  writes through a scratch block, so the strips leave their fast paths; making it keep them would move the GS
  thread's copy onto the draw thread, the limit: left.
- Also held: r204i-l (IW_AB=mixpf / dqpf / gqpf / upld: the other read-aheads by turns), r204m (the draw queue
  256 / 512 KB by turns again: r203g's +2% to confirm), r204n (the GS queue 128 / 256 KB by turns).

## Build 203 (2026-11-17): stage select stuck on builds 200-202 (the kept movie block)

- r199o (201c, the fight sequence, with the new HD cutscenes on the Vita): this time the app had 18 MB of physically
  contiguous memory and build 200's 18 MB block was kept. The HD opening (skipped by the sequence's START 0.2 s in,
  the player still starting) took 3 + 11 MB of it and the block was never handed out from its start again; every
  later movie, stage select's looping previews (224 x 224, 0.3 + 4 MB), was refused, failed, was opened again, over
  and over: stage select stuck (the user saw it frozen), the sequence never got to the fight. r202a (202c, the
  opening left to play): the HD opening given 3 + 11 MB from the kept block never asked for its last 1 MB nor made a
  picture (in r199i, each piece a memory block of its own, it did): the decoder seems to want blocks of its own,
  not pieces of one. Builds 200-202: not to be played.
- Build 203: no kept block (IW_MOVIE_KEEP_MB=n still makes one, a test); each piece its own block, as r199i played;
  memory asked for while the player closes refused; what a closed player still holds taken back ("the player
  closed holding N pieces"); the memory probed at vitaGL's start and when the player is refused, not at every movie.
- The app's physically contiguous memory differs from run to run: 16 MB (r199bz) or 18 (r199o, r202a). An HD copy
  now needs 15.
- r203a (203c, the fight sequence): past stage select into the fight (the previews 0.3 + 4 MB each, given back);
  the HD opening's first picture at 0.96 s before the sequence's START; the fight 25.4 / 25.5 pictures a second, the
  draw thread 39.4 ms a picture (the uncached arena's gain held: r199h 45.0), waiting for the GS thread ~90 ms/s.
- r203b: the HD opening whole on the Vita: 960 x 544, first picture 0.63 s, 2881 pictures, ended after 97.1 s (its
  length), each copied in 9.2 ms (at most 10.8) on the render thread. 203p: the build to play.
- r203c (IW_HV_DIRECT=1 with the uncached arena): 21.9 pictures a second against 25.5: off as it was (the draw
  thread's unpacks 12%, other VU1 calls 22%: the direct path leaves the strips' fast paths).
- r203d (IW_PMON=1): "the performance monitor is closed to user code (PMUSERENR 00000000)" on both threads: no
  counters for an app on this Vita (a kernel plugin could open them: not done).
- r203e (IW_MOVIE_ROWDMA=1): the rows by DMA 44.5 ms a picture (2043 of 2881 pictures copied): a DMA call per row
  costs far more than the CPU's copy. The CPU's stays.
- Next: r203f (the GS queue 256 / 512 KB by turns), r203g (the draw queue 256 / 512 KB by turns; tools/prof/
  abqueue.py reads both), r203h (psp2prof, core 1 = the draw thread, 4 s from 170 s: where its time goes now).

## Build 202 (2026-11-17): the vertex arena uncached; the HD cutscenes made to fit

- r199g / r199h (199c, the same fight sequence, IW_ARENA_CACHED=0 against the cached default): the fight's pictures
  26.5 a second against 24.5 (medians; means the same), the draw thread 38.8 against 44.9 ms a drawn picture, its
  strips' vertex loops 0.82-1.11 us a vertex against 0.99-1.35; the same in the menus and the intro; the GS thread
  a few points busier (68-70%). Period by period with the same batch counts, uncached 2-4 pictures a second ahead
  throughout the fight. Why: the GS thread copies the fast path's ~1.9 MB of vertices a picture into the arena;
  cached, they went through the 2 MB L2 the four cores share and pushed out the draw thread's VIF data (dq3: 3.4 MB
  a picture, the four passes of each strip reading the same data) and the game's. Build 202: uncached by default
  (gs_gles.c; IW_ARENA_CACHED=1 the old way). The arena's records are not read back by the CPU (the ADC bits come
  from the block), so nothing reads that memory slowly. r199h against r197d: 198's NEON-to-core changes ~0 (24.5
  against 25.2 means, within run-to-run noise).
- The decoder's memory measured (201t, 12 s clips of the opening in the package): 960 x 544 with one reference
  picture and no B-pictures 11 MB (r199i: 3 + 11 + 1 = 15 of the 16 MB; played, 360 pictures, first after 0.93 s),
  B-pictures without a pyramid 13 MB (r199j: refused), as made (3 references, pyramid) 14 MB (r199k: refused).
  The 46 HD files made again by conv_hd.py with X264P=ref=1:bframes=0 (its default now) from the user's recording on
  the PC (work4 with work3's align.json and maps: no matching again; ~13 minutes on the PC's two cores): the same
  picture and sound frame counts, 957 MB (828 before). movies/hd is the new set; the old one movies/hd-196.superseded.
  They go to the Vita by USB (iw-movies-usb.sh); iwmovies.sh (the runner's Wi-Fi step) leaves movies/hd alone now
  and says how many are missing (IW_MOVIES_WIFI_HD=1 sends them over Wi-Fi as before).
- The copy of an HD picture into its 1024 x 1024 texture planes: 8.9 ms on the render thread (r199i, 360 pictures,
  at most 10.3; the 512 x 448 ones 0.6 ms): reading the player's uncached memory (183 MB/s) row by row. Fine for a
  30-a-second movie with the game idle; IW_MOVIE_ROWDMA=1 (the rows by DMA) not measured yet.
- The link to the Vita broke at ~17:37 (r199l's settings upload: "An uncertain command is pending"; r199l-n got
  nothing); r202a (the HD opening), r202e (202c's fight), r202f (IW_HV_DIRECT=1 with the uncached arena: the draw
  thread writing the vertices into the arena itself, no GS ring copy), r202g (IW_PMON=1, the counters read directly)
  wait for it, after r199o.

## Builds 200-201 (2026-11-17): the movie player's memory measured; the counters read directly

- r199a (199c): with vitaGL leaving it all, the HD opening's player still got its 3 MB and was refused the 14 MB
  block; vitaGL's CDRAM given to the decoder instead made no picture in 8 s; the 512 x 448 copy then played. Build
  200 probes the memory (plat_phycont_probe: the largest block and the total, at vitaGL's start and at each movie)
  and tries to keep an 18 MB block from the start for the player. r199bz (200c): the app has 16 MB of physically
  contiguous memory in all, before vitaGL as after ("largest block 16 MB, 16 MB in 1 MB blocks"); the 18 MB block
  cannot be kept; the HD copy refused, its 512 x 448 copy played 1.1 s later (first picture at 2.0 s, 98.5 s, 2881
  pictures, 615 us a copy). So an HD copy as made (960 x 544, x264 medium: ref 3, B-frames 3, pyramid) needs 3 + 14
  + 1 = 18 MB and cannot play on the Vita at all; the 512 x 448 one needs 2 + 10 + 1. r199i-l (201t: the build with
  four 12 s clips of the opening in the package, app0:mtest/vN, IW_MOVIES=app0:mtest/vN) measure what the decoder asks
  for: v1 960 x 544 ref 1 no B-frames, v2 960 x 544 ref 1 B-frames without pyramid, v3 960 x 544 as made, v4 768 x 432
  as made. The fit wanted: pictures + decoder + 1 <= 16 MB.
- (Files sent to the PC through the device bridge come out with a C2PA "uuid" box (5875 bytes) added to MP4s, the
  chunk offsets moved to match: the same pictures decoded (frame MD5s equal), but not the same bytes. The .bin name
  does not stop it.)
- IW_PMON through ScePerf (198, 199): loading libperf hung the game at its start (r199b: no log after the first
  shaders, the same black capture for 6 minutes). Build 201 reads the Cortex-A9's monitor registers itself (CP15
  c9: PMCR, PMSELR, PMXEVTYPER / PMXEVCNTR, PMCCNTR) on the draw thread (core 1) and the GS thread (core 3), only
  when PMUSERENR (readable from user code) says user code may: otherwise it logs that and touches nothing. r199m.
- r199g (199c, IW_ARENA_CACHED=0: the vertex arena in vitaGL's uncached memory, so that the GS thread's 1.9 MB of
  vertices a picture do not go through the shared 2 MB L2 and push the draw thread's VIF data and the game's out of
  it): the fight 26.5 pictures a second (median and mean; r197d 25.7 / 25.2), 38.8 ms a drawn picture (41.8). r199h
  (199c as it comes) separates that from 198's NEON changes.

## Build 199 (2026-11-17): the HD cutscenes did not play on the Vita

r197e / r197f (197c, the movies/hd copies on the Vita at last): the opening "plays from movies/hd/OPENING2.mp4", the
player gets its 3.7 MB of pictures (4 MB, physically contiguous memory comes by the MB) and then asks for 14 MB for
the decoder: "no physically contiguous memory for the player (14680064 bytes: 80024302)", no picture, given up after
8 s, the game told it ended. Every HD cutscene would have been 8 s of nothing. The 512 x 448 copies take 2 + 10 + 1
MB; an HD one 4 + 14 + 1. The app has 18 MB of that memory; vitaGL took 2 of it (vglInitWithCustomThreshold left
16), a pool it uses only once its main memory is full (gpu_utils.c: RAM before PHYCONT).
- plat_vita.c: vitaGL takes none of it now (the threshold 256 MB): 18 MB for the player.
- movie_gl.c: 4 picture buffers instead of 5 (an HD copy's 4 in 3 MB: 3 + 14 + 1 = 18); when the memory is short
  anyway, vitaGL's own CDRAM (vgl_memalign VGL_MEM_VRAM, already mapped; freed by vgl_free); when that fails too, the
  movie fails at once (no 8 s wait).
- movie.c: an HD copy that fails plays its 512 x 448 copy at once (the game still told it is playing), and the HD
  copies are not tried again that session. Host: IW_MOVIE_HD_FAIL=1 (a test) makes every HD copy fail: the opening
  went to movies/OPENING2.mp4 in the same step.
- r199a (199c, 150 s, no pad sequence: the opening at ~37 s) says whether the HD opening plays now, and how long its
  copies take. The counter rounds moved onto 199c (r199b-d IW_PMON=1, 2, 3, r199e IW_PMON=1 with IW_AB=vifpf);
  r198a-d cancelled before they ran.

## Build 198 (2026-11-17): what r197 said; the vertex loops' NEON-to-core moves; the ARM counters (IW_PMON)

The user freed the Vita and asked for psp2prof rounds until the game runs as fast as it can (never cores 0xF).
- r197a (IW_AB=strip) and r197b (IW_AB=vfused), by tools/prof/abparse.py: on and off the same (strip: 26.2 / 24.7
  pictures a second on / off, 40.9 / 41.9 ms a drawn picture, the paired per-KB median +0.2%; vfused -0.1%). The PC's
  -9.4% of instructions does not show on the Vita: its draw thread waits, it does not count. r197c (IW_VU_WORKER=2):
  11.4 pictures a second with the worker against 22.2 without (keep it off). r197d (197c as it comes): the fight's
  median 25.7 pictures a second, 41.8 ms a drawn picture, the draw thread 98% busy.
- r197d's own numbers say where: the strips' loops 0.9-1.35 us a vertex (6fcc31fd_150 13839 calls a second of 9
  vertices, 10.8 us a call) against the start-up bench's 53 ns a vertex transform; the long batches 0.68-0.83 us. A
  call is ~2500 cycles of overhead and ~250 a vertex: memory, not arithmetic (the start-up bench: reading memory not
  in a cache 101 MB/s, 251 with a read-ahead; the L2 536; dq3's 3.4 MB of VIF data a picture, ~1.5 MB of it from
  memory). The draw thread, sampled: the fast path's loops 44%, VIF commands 27%, handed on 8%.
- r194l's profile at the instruction: GsRef_Vif1's hottest a PLD (vif_prefetch, 9.6%), gs_stage_gif 43% on one PLD
  (the token hash's read-ahead), the long-batch loop 83% on one `vmov lr, sl, d17` (a NEON-to-core move waits for
  the NEON queue to drain: the samples pile up there).
- The generated loops (tools/vu/vunative.py VUNEON_SPLAT, vuhfp.py): a lane of a NEON register masked and splatted
  back (SPLU(VLANEU(x, n) & m), through a core register) is now done in NEON (vdup lane, vand); hv_tag_okm reads the
  tag from memory as words (a volatile read) instead of out of the NEON register the vertex loads had. The replays
  (dq3, dq4, dq5) hash the same. A few moves are left per function (the one-vertex tail, stack spills).
- IW_PMON (plat_vita.c, a test): the Cortex-A9's performance monitor through the system's ScePerf (libperf, loaded
  only when asked for; its calls made only if it loads): six events counted for the draw thread and the GS thread
  alone, read at each picture's end, rates in the perf report ("pmon draw:", "pmon gs:"). IW_PMON=1: cycles, data
  cache stall cycles, PLD stall cycles, write stall cycles, data cache refills, instructions; 2: cycles, issue empty,
  no dispatch, NEON instructions, coherent linefills missed / hit; 3: cycles, NEON clock, FP, load-store, main and
  second pipe; or six hex codes. tools/prof/pmonparse.py LOG [parity] reads them (the fight's periods, per picture
  and as a share of the cycles). Whether a retail Vita lets a homebrew count is what r198a says first.
- The HD cutscenes went on the Vita over USB at last (iw-movies-usb.sh, 46 files, 200 s): the Wi-Fi uploads timed
  out in their verify for the 43 MB and 60 MB files, then the agent's server stopped answering.
- Rounds: r198a-c 198c's fight with IW_PMON=1, 2, 3 (r198a against r197d as well), r198d IW_PMON=1 with IW_AB=vifpf
  (vif_prefetch by turns: its PLD stalls against what it saves).

## Build 197 (2026-11-17): the draw thread replayed on the PC; runs of strips; checks and vertices in one

The user (Vita away): keep running virtual tests and rewriting for speed. The fight is held by the draw thread
(r194c: 95-100% busy, ~40 ms a drawn picture, 24-26 pictures a second; the game thread 77-80% + 9% of its helpers,
the GS thread ~60%, render ~32%).
- A virtual test of the draw thread (gs.c, PC only, IW_PC_DEBUG): IW_DQREC=file:from:n[:any] records, from a fight's
  `from`th drawn picture (any picture with :any), n pictures of what the draw thread is given (each GsRef_Vif1 /
  GsRef_Gif run with its data and its place in the game's memory, each picture's end with the display registers)
  after a snapshot of the VU1 and the picture tracking; IW_DQPLAY=file[:passes] (main.c, instead of the game)
  replays it on the main thread, the GS thread throwing its queue away (IW_DQPLAY_GS=1: working it), the caches read
  through between pictures (the game wrote the data a picture earlier; IW_DQPLAY_WARM=1: not). IW_GSHASH=file: each
  picture's GS stream hashed as the GS thread walks it (the fast path's blocks by their vertices, not their padding;
  an upload whole or as a token alike), so a replay is checked against the recording's own run. tools/prof/
  dqbench.sh DIR: time a picture (5 passes), the hash per pass against the recording, callgrind's instructions (2
  passes, --toggle-collect=dqplay_pic, caches like the Vita's: 32 KB L1, 2 MB L2) and the top functions. Recordings
  in the scratchpad: dq3 (a fight, its 2400th picture on, 60 pictures, 3.4 MB of VIF data a picture), dq4 (the
  stage loading), dq5 (character select), dq1 (the Plains intro, byte hash: compare builds with each other).
- What a fight picture's draw thread does (dq3, x86 instructions): ~2900 batches, ~2000 of them a character mesh's
  strips (~9 vertices: four programs, 19b3e9d3_160, d8bfbb85_180, 9d7b9307_150, 6fcc31fd_150, the same strips drawn
  by each: the passes of the cel look and the shadow map), the vertex loops a third, the rest the runtime around
  each batch (VIF commands, checks, staging) and ~9900 NOP words, ~1050 DIRECT packets of 2-7 quadwords, ~270
  program uploads. The shadows' receivers (DATE, 97a70143) only ~1% of the batches here (build 171's 20% was a
  count by target elsewhere). LL misses ~47k lines a picture (~1.5 MB): the strips' data repeats hit the L2.
- Runs of strips (gs_core.c vif_strip_run, gs_vu1.c GsVu1_StripNext / hfp_strip_append): after a batch the fast
  path took where its unpack has it (MSCNT), the batches that follow, each a few NOPs, an UNPACK V4-32 with the same
  immediate, its data and an MSCNT, go straight to the fast path without the VIF loop and the checks that hold for
  the run; one appended to the open block of strips of the same program skips hfp_call_x's general checks. Anything
  else back to the loop. IW_STRIP_RUN=0 / IW_STRIP_LEAN=0 / IW_AB=strip (g_ab_mask2 bit 28). -5.3% then -1.6%.
- Checks and vertices in one (tools/vu/vuhfp.py vf_, VuNativeProg.ffn): vd_'s checks, the vertex loop on the
  registers and constants it just loaded (no copy into a job and back: 8-13 NEON stores and loads a batch, and an
  indirect call), then vd_'s closing stores; generated for every vd_ (333). The generator reproduces gen-usa's
  other functions byte for byte (checked). IW_VU_FUSED=0 / IW_AB=vfused (bit 30). -1.1% on the PC (more on the
  Vita: a NEON load right after a store of the same quadword).
- Short GIF runs (gs.c gs_stage_gif): a run shorter than a token's picture skips the token walk (the same
  accounting). IW_AB=gsmall (bit 29). ~0.
- The compiled programs' match (gs_vu1.c): each compiled program's native entries listed once (nat_match walked all
  ~450 for each program found, ~11000 matches a minute), and the signature memo keeps the list of programs found in
  order (rec_match's two walks of all 74 on a hit). -0.7% each.
- In all: 912 -> 826 M instructions for 120 replayed fight pictures (-9.4%), the GS stream the same as the
  recording's on dq3, dq4 and dq5 (and with the new paths off); a live PC fight 300 s fine. What is left is spread
  thin: the strips' vertex loops (vf_), the first batch of each run and the other programs (UnpackCont 22%
  inclusive), DIRECT packets 9%, MSCAL batches 7%, program uploads 4%.
- PGO profile retaken on 197's sources (pgorun2.sh: the fight loop 900 s, character select 420 s).
- Vita3K (197c, v197fight-1, the r195c fight sequence): character select's models, the Plains intro, READY, the
  fight with SSJ Goku and his aura drawn right; on the emulated ARM code the runs of strips take ~72% of the batches
  read in place ("of them in runs of strips"), the fused function on. Character select's replay (dq5) is light
  (0.5 M instructions a picture, its uploads' tokens): not where the time goes.
- Vita rounds (queue/*.hold until the user frees the Vita): r197a fight IW_AB=strip, r197b IW_AB=vfused, r197c
  IW_VU_WORKER=2 (the VU worker by turns: not measured since r115j, the render thread lighter now), r197d the fight
  as it comes (against r194c), r197e / r197f the opening movie from movies/hd (copy time; IW_MOVIE_ROWDMA=1).

## The cutscenes at 960 x 544 (build 196, 2026-11-17)

- What: the user's recording of the 24 cutscenes (one 1920 x 1080 file, AI-upscaled and made 60 pictures a second
  by drawing pictures in between) made into movies/hd/NAME.mp4 and NAME_1.mp4 (OPENING2, FD01A-FD20, ENDING; 46
  files, 828 MB) by tools/movies/conv_hd.py: each movie found in it by its sound (4 kHz, FFT cross-correlation,
  0.78-0.99), each of the disc movie's pictures matched to one of the recording's (a band DP on 96 x 72 grey
  thumbnails, the step between two pictures 0-4 of the recording's, 2 the usual; the in-between pictures lose small
  fast things, rocks, and the recording drops a picture now and then), 960 x 544 lanczos, x264 medium CRF 21 at
  most 5 Mb/s, main 3.1, 30 pictures a second, the disc movie's own sound copied (NAME: channel 0, NAME_1:
  channel 1, English for the FD movies). Durations and picture counts the same as the 512 x 448 copies'; match
  differences 4.4-8.1 on average. Not shipped (a third party's upscale of the game's movies): the user's own.
- The port (movie.c): movies/hd/NAME[_ch].mp4 played first (IW_MOVIES_HD=0: not); the game told 512 x 448 as for the
  disc's movie (g_movie_w/h) and the picture's own size kept apart (g_movie_pw/ph), the texture coordinates and the
  draw caches' keys from both (gs_gles.c). movie_gl.c: copied into 1024 x 1024 planes row by row (960 < 1024); the
  copies' time logged when a player finishes or closes (IW_MOVIE_ROWDMA=1: the rows by DMA, to compare).
- iwmovies.sh (handoff/) sends movies/hd to ux0:data/iw/movies/hd too (OPENING2 first, then the rest).
- Vita3K (196c, v196hd-1): OPENING2 from movies/hd, 960x544, first picture after 91 ms, colours right, fills the
  screen. On the Vita: to see the copies' time ("movie: finished: N pictures copied, X us each"), whether the
  player's 5 pictures of 960 x 544 (~4 MB of physically contiguous memory) are given, and the movie's smoothness.

## The clouds' flicker found (r194v2-r194xh, 2026-11-15) and fixed (195g); manumastro's BT3 work looked at (195h)

Resumed 2026-11-17: r194xi (195h): the GXM cache leaves out 70% of the draws' state calls (~1950 a list in a fight,
~800 made), the render thread's time a list unchanged (14-16 ms either way, fights of 55-65k vertices a picture at
16-23 pictures, the draw thread 92-99% busy: it is what holds a fight); kept, harmless. Character select's bottom row
no blinks again, stage select 77. r195c (195c, the sequence of r194c): the Plains intro's cross fade (1ddea0) at 43.7,
43.2 and 53.2 pictures a second (r194c: 14.1), 111-114 uploads a second of one colour kept as fills, 0-10 KB/s copied.
r195x's settings were not sent (the agent's uncertain command): no A/B; r195s's profile request not taken (the
connection lost). Build 195 (p, m) made from 0638c74: 194's start, skips, bubble and leg fixes, the intro's fills,
the sprite clip, the GXM cache. Vita3K: 195p boots, its logos and the opening movie play.

Paused here (the user, 05:56): queued on the PC when paused: r194xi (195h: the GXM cache's calls and the render
thread per list, the flicker windows), r195c / r195x (195c, IW_UNI_UPLOAD on / off: the Plains intro's pictures a
second against r194c's 14.1), r195s (the GS thread's profile on core 0). Next: read those; then the release build
195 (p and m, from efb95de and after) with the sprite clip, the GXM cache if r194xi shows no harm, the intro's
uploads; the user's install line `bash iw-usb.sh 195p`.

- What it was: character and stage select's bottom cloud band, five sprites of one picture (tex 1019, x -438..946,
  y 363..452 on the 512 x 448 frame of a 512-wide, 512-row target), one depth, GEQUAL, depth written, scrolling. In
  single pictures one sprite was missing (IW_GRID_DUMP's crops, 195f, gdump.py: the dark picture's difference with the
  one before is that sprite's cloud, whole), at the same cloud positions in run after run (r194t and r194xe the same
  values 8 steps apart; r194xd's per-picture notes the same for dark and normal pictures: 2 lists, 3 scenes, no
  arena flush, no no-op draw). Not the read of the grid (r194xe read it in the display callback, as shown), not the
  valid region / scene plan / zclear / depth keep / menu async / menu decimation / no-op draws / hoist / box bake /
  the mirror's still references (SH_STILL) / the fragment programs' precision, box variants or the general program
  (r194t, u, v2, y1-y5, x, z1, xf1-xf3: all still flickered). The PC never did it with every step drawn (csz5, csz6).
  The sprite lowest in the band reaches 4 rows below the target's frame, three of them past its sides: the GPU cut
  them itself.
- The fix (195g, gs_gles.c sprite_clip): a sprite's two triangles cut on the CPU to the box of its target and scissor
  (a GS pixel past the scissor; the GL scissor trims as before), s / q along x and t along y in proportion. r194xh:
  character select's bottom row without a blink (r194x: 55 cells), stage select 103 cell blinks in all, a few at the
  bottom (r194x: 378, the bottom row all blinking). Host pictures the same (the portraits, which reach past the
  sides too, unchanged). IW_SPRITE_CLIP=0: not.
- manumastro's BT3 pull request (arielxflores/Tenkaichi3Decomp-Vita #6, 1.2.3): his vitaGL patch that leaves out a
  draw's GXM state calls that set what is set already (programs, textures, vertex streams; all set again when a scene
  begins) is in vitagl-iw.patch now (195h; IW_GXM_CACHE=0: off; the render line counts the calls); BT3: 45% of those
  calls left out, its render thread 4% less busy. The rest: the shader bank and half-precision effects this port has;
  the fourth core's upload-hash helper (this port's GS thread is on the fourth core already); screen-filling effects at
  a quarter of the pixels (the GPU is not what holds a fight here: 23 ms a list against 41 ms a picture, the render
  thread 14 ms); the stage's kept parts and the game naming its meshes to the renderer (the decompilation's knowledge;
  this port is a recompilation: not as such).

## r194 on the Vita (2026-11-15 morning) and build 195: the stage intro's cross fade cheap

The user installed 194p and freed the Vita; the runner ran r194c, f, l, m, n, q, s, then t-w and r195c / s / x.
- The start (r194c, a test build, with the measurements): the game's first step 6.37 s after the launch, its dark
  start 0.28 s (step 221), the first logo at 6.66 s; the pad sequence's START at the movie (2069) -> the title in
  0.45 s (the skip's fast steps). Programs from the memory card (33).
- The fight (r194c, Plains): 60 steps a second, 23-26 pictures (mean 24.1 over 45 periods; r167: 22.3), the draw
  thread 85-107% busy, ~40 ms a drawn picture; the GPU 22.7 ms a list (median; r167 27-30). r194n (IW_ZCLEAR=0
  IW_NOOP_BLACK=0): 24.0 ms, 23.5 pictures: 193's depth clear saves ~1.4 ms of the GPU a fight picture.
- The stage intro (r194c's 16th period, ~75-80 s): 14.1 pictures a second (the fight 24). The game thread's tasks
  890 ms/s, "BG CROSS FADE" (0x1ddea0) 716 of them: its drawn steps 58 ms long; the GS thread 42% in uploads (676
  ms/s, 1.35 MB a drawn picture: the 512 x 448 read back, zeros, written into 070 in seven strips every drawn step,
  plus the new shot's), the draw thread waiting for the GS thread 48%, the game for room 21%. Build 195: such an
  upload (into a target, 32-bit, collected in pieces) is checked piece by piece and, when one word all over, neither
  copied nor hashed: the pages filled, and GsGpu_Transfer told its colour (g_xfer_solid: no malloc, copy or scan);
  and no target upload is hashed any more (its hash was never asked for). Host with the Vita's 256 KB GS queue
  (IW_GQ_KB=256): the intro's uploads 20-22 MB/s copied -> 0, the GS thread's time in them 22-29 ms/s -> 5-6, 90-135
  of them a second; the intro's dissolves drawn as before (from black). IW_UNI_UPLOAD=0: as before. r195c / r195x
  (the same, IW_UNI_UPLOAD=0) measure it on the Vita.
- The profiler: every Wi-Fi capture so far stops the game 3-4 s in (r194l, r194q, r167d, as r117a: the port's
  threads 0% from 4 s to the end, the log's periods 0.2-0.6 pictures a second through it): only a capture's first
  4 s are the game's. p2pf_check.py now says so ("THE GAME STOPPED 4 s INTO IT"); iwprof_report.py --to 3.9 reads
  just that. Core 3 (the GS thread, the fourth core) is not in a capture at all (r194s, 0x8: no process of the
  game's). r195s profiles the GS thread with IW_CORE3=0 (on core 0, 0x1), 4 s at the intro. r194m: the request's
  upload failed once (Wi-Fi -4): iwtest.sh now tries it three times (iwtest.sh.bak194 the old one; changed in place
  only past the running round's place in the file, bash reads a script as it goes).
- The fight's draw thread, r194l's first 4 s: GsRef_Vif1 25% of the core (its hottest 32 bytes vif_prefetch's PLD
  loop, ~10% of it), gs_stage_gif 7.4%, the native loops (vl_*) ~25%, rec_match 3.3%, ref_process 2.6%, memcmp /
  memmove 1.3% each. The game thread at the fight's start (r194q's first 4 s): gs_dq_shadow 5.5%, gs_vif1_mix_tag
  4%, dma_kick 3.8%, skin_group 2.8%, guest code spread thin.
- The clouds' flicker (r194f, IW_SCREEN_GRID): seen on the Vita at last. Character select (steps 3951-4249, 30
  pictures a second): the bottom row of cells (y 510-539 of 544), x 420-570, now and then a picture 15-20 darker
  (80 -> 62 -> 81): the "SELECT Guide" legend's panel (tex 735, x 189-325 y 411-441 of 512 x 448) over the clouds.
  Its window 2 (5100-5249) fell in the fight's loading, not stage select (this sequence's steps: stage select 4634).
  The bottom 32 rows of the 544 are the last tile row of the target (GXM tiles 32 x 32): r194t (IW_VALID_REGION=0),
  r194u (IW_SCENE_PLAN=0), r194v (IW_ZCLEAR=0) and r194w (none) with windows 3950 and 4640 tell which.

## Build 194 (2026-11-15): what the user saw playing 193p; the start quicker; the profiler rounds checked

The user (193p by hand): a long black screen before the logos; wants Cross / START to skip the logos, notices and the
opening movie to the start screen; the "s" of the main menu's "settings" bubble still cut on its right; character
select's and stage select's clouds still flickering; part of Goku's leg left at the screen's left edge going from
character select to stage select; frame dips in the Plains stage intro. And: would automatic psp2prof rounds help.

- The black start (tasks.c, kernel.c, gs.c): from the game's first step to its first logo (160 steps: its first
  load, the memory card's check, its fades; 2.7 s at the video rate, all black) the vertical blank that ends a step
  comes as soon as the game waits for its flip (kernel.c's timer thread: g_start_fast) and those pictures are not
  drawn (gs.c pic_start: skipped, as the picture skip's, uploads kept). Host: the first logo 0.32-0.35 s after the
  launch (was ~2.9). IW_START_FAST=0: at the video rate. At most 900 steps. "start:" lines in the log: the
  milestones in ms after the launch (the Vita's process clock), for the Vita to say how long its black is.
- Cross / START until the title's "Press Start" first comes up (pad.c -> tasks.c intro_pad / intro_task): the logos
  (Splash_Update 0x2c50f0: the logo shown becomes the last, faded out at once; the table at 0x47cb50 has a per-logo
  START flag the game never set), the opening movie and the title's intro (START given every other read while
  0x2df060 / 0x2da630 run: the game's own skips), with the steps from the logos' end to the title's intro fast and the
  screen black (g_start_fast 2: one picture drawn, the present black). Host: press -> "Press Start" 0.3-0.6 s; the
  press during the legal text or the movie; not pressed, everything plays as before. A press given after the
  intro ended was taken by "Press Start" (to the main menu): injected only while the intro ran in the step just
  run. Later openings (the title left alone): Cross skips them as START does. IW_INTRO_SKIP=0: none of it.
- The "settings" bubble: the picture (DATA_USA.AFS #100 picture 6, 184 x 104) is drawn by its texels' edges (u 0 to
  184, into 157 pixels), not their centres, so sprite_whole never applied, while text_relief had moved it a texel
  right in its texture: the quad showed the soft left column and lost the picture's last column (the s's right
  side). Now such a picture's quad reads a texel on and is a texel wider each side. And text_relief's outer
  columns come from the same letter elsewhere in the picture when it is there (the "s" of "as" ends before a space:
  the edge's s is whole, nothing outside it), the 40% copy only otherwise. Host: the s whole and round.
- Goku's leg: Menu_CharPreview_Draw (0x2be530) slides a chosen fighter 20 units out (+0xb8, 2 a step); in 16:9 the
  picture shows more at its sides and the left one's back foot (x 0-10 of 512) stayed at the edge until stage
  select (not in 4:3: IW_WIDE=0 host). tasks.c model_slide_wide: in 16:9 the slide goes on to 32, one coming back
  starts from 32. Host: the edge clean from the slide's end to stage select.
- The profiler rounds: r168d's capture (3253 samples, "done, 0 dropped") has no sample of the game: core 1 idle 99%,
  only the kernel's modules listed, while the game's log shows the fight running through it; nobody noticed, and
  168c's ELF went in the source recovery (build/elfs holds placeholders), so nothing could have named it anyway.
  Usable Vita fight profiles so far: r108a's last 8 s and r167d (the title's demo, the settings upload having timed
  out). tools/prof/p2pf_check.py reads a capture without an ELF (the port's share, its threads); iwtest.sh runs it
  after a profiling round into test-<name>/prof-check.txt (iwtest.sh.bak193 the old one). Each build's ELF kept on
  the PC from now (iw-results/elfs/iw-NNNc.elf) for iwprof_report.py, which now takes llvm-nm or nm when the
  VitaSDK's is not there.
- The shader bank (vita/shaders -> app0:shaders, 59 programs, 240 KB): the programs the start-up list compiles
  (37) and Dragon Mission's field's (22 more), as Vita3K made them with the user's libshacccg (the same module, so
  the same GXPs: two runs' 37 identical byte for byte). gs_gles.c prog_load already looked there after the memory
  card. A new install or a build whose shader sources changed (192, 193) compiled all 37 at its first start, half a
  second or more each, while the screen was black: that, more than the game's own 2.7 s, is likely what 193p's
  first start showed. To refresh after a shader change: emu_iw.sh runs of the menus and a Dragon Mission field,
  their shaders/*.bin into vita/shaders (old keys are dead weight only).
- A play build (IW_PLAY) skips the start's measurements (locks, memcpy / NEON / DMA, the clock, the L2, the unpacks'
  copy: ~0.6 s on the Vita, logged only); plat_copy_init's DMA check stays (it decides).
- The clouds' flicker (character select's bottom middle, stage select's bottom left): Vita3K does not show it either
  (194a, 150 screenshots of character select: the band only scrolls and fades, a few pixels a picture). Not
  precision (vitaGL's translator defines lowp / mediump / highp away and vec4 as float4; fastprecision off). Still
  only the Vita: rounds r194f / r194g (IW_SCREEN_GRID, 150 shown pictures of each screen read back) are the way to
  see it, or a phone video from the user. The band is one draw (5 sprites, tex 1019, x -149..553 of 512, y 363-452,
  ABCD 0101, its alpha changing 61-121 as the clouds fade, depth GEQUAL written, REGION_CLAMP, no upload in the
  lists): an uneven picture pace in the menus (the menu decimation drops steps) would make its slow scroll judder.
- The Plains intro's dips: nothing new on the host (its own fights are 16-22 drawn a second on this 2-core VM, the
  intro as the fight); r178a-h / r194c measure it on the Vita (the fight sequence plays the intro), r194q profiles
  the draw thread from 140 s (a guess at the intro's window; the log's tasks lines say where it fell).
- Checks: host: the dark start 0.18-0.2 s, skip from the legal text / the movie to "Press Start" in 0.3-0.6 s, no
  press plays everything (logos to step 2004, the movie, the title); the "settings" s; the leg. Vita3K (194a): the
  dark start 0.74 s, the skip to "Press Start" 6.6 s (the emulated movie player slow to stop: the fast steps' cap is
  8 s, not steps), the legal text then black then the title; the "settings" s whole; character select, the slide,
  stage select drawn right.
- Rounds r194b-q = r193b-p on 194c (r193 superseded) plus r194q (psp2prof 0x2 from 140 s).

iw-vita-193c / 193p / 193m, APP_VER 01.93. Rounds r193a-m = r192a-m on 193c (r192a-m superseded), r193n the fight
with IW_ZCLEAR=0 IW_NOOP_BLACK=0 (against r193c's GPU lines), r193o Dragon Mission's field with IW_GPU_PROF=120,
r193p the same with IW_NOOP_BLACK=0 (against r193o).

The user: "scan our DBZ Burst Limit, Nitronic Rush, Conduit 2, BT3, Daxter, SCP:CB, Destroy All Humans! 2 Vita chats
and run virtual tests for any optimizations or improvements you could make to Infinite World". What they had, and
where this port stands on each:
- Already here: the recompiler's calls store only what the callee reads and reload only what it writes and the
  caller still needs (DAH2's b27/b36 masked reloads, Conduit 2's interprocedural liveness: emit.py's sin / sout /
  saved, the hi halves too); PGO and ThinLTO (MH3 via Conduit 2 / BT3); threads made on their final cores and the
  fourth core (CapUnlocker); three display buffers (MH3's presentation, Nitronic Rush): vitaGL's default here;
  the program cache on the memory card (BT3, Nitronic Rush); no discard without the alpha test (Burst Limit's big
  win: k_fs_var since the variants); clocks 444/222/222 kept up (BT3, SCP); a PC build for virtual runs (all).
- Not taken: Conduit 2's vertex cache (the VU programs' output changes every picture), the projective read for the
  3D divided variants (texture2DProj: the same 8 instructions, still a dependent read), lowp varyings (vitaGL
  ignores the qualifier), the barriers in the GS rings (gs.c's publish / consume: 3 dmb a publish, MH3's lesson,
  but a few thousand a second here, not millions; no way to time them without the Vita), qemu-arm instruction
  counts (Daxter): the draw thread's cost is native code already profiled on the Vita (r167d).
- Taken (shader sweep in Vita3K with the Vita's compiler, as Burst Limit counts its programs):
  - the vertex colour as a half4 varying in the variants without the alpha test (untextured 4 -> 2 instructions a
    pixel, FIX 4 -> 3; with the alpha test it cost 1-2 more): weighted fragment work -12%;
  - the colour grade (k_grade_lin_fs, every pixel of every picture) as three rows of a 3 x 4 matrix: 11 -> 8
    (the half version 7, not taken: an 8-bit step off now and then); the same picture (11 of 3 million channel
    values a step apart, float rounding);
  - BT3's "useless full-screen drawing skipped" and "alpha-only passes": the fights' first draw on the frame each
    picture (a sprite over all of it, ABCD 2 2 2 1 FIX: the colour and alpha kept, the depth written 0) is the depth
    clear it is: zclear_draw, glClear's depth clear under the same scissor, which vitaGL draws with the fragment
    program off (IW_ZCLEAR=0: drawn); Dragon Mission's fields draw a black sprite over the frame each picture
    (ABCD 0 2 0 1: the colour kept, alpha 0x80 written) that nothing reads before the next clear overwrites it
    (the frame copy reads the colour only): noop_draw's black_src left out (IW_NOOP_BLACK=0: drawn).
- Measured: the Vita compiler's counts (Vita3K sweep, 193c's own sources) against 192's first sweep, weighted by a
  fight's and a field's pixels: fragment instructions -26.6% (192's min(c, 1) and 193's half colour); 000 5 -> 2,
  100 5 -> 3, 0c9 6 -> 5, 089 / 049 9 -> 8, 0e9 17 -> 16, the grade 11 -> 8. Plus, in GPU passes: a fight
  picture's full-screen FIX quad (its fragment work and blend) now a depth-only clear; a field picture's black
  alpha quad gone.
- Checks: every program builds on the PC and with the Vita's compiler; the grade's rows against the old formula
  over a million colours: 11 channel values of 3 million a step apart. The two left-out passes by construction
  (the same depth under the same scissor, vitaGL's glClear read: depth only, the fragment program off, its state
  restored after; the alpha quad written over before anything reads it). PC runs of a fight and the field draw
  right, but they are no pixel check: two PC runs of the same sequence are not at the same picture at the same step
  (the fights' AI, the field's intro), so 191 against 193 by pixels could not be done. Vita3K: 193c through the
  title, stage select, a fight's READY, Kaioken / SSJ fighters, a Kamehameha, the HUD, and Dragon Mission's first
  field with Goku, his aura, the orb counter, the paths and mountains. Vita3K shows no fighters' shadows, for 191c
  just as for 193c (the Vita draws them: r167a's captures): the emulator's, as its black top 80 rows are. Vita3K
  failed once making a 2760 x 622 target in the menus (SCE_GXM_ERROR_DRIVER, then a crash); the same run again went
  through: the emulator's too.

## Build 192 (2026-11-14): the GPU programs cut by the Vita compiler's own counts

iw-vita-192c.vpk / 192p (IW_PLAY) / 192m (+ 4x multisampling), APP_VER 01.92. Rounds r192a-m = r191a-m on 192c.

- The shader sweep ran in Vita3K (the user's saved a01f2b1 build and libshacccg.suprx, from the Burst Limit folder
  with their permission; tools/vita/emu_iw.sh): 191c's 99 programs and 192's all compiled by the Vita's compiler.
  Per pixel: the alpha-tested variants 75-96 instructions against 4-13 for the rest (the seven-way chain on
  uniforms), ~30% of the fragment work of a fight and the field by IW_VAR_STATS's pixels; every vertex program 46.
- 192 (in k_vs / k_fs_var, gc_atest, vs_for): the alpha test as one interval test (u_atv; 0e9 77 -> 17, 069 81 ->
  21, 0f9 80 -> 21, 469 96 -> 36); the final clamp as min(c, 1) (every colour here is >= 0: one instruction fewer
  everywhere, 000 5 -> 4); a vertex program per variant writing only the varyings its fragment program reads (46 ->
  15 untextured, 27-28 3D, 45 2D with the box; output words 20 -> 8-16). Weighted by the fight's and the field's
  pixels and vertices: fragment instructions -27% (before the min), vertex -50%. lowp varyings: no change (vitaGL
  ignores the qualifier), not taken.
- Checks: the alpha test's two forms over every ATST / AREF and 600k alphas (vertex n/128, texture t/255 in half
  precision x 255/128, a fine sweep 0-6): no difference (gs_gles.c's comment has why: the alphas never land on an
  integer of x). min(c, 1) for clamp(c, 0, 1): every colour is >= 0. Every program builds on the PC (Mesa) and on
  the Vita's compiler (192c's sweep: 0e9 17, 000 4, ...; with the min, fragment -30% or so). 192c in Vita3K
  through the title, character select, the attract fights and a CPU fight (the fight sequence with START pressed
  until the main menu comes, below) in their colours: alpha-tested tree leaves, the HUD, the auras, a Dragon Fist
  (its cyan power-up flash and the dragon). 192p boots in Vita3K and compiles its 37 programs. Vita3K shows every
  picture 960 x 464 with its top 80 rows black, 190 and 191 alike: the emulator's, not the game's (the Vita's
  pictures are whole); its timing is no measure (a fight ~9 steps a second).
- The rounds' fight sequence: START at the title now pressed until the main menu comes (start/?2c3ff0): a single
  press 20 steps after the fade was missed by two PC runs and the emulator (the title then waits forever).
- The PC pixel check of 191 against 192 (zrunb.sh with BIN=) did not get far: both PC runs stuck at the title (the
  press above); a fight comparison with the new sequence is still to do.

## Build 191 (2026-11-14): measuring the GPU programs without the Vita

iw-vita-191c.vpk (test build only: nothing a player sees changed, 190p stays the play build), APP_VER 01.91.
Rounds r191a-m (r190 superseded): r191a the shader sweep on the Vita, r191b the fight with IW_VGL_PARAM_MB=32 against
r191c (= r190a, the same fight with the default 16 MB), r191c-m = r190a-k on 191c.

- From the Burst Limit chat (the user: "scan our DBZ Burst Limit Vita chat and run virtual tests"): that port found
  its GPU time by counting the instructions of every compiled program, compiled by the user's libshacccg.suprx in
  Vita3K (a01f2b1, which they saved as vita3k-a01f2b1-linux-x64.tar.gz in their Burst Limit folder), and its big
  win was the same as this port's build 6x one (no discard unless the alpha test is on: k_fs_var already has it).
- The shader sweep (gs_gles.c shader_sweep, not in play builds): env.txt IW_SHADER_SWEEP=1 compiles every program in
  ux0:data/iw/sweep/list.txt, else app0:sweep (SWEEP_DIR=dir at make packs a folder into the VPK), right after the
  GL starts; each program's two GXP headers go to the log ("sweep: NAME vertex: n instructions, t temps, PA, SA,
  secondary, direct / dependent texture reads; fragment: ..."), its binary to NAME.bin where the folder is
  writable; then the process ends (IW_SHADER_SWEEP_EXIT=0: not). Any GLSL can be measured that way with no build of
  its own. tools/vita/gxpsweep.py gen writes the sources exactly as the Vita build makes them (k_vs, k_fs_var with
  the variant's #defines, HALF 1, MIPBIAS -1.00; --host: the PC's way, for Mesa), stats / cmp read the .bin files or
  the log, weighted by IW_VAR_STATS. tools/vita/emu_iw.sh runs a VPK in Vita3K headless (the disc linked,
  env.txt, the sweep folder, libshacccg.suprx in ur0:data). 191c packs /root/emu/sweep191 (tools/vita mksweep set,
  99 programs): v = the 33 variants the logs show (menus, fights, the prewarm list) and the blits; a = the alpha
  test as one interval test (u_atv: (x - lo) * (hi - x) * sign < 0 discards; floor(a) in [lo, hi] is x = a*128+0.5
  in [lo, hi + 1), the alphas never land on an integer) instead of the seven-way chain; n = no clamp at the end
  (expected to cost correctness under blending: the patcher blends in the shader); h = lowp colour and fog
  varyings; s = a vertex program per variant writing only the varyings its fragment program reads (untextured: no
  v_tc / v_box / v_fog; 3D: no v_box), the fragment program's varyings guarded the same way. All 99 build on the PC
  (Mesa) with --host sources. Not yet run on the Vita or in Vita3K (the user's Vita busy; the emulator's tarball
  and libshacccg.suprx are in the Burst Limit folder, out of this chat's reach until copied to iw-results/tools).
- IW_VAR_STATS=n (PC): every n lists the variants' draws, vertices and covered pixels (GS pixels, triangles clipped
  to the scissor's box, overdraw counted), and by target and blend. A fight picture (cs_seq, steps 9600-21000):
  2.30 M GS pixels (x 1.82 on the Vita's 960 x 544), 000 (untextured) 38% with ~30k vertices, 089 (3D divided)
  14.5%, 0c9 (3D direct) 14.3%, 0c3 (the frame copy, 8 strips) 10%, 100 (a fixed-alpha untextured 512 x 448 quad,
  one a picture) 9.9%, 0e9 (3D direct, alpha test) 7.3%, 049 2.7%, 2c9 2.3% (144 draws). Dragon Mission's first
  field (seq_dmfield): 2.57 M, 000 34% (two untextured blended full-screen quads a picture, 459k, and the ground
  pieces), 0c9 blended 21%, 049 10%, 099 (3D, fog) 9.7% with 24k vertices, the copy and the 100 quad as in fights.
  So the fragment programs of 000, 089, 0c9 and 0e9 and the three full-screen quads (two in the field, one
  everywhere) are where an instruction saved counts.
- IW_VGL_PARAM_MB=n (4-64, a test): GXM's parameter buffer (vitaGL default 16 MB): too small and a scene renders
  in parts (Burst Limit's fight lost ~250 ms a frame to it); r191b against r191c says whether the fight's 070 scene
  (14-27 ms in r167/186p) changes.
- The host's GS reference renderer (BT3_GS=1) cannot check Dragon Mission's field: started mid-run it shows only
  the clear (the field's 3D comes through the homogeneous fast path, which goes to the GPU back end, not the GIF).
  The field on the PC (dmf191 shots: the crater intro, Goku with his aura, the plain, the HUD) draws right.

## Build 167 (2026-11-04): the GPU's side, and what the picture still lacked

- The GPU is nearly as busy as the CPU in a fight: r152a's samples ("gpu: list" lines, IW_GPU_PROF) put a fight
  picture at 36-52 ms of GPU time (070 11-17 + 5-7 + 7-15 ms, two shadow maps 2 ms each, the game's copy into 000
  1.6, the screen 2.4) at ~20 drawn a second: 70-100% of the GPU. So the GPU's work counts now, not only the draw
  thread's.
- Shadow maps drawn first (gs_gles.c hoist_segments): each player's shadow map (target 150: a clear, the
  silhouette) was drawn between pieces of the frame, so the frame took three scenes, its colour and depth (2.2 MB
  each) stored and loaded back twice a picture. Now runs of draws into another target that start by clearing what
  they draw and read no target go to the list's start, each but the last into a renamed copy (fbp 0x10000 | fbp <<
  4 | k) that the draws reading it before the next run read instead: the frame in one scene (host IW_SEG_LOG:
  "11500 x283, 150 x264, 070 x2122 r11500,150,000, 000 x16"). Not across other ops (uploads, copies), not when
  something reads the target before its first run, never the frame shown. Host IW_TWICE=n,hoist (each n-th list
  drawn in the game's order and then hoisted, both read back): 0 pixels different, except lists whose frame reads
  the last picture (000: the after-images), where drawing twice is not a fair test. IW_HOIST=0 off, IW_AB=hoist by
  turns; the render line counts "runs drawn first". The Vita's gpu lines should show 070 once a fight picture.
- Scenes planned as they begin (scene_plan): a target's scene covers the rows its own draws' scissors reach (448 for
  a fight's frame; before, the most any scene had reached: 480 once the title screen had drawn there), and when its
  first draw that touches depth clears it (sprites over the whole region, depth written, ZTST ALWAYS: a fight's
  first draw, and each shadow map's clear) the depth is not loaded at the scene (still stored): with the hoisting a
  fight picture's 070, 150 and its copy load no depth. The render line counts "without its load" (host fight: 3.0
  a list: the frame and the two shadow maps). IW_SCENE_PLAN=0: as before; IW_DEPTH_KEEP=1: always loaded and stored.
- The profile's build now has the Vita's shape in more hot functions (scratchpad shape_cmp.sh file.c compiles both
  and compares the PGO hashes): GsGpu_Packed and hv_from_soa have plain C twins of their NEON paths on the PC
  (packed_vertex_neon, the four-at-a-time loop), draw_list's / dma_kick's / dma_to's / kernel_vblank's /
  gs_dq_shadow_body's PC checks and logs are under IW_PC_DEBUG (the PC arena upload in a helper), prog_for's and
  target_region's ?: out of their platform blocks. Still different: the NEON copies and hashes (qcopy, qcopy_pf,
  bytes_equal, hash_blocks, qcopy_ahead), the Vita-only profiling and pacing, hfp_post (the VU worker, off).
- The shadows' ground drawn again only where the shadow map reaches (shadow_cull): each shadow is the stage's ground
  pieces drawn again whole (host: 58 draws a fight picture, their boxes 28 screens' worth), cut down to the patch
  under the player by the alpha test only after the GPU has shaded every pixel (a discard). A triangle whose three
  corners all project outside the map on the same side (s / q or t / q all under 0 or all over 1, q above 0) can
  show none of the shadow (the map's edge is its clear), so its indices are left out before the list's indices go
  to the GPU: host demo fight, ~660 of ~668 shadow triangles a picture left out (98.5%). Each vertex's place is
  read once (twelve bytes from the arena, uncached on the Vita: one 16-byte NEON read). Host IW_TWICE=n,scull:
  0 pixels different (bar lists that read the last picture or continue the last list's frame, where drawing twice
  is no test). IW_SHADOW_CULL=0: not; IW_AB=scull by turns; the render line: "n of m shadow triangles left out".
  With it the shadows' two passes (below) cost little.
- The shadows' destination alpha test (date_mode 3, the draw loop's date3): the shadow is the ground drawn again
  with the shadow map projected on it, Cs * As + Cd * (1 - As), TEST 5c00d (DATE, DATM 1, ATE GREATER 0): only
  where the frame's alpha is 0x80 (the ground writes it), the shadow's own alpha (under 0x80) written where drawn,
  so a pixel is darkened once however many ground pieces cover it. GL has no such test and the blend's destination
  factor is neither 1 nor 0 (build 152's trick needs one): two passes, the alpha made P * As (alpha only; P = Ad,
  or 1 - Ad for DATM 0), then the colour Cs * Ad' + Cd * (1 - Ad'). Host IW_TWICE=n,date3: in ~8% of a fight's
  pictures a patch of shadow over two ground pieces was darkened twice (RGB 62,67,27 against 79,86,32 once); same
  elsewhere. Costs 30-60 more small draws a picture (the alpha passes) over the shadowed ground: IW_AB=date3 on the
  Vita says what it costs; IW_DATE=1: the shadows' test undone again.
- Mipmaps for the 3D textures (mip_3d, mip_bias): the game asks for none (TEX1.MXL 0 throughout: host log "GS:
  mipmaps asked for" never fired), so grass, cliffs and buildings far off shimmered. A texture first decoded for a
  homogeneous draw, 16x16 or more, gets mipmaps at its upload (vitaGL glGenerateMipmap: the transfer engine), read
  by 3D draws that filter bilinearly and have no alpha test (leaves and fences would thin out), from the nearest
  level a level sharper than the GPU's pick (LOD bias -1 in the fragment program, texture2D's bias: with the GPU's
  own pick the far mountains and cliffs went visibly soft next to the PS2's picture, host IW_TWICE=n,mip). Also
  kinder to the GPU's texture cache. IW_MIP=0 none, 1 trilinear, 2 the nearest level (default); IW_MIP_BIAS;
  IW_AB=mip by turns. The render line: "uploads (n mipmapped)".
- Upscaled 2D with nearest texels read sharp (sharp_2d, fragment variant PV_SHARP): a texel 1 or 2 screen pixels by
  turns at 1.875 x 1.214 is uneven; read with the bilinear filter at coordinates held on a texel's centre except
  within a screen pixel of its edge (dFdx / dFdy, vitaGL's ddx / ddy). Only 2D draws whose vertices all have their
  box, from uploaded textures, with TEX1 nearest: the host's logs show the game filters nearly all of its 2D
  bilinearly (menus, HUD, lettering), so it touches few draws (the cel shading's ramps are 3D and nearest, left
  alone). IW_SHARP=0: nearest. tools/cg/cgcheck.py also checks the box / half / sharp / bias / colour-times-alpha
  variants now (all build under cgc).
- PC tools: IW_TWICE=n,what (hoist / date3 / mip / sharp; IW_TWICE_DIR, IW_TWICE_FROM, IW_TWICE_MAXPX), IW_SEG_LOG=n.
  PC logs, once each, of what the GPU's path does not model: DIMX / DTHE / COLCLAMP 0 / PABE / FBA 1
  (gs_core.c gs_unmodelled), PRIM.AA1, TEX1 mipmaps: none fired from boot through the menus, character select,
  stage select and fights.
- PGO profile retaken on 167's sources (build/host-pgogen: the an85 sequence into the fight loop, 900 s, and
  character select with the cursor going round, 420 s, merged: scratchpad pgorun.sh).
- Queue for 167 (tools/vita/queue, iw-results/queue-ready): r167a 167c fight IW_AB=mip, r167b 167 (gcc) the same
  (gcc against clang PGO), r167c character select IW_AB=mdec, r167d / r167e psp2prof on the draw / game thread
  (0x2 / 0x4, never 0xF), r167f fight IW_AB=date3, r167g fight IW_AB=hoist, r167i fight IW_AB=scull (the fights with IW_GPU_PROF=120: a
  GPU sample every 120 lists), r167h fight with IW_GPU_PROF=300 IW_GPU_PROF_CHUNKS=12 ("gpu chunk" lines: a profiled
  picture cut into ~12 scenes, each with its time and what its draws are: where the GPU's time goes; each cut adds
  a store and a load). They supersede r166a-e (167 is 166 plus the above). Look at the gpu lines (070 in one
  scene; the GPU's ms a picture against r152a's 36-52), drawn a second, the shadows (no darker patches), the far
  ground (no shimmer, not soft), and everything listed below.

## Build 190 (2026-11-13): Dragon Mission's field pause again; the Square prompt smaller

iw-vita-190c.vpk (md5 717aa747), iw-vita-190p.vpk (IW_PLAY, md5 23362a62), iw-vita-190m.vpk (+ 4x multisampling, md5
3fd457ee), APP_VER 01.90.
Rounds r190a-k = r189a-k on 190c (r189 superseded).

- The user (189p): the quick menu (several times, the LiveArea and back) and the fight's music fine. Still no text
  on Dragon Mission's third-person pause; "some rendering issues" in those fields (asked what they look like).
- The pause: build 182's recompiler fix (emit.py: the saved registers a function stores in its own frame stored
  back at its exits too) was lost with the source: the recovered emit.py's nocs had only sout_f. The host, the
  first mission's field, Start (seq_dmpause2: +1300 after the field's task): the game hung at once in 0x287640
  (read16 at unmapped addresses, millions of lines). Back now (self.saved from analyze_cs, nocs takes saved_f); all
  96 code files generated again; the host: the pause with "Pause / Continue Mission / Invert Vertical Camera
  Controls OFF / Invert Horizontal ... / Retry Mission / Map / Main Menu". The PGO profile is 183's (the stores at
  exits leave the control flow, which the profile's hashes are of, as it was: code_052.c with
  -Wprofile-instr-out-of-date, 3 of 228 functions mismatched; code_010.c none).
- The fights' quick-time prompt (the user: "make the square button prompt and yellow clash shape smaller, as
  Tenkaichi 3 shows them"): gs_gles.c prompt_shrink: sprites from the HUD picture tex_patch.c knows (Slot.patched),
  from its stick cells (rows 0-95: the Square button) or the star below them (the yellow shape), drawn at 0.65 of
  their size about their own centres (the button stays on the star's middle). IW_PROMPT_SCALE=n (1: as the game).
  Host IW_TEST_LEVER=9500,1: both corners' prompts smaller, in their corners.

## Build 189 (2026-11-13): "Controls" everywhere it said "Controller"; the GS thread below the shell

iw-vita-189c.vpk (md5 721d2718), iw-vita-189p.vpk (IW_PLAY, md5 492c91b3), iw-vita-189m.vpk (+ 4x multisampling, md5
a43cf9ec), APP_VER 01.89.
Rounds r189a-k = r188a-k on 189c (r188 superseded).

- The user (188n): the quick menu and the LiveArea worked in a fight, again and again; but the fight's music stopped
  and started now and then: with the fourth core left to the system the sound's disc reads (cdio) shared core 0
  with the render and GS threads. So the fourth core stays ours, the GS thread on it at priority 191, the lowest
  (188q's way, now the default; IW_GS_PRIO=n for tests): the shell's threads there take the core when they have
  work. 188n / 188q not built again.
- The user: "Controls" also in the Options' list, the Controller page's header and Pan's Config. Type A / Type B
  lines ("Set the controls / configuration to Type A." / "B."). tools/replace/controls.py makes them all now
  (word_s: the list (8-bit 208 x 200, left-aligned), the header (4-bit 216 x 104: a black outline of 3, no halo,
  its shadow), the panel title as before; help_s: the Config lines have no lower-case "s" of their own, so one is
  drawn in Liberation Sans Regular fitted to the help lettering's "s" of "Adjust" (size 23, squeezed to 0.66,
  heavier by 1.8 eighths, by least squares over its alphas: the fit is of our drawing; nothing of the game's is
  kept), each pixel the palette entry of nearest alpha; line 1 centred again). The runtime's Edit takes 8-bit and
  4-bit pictures. Host IW_REPLACE_CHECK=1 on the Options screen and the Controller page (Type A and B): all ten
  replaced pictures "as made", each made once (the replaced pictures kept eight at a time now: the Controller page
  cycles more than four).

## Build 188 (2026-11-13): "Controls" in the Options; the quick menu in fights

iw-vita-188c.vpk (md5 199e2ab6), iw-vita-188p.vpk (IW_PLAY, md5 7365857c), iw-vita-188m.vpk (+ 4x multisampling, md5 6805a2c1),
iw-vita-188n.vpk (188p with the fourth core left to the system, md5 66810ea8), APP_VER 01.88. Rounds r188a-k = r187a-k on 188c (r187 superseded).

- The user (187p): the quick menu opened on the title screen (186p's freeze gone), but in a fight it opened once and
  after it neither it nor the LiveArea came up again, the game going on (play, pause, the character). 188n is the
  test of the fourth core (the shell's: its PS button handling and the quick menu run there; ours has the GS
  thread at 160, busy 60-75% in a fight, the sound, the timer and the blanks' thread). Also wanted: 187p's log of
  that fight (iwlog.sh 187p: a "back after ... away" line would say the clocks were set while the menu was up).
  187p's log: no such line; in the fight our threads kept the fourth core 72-97% busy (gs 56-79%, sound 6-11%,
  timer 3-4%), on the title 12-19%. iw-vita-188q.vpk (md5 014ffccb): 188p with the GS thread at priority 191, the
  lowest, on the fourth core (-DIW_GS_PRIO_LOW), so that the shell's threads take the core when they have work: if
  188n and 188q both keep the quick menu, 188q's way keeps the core for the game.
- The user: "Controller" over the Vita picture and in Pan's line as "Controls", in the lettering the words have
  (tools/replace/controls.py -> runtime/upload_replace_ctl.h). Pan's "Adjust the controller / buttons to your
  liking." becomes "Adjust the controls / to your liking." with the game's own letters moved at upload time (the
  second "l", "e" and "r" cleared, the "s" of "Adjust" set two columns after the "l", "buttons " cut, both lines
  centred; nothing drawn). The title (8-bit, 232 x 200, all five panel titles): "Control" stays the game's; from
  the second "l" on the columns are ours: an "s" (Nunito Black at the lower-case fill rows 53-66) with the fill's
  colour by row, the 2-pixel black outline, the 2-pixel light halo by row and the shadow under the halo fading over
  four rows (0.195 0.117 0.055 0.016, read under the game's first "l"), each pixel the nearest of the picture's 256
  entries; the word centred again (moved 11). upload_replace.c: Edit8 (a rectangle of ours and rows moved across,
  8-bit) and k_rep_ctl (more 4-bit cuts). Host IW_REPLACE_CHECK=1: both "as made". The left list's "Controller"
  (another picture, tex 688) left as it is.
- The replaced pictures are kept four at a time (copies of their own): the Options' panel uploads its help line,
  title and buttons by turns every picture, and the one remembered was made anew 60 times a second (host: the help
  line made 2181 times in a run, now once).

## Build 187 (2026-11-13): the quick menu froze over 186p

iw-vita-187c.vpk (md5 398d0588), iw-vita-187p.vpk (IW_PLAY, md5 21e12ca1), iw-vita-187m.vpk (IW_PLAY + 4x
multisampling, md5 2d7fd498), APP_VER 01.87. Rounds r187a-k = r186a-k on 187c (r186 superseded).

- The user (186p, the start screen): the quick menu (the PS button held) froze while the game behind it went on
  (music, animation, play). Suspect: 184's clock check, every two seconds from the vertical blanks' thread, setting
  the clocks whenever they were lower, against the system while its menu was up. Now as the BT3 port: only when the
  whole program was put aside (more than a second between two of that thread's blanks: the LiveArea, sleep), logged
  ("back after N ms away ... the clocks were ..."). The power tick during films is gone too.
- 186p's log (test-186p): no "set again" line: the clock check never acted, so it was not that. The run ended in the
  title's attract film (OPENING2), where 186 called sceKernelPowerTick(DEFAULT) every two seconds (gone in 187).
  Otherwise older: the fourth core (CapUnlocker) is the system shell's, where the quick menu runs, and ours has the
  sound (64), the blanks' thread (64), the timer (96) and the GS thread (160) there. iw-vita-187n.vpk (md5
  506887f6): 187p with the fourth core left to the system (-DIW_CORE3_OFF: those threads on core 0, as without
  the plugin). If 187p freezes and 187n does not, that is it.

## Build 186 (2026-11-13): a play build with 4x multisampling to try

iw-vita-186c.vpk (md5 ec56c5c7), iw-vita-186p.vpk (IW_PLAY, md5 5155cfac), iw-vita-186m.vpk (IW_PLAY with
-DIW_MSAA_DEFAULT=4: every render target 4x multisampled, md5 d1bbc020), APP_VER 01.86. Rounds r186a-k = r185a-k
on 186c (r185 superseded).

- A play build reads no env.txt, so IW_MSAA could not be tried by hand: 186m has it built in (IW_MSAA_DEFAULT; the
  Makefile's play recipe with VITA_EXTRA="-DIW_NO_FNPROF -DIW_PLAY -DIW_MSAA_DEFAULT=4" into build/vita-msaa). If
  it crashes or slows a fight down, 186p is the same without it.
- The clocks set again only when below the game's (an overclock the player chose with a plugin is left alone).

## Build 185 (2026-11-13): the shown picture the frame pixel for pixel

iw-vita-185c.vpk (md5 4895334e), iw-vita-185p.vpk (IW_PLAY, md5 cd564d87), APP_VER 01.85: 184 + the below. Rounds
r185a-k = r184a-k on 185c (r184 superseded).

- Sprites drawn from a render target, 1:1 on an axis with their texels at the pixels' corners + 0.5 (the GS's exact
  copy: the frame copy 070 -> 000 every picture, s at x + 0.5), are read half a texel back on that axis
  (gs_gles.c tgt_half, before the list is drawn): the GS samples at a pixel's corner, the GL at its centre, which at
  1.875 times the size is a GS half pixel off. The shown picture was the frame moved a screen pixel left, its right
  column doubled, 6% of each next column mixed in; now host IW_TGT_DUMP=70,step + IW_TGT_DUMP_NEXT=0 +
  IW_TGT_DUMP_COPY=1 (070 at the copy's list, 000 at the next): 0 pixels different. The copy's t is at + 0 (a blend
  of two rows on the GS): left, read whole (sharper). IW_TGT_HALF=0: as before.

## Build 184 (2026-11-13): multisampling to try, the select screens' flicker to catch, clocks after the LiveArea

iw-vita-184c.vpk (md5 1b01667f), iw-vita-184p.vpk (IW_PLAY, md5 adad0ac5), APP_VER 01.84, PGO profile 183's (only
plat_vita.c's changed functions go without it). PC-checked only (the Vita busy). Rounds (supersede r183a-h):
r184a fight baseline (IW_GPU_PROF=120), r184b the same with IW_MSAA=4, r184c IW_MSAA=2, r184d character / stage
select with IW_SCREEN_GRID (the flicker), r184e the same with IW_MSAA=4 (the captures: the characters' edges),
r184f IW_VU_WORKER=2, r184g-i IW_AB=vdsrc / dsend / hvco, r184j / r184k psp2prof 0x2 / 0x4.

- Ideas from Digital Foundry's Killzone Mercenary article (the user's attachment): native resolution with MSAA
  (here already the screen's 960 x 544), dynamic horizontal resolution in motion, quarter-resolution particles,
  skinning on the GPU. A fight is the draw thread's (CPU) limit with the GPU ~65% busy (r167: 27-30 ms a picture at
  ~22 a second), so the GPU's spare time goes to the picture: IW_MSAA=2 / 4 (plat_vita.c) multisamples every
  render target (vitaGL's mode is global at 2bdbe89; e119b3e has it per framebuffer). vitagl-iw.patch: the depth
  buffer's first fill (the mask update bit, our keep-depth path) covers all its samples (it filled one sample's
  worth). Dynamic resolution and quarter-resolution particles save GPU time the fights do not lack; GPU skinning
  (the VU1 programs as vertex programs) stays the big CPU item (Builds 161-162's notes).
- The select screens' flicker (the user, 168p and 173p; never on the PC): the Vita's depth buffer is float
  (vitaGL's DF32M), the PC's 24-bit, so ties the PC rounds away (the BT3 port's red planet clouds) were suspected.
  IW_DEPTH_F32=1 (PC) gives the PC a float depth buffer: character select over 160 steps, cell by cell, the same
  as with 24 bits (the characters' animation and the blinking arrows only), and the bottom band (the clouds, tex
  1019, 5 sprites at z 0.0000985) shares its depth with nothing drawn over it (IW_OPS_DUMP=step, PC: a list's
  draws with their depth tests and boxes): not a depth tie. To see it on the Vita: IW_SCREEN_GRID=step,n[,step,n]
  logs n shown pictures as a 32 x 18 grid of brightness (cells of 30 x 30 pixels, read from the display buffer
  three swaps old, as IW_SCREEN_LOG), tools/vita/gridblink.py LOG lists the cells where a picture differs from
  both neighbours that are alike. PC (plat_host.c logs the same grid): 60 cell blinks in 150 pictures of
  character select, all on the characters and the arrows. r184d / r184e: 150 pictures from step 3950 (character
  select's idle 600 steps) and from 5100 (stage select's).
- Back from the LiveArea or sleep the system's clocks come back (333 MHz) and the game stayed there (the BT3 port's
  "clocks set again"): the vertical blanks' thread checks the clocks every ~2 s and sets the game's again (logged,
  the first five times). A film playing keeps the screen from dimming and the system from sleeping
  (sceKernelPowerTick every ~2 s while movie_gl_fullscreen). A disc read that fails opens the image again and
  tries three times, a quarter second apart (the BT3 port's archive after sleep).
- The game's frame copy (070 -> 000, 8 strips) samples a GS half texel to the right (its sprites' s at x + 0.5 for
  the GS's pixel centres, the GL's centres already at + 0.5): the shown picture is 070 moved a screen pixel left
  (IW_TGT_DUMP=70,step + IW_TGT_DUMP_NEXT=0: best match at dx -1, mean difference 0.46). Not changed (a pixel);
  a later idea: the copy as a swap of the two targets (a full-screen pass a picture less, ~1.7 ms of the GPU's),
  which needs the next picture's first draws into 070 to cover it (a fight's list ends with the copy, the next
  starts with a blended full-screen draw then an opaque one).

## Build 183 (2026-11-12): build 182 rebuilt from the recovered source

iw-vita-183c.vpk (md5 32913de0), iw-vita-183p.vpk (IW_PLAY, md5 d84aa0ae), APP_VER 01.83. Rounds r183a-h = r182a-h
on 183c.

- The container was replaced on 2026-11-12 (~17:45 CT): /root/iwport (no remote, no backup), the disc and the SDK lost.
  The source was rebuilt by replaying every edit of this chat in order (read_conversation, /root/rec: ops.json,
  replay2.py with repair hooks: an edit whose anchor drifted gets its anchor placed when both its ends are found,
  else that one replacement is skipped; edits the original made twice after a Read run once). 19 assistant turns
  read back empty (the continuations after a context compaction: 12 21 29 54 75 90 104 126 146 164 169 195 200 209
  224 233 241 245 271): what they did was rebuilt from build 182 itself: its text (all 1463 of its text strings are
  in the rebuild), its data (the paint table read out of 182's ELF; vitapad's and messages.py's tables are 182's
  byte for byte), the later edits' anchors and these notes: rec_match's signature memo head, the IW_AB names, the
  VU1 and CRI report sections. vitaGL patches regenerated from clean trees (build/vitagl is 2bdbe89 + vitagl-iw.patch
  as 182's: "#2bdbe89" in its ELF). PGO profile retaken (the fight loop ~9 min, character select 7 min).
- Backups from now on: a git bundle in iw-results\src-backup (the PC) and /mnt/user-data/outputs after every build.

## Build 182 (2026-11-12): the Vita's START and SELECT, no PS2 hardware in the words, Dragon Mission's pause again

iw-vita-182c.vpk (md5 78fc8f4e), iw-vita-182p.vpk (IW_PLAY, md5 56116935), APP_VER 01.82. Rounds r182a-h = r181a-h
on 182c (r181 superseded).

- The user (181p): START / SELECT prompts as the Vita's buttons, every PS2 reference out that can be, Dragon Duel's
  "1P VS 2P" as "Multiplayer", no text on Dragon Mission's third-person pause, the "c" of "configuration" still a
  little cut, the "s" of the main menu's "settings" bubble cut on its right.
- Dragon Mission's pause (host: seq_dmpause, the first mission's field, start): the menu's frame came up empty and
  the game hung in Menu_DrawItemList. The recompiler's callee-saved analysis (tools/iwrecomp/emit.py) stored at a
  function's exits only the saved registers it may change for its caller; one that saves and restores $s1 itself
  but changes it in between, then calls code handed the changed value in the CPU context, left that value there for
  its caller: Menu_DrawItemList's item count came back from Sprite_DrawEntry (0x1b7520) as a pointer, the loop ran
  over garbage. Now those saved-and-restored registers are stored too (nocs: saved_f). All code generated again
  (tools/regen.sh); the pause shows "Continue Mission / Invert ... / Retry Mission / Map / Main Menu" on the host.
  PGO profile retaken on the new code (the fight loop 900 s, character select 420 s; scratchpad pgorun2.sh).
- Help lines cut at their edge (the "c", the "s"): the game's help pictures were made with the text measured to the
  pixel, the widest line's first / last letter standing on the picture's edge with its outer stroke cut off; sharp
  at 3-4x it shows. gs_gles.c text_relief: such a picture (4-bit, lines 26 rows apart, dark lettering, 3/4 clear,
  ink at column 0 or the last) is moved a texel right in its decoded texture with a column either side from its
  edge columns at 2/5 alpha; sprite_whole draws it out to those (Slot relief). IW_TEXT_RELIEF=0: not. Host: the
  Controller page's "configuration" and the main menu's "settings" round.
- START and SELECT (tools/replace/paints.py, was labels.py: all the painted pictures in one): the PS2's buttons in
  the pictures (SELECT's flat rectangle in the menus' 168 x 32 legend picture; START's triangle in the Controller
  page's 56 x 32) drawn as the Vita's: the small capsule both its buttons are, black outline, the face light at the
  top and darker down, a faint shadow, over the name where the PS2's button sat. Only our rows are kept.
- Dragon Duel: "1P VS 2P" as "MULTIPLAYER" in the list's lettering (Inter Black, the fill's three reds on the game's
  rows, dark outline 2.5, the grey halo lit up and right, the shadow down-left), squeezed to 0.9: as wide as
  "CPU VS CPU"; highlighted it lights as the others (the palette's indices). The row's band (rows 44-80) ours.
- PS2 hardware in the messages (tools/replace/messages.py, the game's own lettering cut): "Do not remove memory card
  (PS2), controller, or switch off/reset the console." (loading, saving, checking, creating, formatting) -> "Do not
  remove memory card or switch off the console."; "MEMORY CARD slot 1" / "slot 2" -> "MEMORY CARD"; the Options'
  Save / Load help (entry 105, was help_ps2.py from upload dumps, now from the disc) -> "Save game on the / memory
  card." (its last line out, the full stop from it, moved down half a line: centred in the bubble). New cut kinds
  (upload_replace.c RepCut): REP_ERASE (a rectangle cleared: the slash of "off/reset" parted from the "f" by which
  glyph's fill each pixel is nearest), REP_COPY / REP_COPY_TO (a block copied), x0 -1 (rows moved down). Host
  (IW_REPLACE_CHECK=1): all "as made"; the save dialog's "MEMORY CARD", the help centred.
- The user (during 182): in Dragon Mission's third-person fields, the controls on the rear touch pad to the shoulder
  buttons and those on the shoulders to the rear pad, by default. pad.c pad_dm_field: the field's task "[MSNF] MAIN"
  on the game's list and no fight's "[BTL] MAIN" (by name: their functions change with their states; the field's
  [PLY] MAIN is 2f4130, a fight's 227520); plat_vita.c plat_pad_buttons then gives L / R as L2 / R2 and the rear
  pad's halves as L1 / R1 (only when one of the four is down). IW_DM_SHOULDERS=0 (env.txt, test builds): not.
  Host: IW_PAD_LOG=1 logs the field coming and going.
- Left as they are: the Controller page's L2 / R2 (the rear touch pad's halves on the Vita), "2P" (a second
  player's settings), the Budokai 3 bonus and the controller-port messages (never shown: no PS2 data, one pad).

## Build 181 (2026-11-12): Dragon Mission's fields sharp; whole pictures drawn out to their edges

iw-vita-181c.vpk (md5 9813e1fa), iw-vita-181p.vpk (IW_PLAY, md5 ce6224ca), APP_VER 01.81. Rounds r181a-h = r180a-h
on 181c (r180 superseded).

- The user (180p): Dragon Mission's third-person fields muddy, "frames blending, like underwater", most when
  dashing; the "c" of "configuration" still cut.
- The fields' blur (host: seqsm.sh's first mission, IW_DPAD_STICK=1 to walk; IW_TGT_LOG=1: lists drawing from 000
  into 070; IW_SPRITE_LOG=0): a sprite over the whole frame from the display buffer (000, TBP 0) into the draw buffer
  (070), blended (ALPHA 0x44), its vertex alpha the trail's strength (from 0x80 down by about one every five steps as
  a mission starts: the last picture whole, fading out over ten seconds; also when dashing). At 60 pictures a second
  the last picture is a step old; on the Vita, two to four (the decimation): everything smeared into it. Now left out
  (gs_gles.c fb_blur_draw: TBP 0 at 24/32 bits, into 070, ABE and TME, the whole frame, alpha under 0x80),
  IW_FB_BLUR=1 to draw it; also caught in a Plains fight's start. Host: Goku sharp running.
- The "c": 180's box takes in column 0 (read by 42% at the GS's outermost pixel), but the game draws its 2D pictures
  from their texels' centres (u 0.5 to w - 0.5), so half of each outermost texel lies outside the quad; at the
  GS's resolution and blur nothing shows, drawn sharp at 3-4x the letter on the edge was cut straight down its
  stroke. sprite_whole (gs_gles.c): a sprite drawing a picture whole (u 0.5 .. pw - 0.5, v 0.5 .. ph - 0.5 of the
  picture uploaded into the texture's corner) is drawn half a texel bigger all round, its box the picture's
  outermost texels. Pieces of pictures are left as they are. IW_SPRITE_WHOLE=0: not. Host: the "c" round; menus,
  Options, Controller page, select screens, loading, the fight's HUD and pause as before.
- The picture's size per texture (Slot pw / ph) now comes from its corner block's own record (gs_core.c sCorner):
  the upload log is a ring of 2048 and a picture uploaded the same again and again is skipped, so a texture made
  again long after its first upload found no size (and kept 179's box). Possibly why 180's fix did not reach the
  Vita.
- Host debug: IW_DPAD_STICK=1 (pad.c: the d-pad as the left stick), IW_SLOT_LOG=1 (texture slots of 128+ wide
  palette pictures with their picture's size), IW_SPRITE_LOG now with the slot, colour, ALPHA and FRAME.

## Build 180 (2026-11-12): the Square Mash label and help in the game's lettering; edge texels kept

iw-vita-180c.vpk (md5 75f0bb02), iw-vita-180p.vpk (IW_PLAY, md5 7fb23789), APP_VER 01.80. Rounds r180a-h = r179a-h
on 180c (r179 superseded).

- The user (179p): "Square Mash" more pixelated than "Config." above it; its help line's black text bolder than
  Pan's other help lines; letters still cut (the "c" of "configuration" in "Set the controller configuration to
  Type A.").
- The label (tools/replace/labels.py, rewritten): the word drawn the way the game's lettering is made, Nunito Black
  (OFL, tools/replace/fonts) at the game's cap height (13 rows: "Config." drawn so is 73 wide, the game's 72), the
  palette's fill gradient 10 -> 5, a 1.7-pixel outline in 0, a cream ring and the soft halo, 8x over and taken down
  as premultiplied colours, each pixel the nearest palette entry (in-between greens and creams at its edges, as the
  game's). 179's was thresholded into five entries: jagged.
- The help line: "Square instead / of the stick." in Liberation Sans Regular at 24 px squeezed to 0.71 (both measured
  from the game's own "Set the controller / configuration to Type A."), emboldened a little (the game's ink summed
  over a line, as much). The help palettes are black at alphas in no order (2 full, 4 = 124/128, ..., 1 = 52, 0
  clear): each pixel's coverage now picks the index of the nearest alpha; 179 took 3-15 as lighter and lighter (it
  is not): bold and blotchy. Palettes come from IW_TEX_PROBE on the Controller page (2ec0 / 3f3b the label, 2e40 /
  3ec8 the help) and are labels.py's inputs; nothing of the game's is in the header.
- The cut "c": the help pictures are drawn from u 0.5 (the 180 x 52 one at 0.86 to 1), and the "c" stands in column
  0. put_box (gs_gles.c) kept only texels the GS's outermost samples sat on whole, so column 0 (read by 42% there)
  was never read: its left stroke gone. Now an outermost texel is in when the GS's sample takes a quarter of it or
  more (IW_BOX_EDGE=threshold; 1 = before) and it lies inside the picture uploaded whole into the texture from its
  corner (Slot pw / ph from gs_core.c Gs_TextureUploadSize; unknown, or a render target: the rule before). Without
  that bound the fight's timer (72 x 72 in a 128 x 128 texture, drawn to u 72.5) got a dotted frame from texel 72.
  Host IW_BOX_EDGE_LOG=step logs the boxes the rule widened (most of the game's 2D pictures: half-texel insets). Host
  shots: menus, Options, Controller page, select screens, loading, the fight's HUD: no lines; the "c" whole.
- Host debug: IW_SPRITE_LOG=tbp (sprites drawn from that texture, as sent), IW_PAD_LOG=1 (the Vita picture's place
  and the Options' task functions).

## Build 179 (2026-11-12): the Vita picture glides with the game's own slide

iw-vita-179c.vpk (md5 32e4fb01), iw-vita-179p.vpk (IW_PLAY, md5 381da86b), APP_VER 01.79. Rounds r179a-h = r178a-h
on 179c (r178 superseded).

- The user (178p): the Vita picture should be in place before Pan's speech bubble comes, right after leaving the
  Controller page. 178 eased it once the Options' task was back on its grid (0x2d3280, 120 steps after leaving:
  after the bubble), and on the way in before the game's own move. The game itself slides the picture between the
  page's place (GS x 191) and the grid's (x 267) in a straight line over ten steps, 30 steps after leaving
  (0x2d2d20) and 35 after the page opens (0x2d2e80) (host IW_PAD_LOG=1 logs where it is drawn). The upward move
  now goes with that slide, in proportion to x (gs_gles.c pad_shift(x0)): one diagonal glide both ways, done long
  before the bubble. Only while the Options' main task is on the grid or the Controller page (upload_replace.c
  pad_in_options, once a picture); elsewhere the picture is drawn as uploaded. IW_PAD_ANIM=0: 177's two pictures.

## Build 178 (2026-11-11 night): what the user saw playing 177p

iw-vita-178c.vpk (md5 0d490a21), iw-vita-178p.vpk (IW_PLAY, md5 f83334aa), APP_VER 01.78, PGO profile 177's (the
functions changed here go without it). Rounds r178a-g = r177a-g on 178c (r177 superseded); r178h the fight with
IW_VU_WORKER=2 (the VU worker by turns on core 0: the draw thread was 90-100% busy through r168d's intro and fight,
and the render thread is lighter since 170).

- Very slow after the Controller page (entering it again): ctrl_lines_patch (upload_replace.c) searched the whole
  RAM in every step something was missing. On a second visit the page's elements, made from records it had
  already patched, no longer matched the search (it looked for the game's values only), and the page's layout
  loads a few steps after the page's task starts, so its records were missing too: a 32 MB search per step (a few
  ms each on the Vita) for as long as the page was up. Now: elements match the game's values or the patched ones;
  records and elements are searched 1 MB a step (the whole RAM in 31 steps), from where they were last found
  (found in the first step on a second visit), and only while one is missing; stale addresses are never written.
  Host: three visits, each found at once, tasks 6-9 ms/s on the Options screen as with IW_CTRL_LINES=0.
- The Vita picture's jump into place on the Options grid after leaving the Controller page: the grid's version of
  the picture (moved 2, -30.5 Vita pixels) was uploaded when the menu came back, a jump. Now only the pages'
  version is uploaded and the GPU back end draws its sprite moved by (-1.24, +25.2) texels on the grid
  (gs_gles.c pad_shift: eased over 18 pictures, smoothstep; at once when the picture was not drawn just before;
  inside its box, the empty edge texels beyond). The slot knows the picture by the hash of the upload its texture
  came from whole (gs_core.c Gs_TextureUploadHash). IW_PAD_ANIM=0: the two versions as before. Host IW_PAD_LOG=1:
  the move per picture (0 -> 1 over 18 pictures at the menu's return, 1 -> 0 as the page opens); its end matches
  the old grid version (sub-pixel resampling only).
- Stage intros: r167a / r168d (the last Vita logs with an intro) show 19-26 pictures a second through the intro,
  the same as the fight after it: the draw thread 75-100% busy, the GS thread 75-100%, the game 70-80%, the GPU's
  lists 31-37 ms. No shader compiles mid-intro since 169 (every variant compiled after start-up in r14x-r16x logs
  is in the start-up list). Nothing intro-specific found on the host; r178a-h on 178c measure it (their pad
  sequence plays the Plains intro) with 177's in-place batches and native DMA sends A/B and the VU worker.

## Build 177 (2026-11-11): menus no longer cut at the frame copy's strips; the Controller page's lines to the Vita

iw-vita-177c.vpk (md5 7b76877e), iw-vita-177p.vpk (IW_PLAY, md5 0b230c74), APP_VER 01.77. Rounds r177a-g.
The user (176p screenshots): text, menu pieces and parts of characters cut and a pixel or two out of line; the Vita on
the Controller page "misaligned".
- The cuts: the game copies each picture to the display in 64-pixel strips (and again a line lower at half strength:
  No Flicker Mode), render target to render target. put_box gave those sprites the clamp box meant for texture sheets,
  worked out on a grid not the target's, so each strip was squeezed a little: everything cut at x = 120, 240, ... on
  the screen ("Screen Display Mode" at 480 and 600). Host, the mean jump between columns at the strip edges, as built /
  IW_BOX_TGT=0 / the PS2's resolution: x 360 13.9 / 2.0 / 1.7, 720 13.8 / 1.7 / 1.0, 480 24.3 / 9.5 / 5.5. No box for
  render-target sources now (IW_BOX_TGT=1: as before). Also: a magnified sprite keeps its box (clamped where read)
  instead of having its coordinates squeezed (up to a screen pixel at each edge; IW_BOX_BAKE_MAG=1: baked as before).
- The Controller page's label lines (L2 / L1 / R2 / R1 / triangle / circle / cross / square) were laid out for the
  DualShock 2's buttons, under the Vita's screen. Its layout (records of 0x60 bytes, two copies) and the elements
  made from it (two copies, from their texels' rectangle U: anchor U-0x60, half rectangle -w, 0, 0, h at U-0xa0 (the
  size drawn), texels at U) are found once by content and patched on the game's thread after the page's task each step
  (upload_replace.c ctrl_lines_patch, from tasks.c on 0x2d2e80; IW_CTRL_LINES=0: off): each line stretched from its
  label to the Vita's button or shoulder; the cross line, its button above its label, takes the lower part of the
  square line's picture; the square line passes under the cross button. Host: every line ends on its button.
- To look at on the Vita: a frame of a Super Saiyan transformation (host fight, step ~13578) had a blue rounded box over
  Goku's face; neither change can draw that (edges of sprites only), and the two runs could not be lined up to compare.

## Build 176 (2026-11-11): the Options' Vita centred on its grid, as much body below the screen as above

iw-vita-176c.vpk (md5 9a3ca852), iw-vita-176p.vpk (IW_PLAY, md5 55021389), APP_VER 01.76. Rounds r176a-g.
The user (175p's screenshot of the Options' "Controller" panel): the Vita higher and centred on the green grid, and
no longer below the screen than above it. The body's bottom 185 -> 180 (20 above the screen, 20 below). The same
picture (one upload, hash 1fd05d12) is also the Controller page's (the game's label lines end at its buttons) and the
Custom page's (the game's L and R above its shoulders, dark palette), so it is moved only on the panel: vitapad.py
writes two versions (OFFSETS: the pages' as before, the panel's 2 units right and 30.5 up: its outline's centre at
(687, 282) on the 175p screenshot's grid, x 431..944, y 165..398), and upload_replace.c picks by the Options task's
function as the game uploads it: 0x2d3280 / 0x2d3290 (the main menu: the panel) -> the moved one, otherwise
(0x2d2e80 the Controller page, 0x2d2d20 going back, the Custom page) as before. The game uploads it as the panel
comes up and on each picture of either. Host: the panel centred, the Controller page as before, back to the panel
centred again. PC: IW_PAD_UPLOAD_LOG=1 logs each upload of it with the task list.

## Build 175 (2026-11-11): the Options' Vita as the BT3 Vita port's

iw-vita-175c.vpk (md5 5b8fd8da), iw-vita-175p.vpk (IW_PLAY, md5 9166a151), APP_VER 01.75. Rounds r175a-g (r174 renamed).
The user (174p's screenshot): the picture's proportions and button spacing as the BT3 Vita port's
(github.com/arielxflores/Tenkaichi3Decomp-Vita port/vita/tools/vita_pic.py, a 128-unit picture): tools/replace/vitapad.py
now takes its layout at 2.42 x (the body 300 x 138 here, 124 x 56 there): corner radius 61, the screen 160 x 93
(107..267, 67..160), the d-pad at (73, 89) in a recess of 23, the face buttons at (301, 89) 16.2 apart (radius 8.3), the
sticks at (89 / 284, 143) radius 13.5; no PS / SELECT / START or camera (BT3's has none). Side by side: each within
about a percent of the body.

## Build 174 (2026-11-11): what the user saw playing 173p

iw-vita-174c.vpk (md5 ca8e3b69), iw-vita-174p.vpk (IW_PLAY, md5 2256d7d7), APP_VER 01.74, PGO profile 173's. Rounds
r174a-g = r173a-g on 174c (r173 superseded).

- The intros "muddy, like underwater" (173p; the user: worse than the choppiness before): build 169's frame feedback
  (IW_FB_FEEDBACK) gave the game's blur (Battle_FinishBlurEffectUpdate_ 0x1ddea0: the last picture read back and
  written under each new one) its last picture. Tuned for 60 pictures a second; at the Vita's ~20 each picture's
  trail is three steps' motion (host captures of the Plains intro: the windmill blades trail with it, sharp
  without). Off by default now (IW_FB_FEEDBACK=1: on); the read back's zeros come back as a fill (cheap since 169),
  so the intro's hiccups stay gone.
- The Options' Vita picture rounder (tools/replace/vitapad.py: the body's corner radius 66 of the 69 a capsule would
  have; the PS / SELECT / START buttons moved in to stay inside).
- Still open: character select's slowdowns (r167c with the menu decimation on: ~57 steps/s, ~28 pictures/s, the draw
  thread 19-36 ms a picture: the game keeps its pace, the pictures are half; the draw thread is the limit, 173's
  in-place batches help it) and a flicker of the clouds at character select's bottom middle and stage select's bottom
  left, which the host does not show (nor with the draw thread 25 ms slower, nor with pictures skipped by force;
  not shader precision: vitaGL defines mediump away; not texture updates in place: vitaGL moves a texture in use).
  The runner's captures are seconds apart: a video from the user, or a burst of frames on the Vita, to see it.

## Build 173 (2026-11-11): the HUD out of undrawn steps, batches read where they lie, the queue send native

iw-vita-173c.vpk (md5 4e885323), iw-vita-173p.vpk (IW_PLAY, md5 eff112a0), APP_VER 01.73, the PGO profile retaken on
173's sources (no stale-profile warnings). All PC-checked only (the Vita still busy). Rounds r173a-g in tools/vita/queue (copies in iw-results/queue-ready;
r172* superseded): a IW_AB=vdsrc, b IW_AB=dsend, c IW_AB=hvco (each IW_GPU_PROF=120), d a plain fight (the
baseline), e character / stage select, f / g psp2prof on the draw (0x2) / game (0x4) threads.

- The task stat table was full before the fight (TS_N 128; ~190 task functions by then), so the HUD's tasks ("FIX
  PREDRAW" 243090, "FIX DRAW" 243030, "FIX POSTDRAW" 242f80) and six more of the draw band ("[BTL] POST DRAW",
  "WAVE DRAW" / "AFTERDRAW", "[BTL] BUF EFCT", "BG AFTER DRAW", "BG SCR EFCT") were never left out of undrawn steps nor
  timed: r167a's undrawn step 7.2 ms of tasks against the 4.7 its line listed. TS_N 1024, and a task the table has no
  room for is judged each time (the tasks line: "calls untracked", 0 expected). Host check: those nine left out 2
  steps in 3 from step 4500, against a run with them every step begun alike (tasks.c IW_TASK_SKIP / _EVERY / _FROM,
  IW_STEP_HASH_ALL, scratchpad hpair.sh): the players' blocks the same at all 7000 steps. Expected on the Vita: the
  undrawn step ~2 ms shorter, ~6 pictures a second more by the game thread's budget, if the draw thread keeps up.
  Host callgrind: the dropped transfers' scans went from 2.3% of the game thread to nothing (they were the HUD's).
- Batches read where their unpack has them (gs_vu1.c GsVu1_UnpackCont, gs_core.c's VIF walk; IW_VU_DSRC=0 off,
  IW_AB=vdsrc): a fight's batch is UNPACK V4-32 to TOPS then MSCNT; where the program's loop has an in-place variant
  (vd_: tools/vu/vuhfp.py, 115 of the table's entries; MSCAL / MSCALF batches too) the vertices are read from the VIF
  data itself and never copied
  into VU memory (3.6 MB a picture; the unpacks were a quarter of the draw thread on the Vita, waiting for each line).
  vd_ only where all n are in the data and the batch's own fixed stores lie past it; a loop whose vertices store into
  their own quadwords (dead: IW_VU_POISON=1) gets a copy without those stores (vm_) for it. Host IW_VU_DSRC_CHECK=1
  (both ways from the same state: vertices, registers, memory outside the batch): 18.4 M batches, 313 M vertices, 0
  differ; =2 (done this way, VU memory's quadwords of it poisoned): the poison in
  none of 200 M kicked words nor any fast-path block. Host callgrind per fast-path batch: the draw thread ~3240 ->
  ~2840 instructions, the copies 227 -> 88; the Vita's gain is mostly the copy's memory waits, not instructions.
  Stands aside for the VU worker, the arena-direct path, the PC's debug switches and one call in 64 (timed).
- The game's DMA queue send (0x13b760) native (kernel.c __wrap_F_0013b760; IW_DMA_SEND=0 off, IW_AB=dsend): with the
  queue and the channel idle, interrupts on, the channel's handlers the queue's own with nothing queued: the ring's
  entry and indices as the guest leaves them, the transfer started (hw.c hw_dma_start), and when the kick ended it
  the two handlers run at once with no interrupt raised (no lock, no delivery, no reschedule: r167a timed those at
  ~5 us a send, ~4000 sends a second). Host: every fight send takes it; the game thread's send overhead ~4% + 2.3%
  interrupt delivery -> under 1%; native DMA handlers' check 0 differ. Per game step 1.93 M -> 1.83 M instructions.
- The mixed entry's room known ahead (gs.c mix_open: MIX_AHEAD 256 bytes, the packet buffer's bounds once a chain).

## Build 172 (2026-11-10 late): 171 + blended draws without mipmaps, VIF NOP runs, PGO retaken

iw-vita-172c.vpk (md5 8e60a076), iw-vita-172p.vpk (IW_PLAY, md5 b3591ec6), APP_VER 01.72, the PGO profile retaken on
172's sources (pgorun.sh: the fight loop 900 s, character select 420 s). Rounds r172a-g = r171a-g on 172c (r171*
superseded): fight A/Bs hvco, qw1, hvmerge (IW_GPU_PROF=120), IW_VU_WORKER=2, character / stage select captures,
psp2prof on the draw thread (0x2) and the game thread (0x4). Once the Vita is free: those, then the shader bank
(copy ux0:data/iw/shaders to vita/shaders, rebuild).

## Build 171 (2026-11-10 night): strips run together, reads without the division

iw-vita-171c.vpk (md5 0d4cf112), iw-vita-171p.vpk (IW_PLAY, md5 5508c56e), APP_VER 01.71; PGO profile still 169's.
Rounds (supersede r170*): r171a fight IW_AB=hvco, r171b IW_AB=qw1, r171c IW_AB=hvmerge (each with IW_GPU_PROF=120),
r171d IW_VU_WORKER=2, r171e character / stage select, r171f / r171g psp2prof 0x2 / 0x4.

- Where a fight's batches go (host, IW_HFP_STATS and a count by target): the four character programs' strip
  continuations (6fcc31fd_150, d8bfbb85_180, 9d7b9307_150, 19b3e9d3_160) ~60% of the batches at ~9 vertices each (a
  mesh's strips, 6-15 vertices, each its own UNPACK V4-32 to TOPS and MSCNT: BT3_GS_DUMP's VIF codes); by target 62%
  into the frame, 18% the shadow maps' silhouettes (150), 20% the shadows' receivers (the ground drawn again with the
  destination alpha test, ~98% of their triangles then left out by shadow_cull on the GPU's side: a lead, if the
  game's shadow pass (Battle_DrawCharactersFadePass_ 0x226e90 -> Shadow_RenderModel 0x262870) could leave out the
  ground pieces its shadow does not reach before they are sent: ~20% of the draw and GS threads' batches).
- Strips run together (gs_vu1.c hfp_call / hv_co_close, IW_HV_CO=0 / IW_AB=hvco, g_ab_mask2 bit 25): a fast-path
  batch of the same program whose block would follow the last with nothing between goes on in the open block (its
  tag the same but NLOOP, the same flags, records one after another, a triangle strip with PRE and a NOP tail):
  vertices after the last strip's at an even index (a copy of the last vertex between if need be: the culling's
  every-other-triangle turn), its first two vertices with the ADC bit, the intermediate tails left out (PRIM only).
  The open block is finished before anything else enters the GS stream (gs.c gs_stage_reserve and gq_flush). The
  same triangles in the same order (worked through: no triangle ends at a strip's first two vertices; the pad's and
  the joins' triangles end at ADC vertices). Host fight: ~50k batches/s in ~9.6k blocks/s (5.2 a block), the GS
  thread's blocks ~67k/s -> ~23k/s; GsGpu_HV takes up to 256 vertices a block (CO_MAXV 160). The draw thread saves a
  reserve, a commit and a header a batch; the GS thread a block's tags, state, arena and set-up.
- Homogeneous draws read without the division (render loop, hv_qw1_on): when q * w is 1 at every vertex (the VU
  programs' ST * Q, Q = 1 / W), the interpolated q is 1, so PV_BOX3 (texture2D with the coordinates as they come: a
  read the GPU starts itself) instead of PV_BOX2's division; not for mipmapped draws (their LOD bias is the shader's).
  Host: ~560 of ~710 draws a fight list. IW_TWICE=n,qw1: fight lists 0-6 pixels different by 1 (character select's
  ~913 differ the same with IW_TWICE=n,scull: lists that do not clear what they draw are no test). IW_HV_QW1=0 /
  IW_AB=qw1 (bit 24). The variant 2c9 made at start-up too.
- Blended homogeneous draws read no mipmaps (hv_mip_sampled: IW_MIP_BLEND=1 as before): the effects that make the
  GPU's heaviest lists (an additive sprite batch of a 128x64 picture over ~13 screens) are mostly magnified, where
  mipmaps change nothing, and the PS2 drew them without any; so their read is the one the GPU starts itself (PV_BOX3)
  instead of the LOD-biased division. Host captures of the spirit bomb, auras and a Kamehameha as before.
- Soak (host, 20 min, the draw thread 25 ms slower a picture, the fight loop seven times, IW_GS_SIG_CHECK): no
  hang, 5.6M states kept, none different.
- The game thread is the other limit: r167a's fights, a drawn step 30 ms (27.9 of it tasks: Battle_DrawAllCharacters
  ~7.3 ms, the shadow pass Battle_DrawCharactersFadePass_ ~3.3, Stage_DrawHookD ~2, Aura_DrawAll ~1.5), an undrawn
  one 9.3 ms: at 60 steps a second that is ~21 drawn a second even with an infinitely fast draw thread. More
  pictures need both threads lighter; r171g (psp2prof on core 2) says where the game thread's time goes.
- PC tools: IW_FILL_LOG=n (with IW_ARENA=0: the pixels a list's triangles cover, by blended / not and target, the
  largest draws: a typical fight list 10.7 screens of 512x448, 4.4 of them blended into the frame; the heaviest ~35,
  one additive draw of 580 triangles ~13 screens: the effects that make the GPU's 50-60 ms lists), IW_TRI_HASH=1
  (each list's triangles hashed in order: runs are not deterministic enough to compare by step, even the same build
  twice), IW_SPLIT_LOG, IW_XFER_CHECK.

## Build 170 (2026-11-10 evening): fewer draws, a lighter GS thread, the intro's dissolves cheap

The Vita still not free; host measurements only. r167's fight figures behind it: ~2700 fast-path batches a picture
(60k/s at 22 drawn), the draw thread 86-100% busy (waiting for the GS thread 12-15% of it), the GS thread 81-90%
(GIF 26%, homogeneous blocks 34%, draw states 17-18%), the render thread ~55% with ~2900 draws a list, the GPU's
list median 24.6 ms, p90 39.8, the heaviest fight pictures 50-62 ms (effects: the dips).

- One draw for a run of fast-path blocks (gs_gles.c GsGpu_HV, hv_merge_on): draw_begin started a new op after any
  homogeneous one, so every block was its own glDrawElements. Host IW_SPLIT_LOG=n (every n-th list, why each pair
  of draws one after the other is apart): of ~2900 draws a fight list ~2730 pairs differed in nothing (same state,
  offsets, depth scale, culling, vertices and indices following on). Now such a block goes on with the op before:
  ~700 draws a list (~390 in some). Not merged: states with the alpha test's AFAIL second pass or the destination
  alpha test (their passes are per op; merging would order one block's second pass after the next block's first).
  IW_HV_MERGE=0 / IW_AB=hvmerge (g_ab_mask2 bit 23). The gs line: "drawn with the one before". For the render
  thread (vitaGL's per-draw work) and the GPU (per-draw set-up): r170a says how much.
- The draw state kept while the registers' signature stands (draw_begin, cached_still): every fast-path batch's tail
  packet (a PACKED NOP tag with PRE, PRIM 0x1b or 0x0b, EOP) writes PRIM, the next batch's tag writes it back, so
  the state serial moved at nearly every block (host: prim_update 6.6M serial bumps against 3.8M looks; at 78% of
  the looks no register differed) and each block searched the signature cache, noted the target, marked pages and
  compared. Now the state stands when gGsRegSig, the upload and slot sequences, the targets' generation and the
  movie's picture are as when it was worked out. Host IW_GS_SIG_CHECK=1: 7.2M kept states, none different from
  one worked out. IW_GS_KEEP=0: not. Host callgrind: the GS thread ~6% fewer instructions a block in a fight.
- Uploads into render targets (gs_core.c transfer_write, GsGpu_Transfer): the stage intro's dissolves write 512 x
  448 of FB_MARKER back into 070 every step (seven 512x64 strips), and GsGpu_Transfer read each pixel back through
  GS memory's swizzle (Gs_VramRead + Gs_Expand, ~30 instructions a pixel) to find it all one colour: with the
  swizzled write ~10M instructions a step on the GS thread, through the whole intro (host callgrind of a window with
  such uploads: transfer_* and GsGpu_Transfer ~46% of the GS thread). Now one colour over whole CT32 pages is
  filled as the pages lie (every word of a page the same, whatever the swizzle), and the GPU's copy is taken from
  the upload's own bytes when it came in one piece. Host IW_XFER_CHECK=1: each such copy read back through GS memory
  as well, 500 uploads, none different. Also the pause screen's frozen picture.
- Shader programs: r167a (a new build's first run) compiled 31 programs at ~0.5 s each (vertex ~300 ms, fragment
  ~170 ms), several in the fight itself; r167c (the next run) loaded them from ux0:data/iw/shaders and compiled 1.
  The variants every host and Vita log made (000-0f9 with the box bits, 100, 249, 259, 289, the sharp 4xx) are all
  in the start-up list (169's seen[] covers the ones beyond common[]): the first start of a build with new shader
  sources is slower, play is not. A new install still compiles them at its first start: the bank (vita/shaders from
  a Vita's ux0:data/iw/shaders) is still to be made.

iw-vita-170c.vpk (md5 acb84874), iw-vita-170p.vpk (IW_PLAY, md5 61e72b37); PGO profile still 169's (the functions
changed here go without it). Rounds (tools/vita/queue, iw-results/queue-ready): r170a fight IW_AB=hvmerge +
IW_GPU_PROF=120, r170b fight IW_VU_WORKER=2 (the VU worker by turns: with the render thread lighter, core 0 may now
have room for it; r115j / r84a found it worse when the render thread was heavier), r170c character / stage select
(the flicker in the captures), r170d / r170e psp2prof 0x2 / 0x4. They supersede r169a-d.

## Build 169 (2026-11-10): what the user saw playing 168p

The user played 168p by hand: a flash of the loading picture before the first logo; the Options' controller picture
a PS2 pad; the middle bottom of character select and the bottom of stage select (its clouds) flickering; in a fight
on Plains glitches in the stage, very low pictures a second with hiccups as the stage came in, and dips in the
fight. What 169 does about each (host checks only; the Vita was not free):

- The boot's loading picture (the Korin tower, F_0027b450, drawn by "# FADE #"'s Transition_UpdateDispatch 0x27d360
  while the boot's files load) not drawn until the logos' task (0x2c5450 / 0x2c50f0) has run once (tasks.c,
  -Wl,--wrap=F_0027b450: its callers are in another file). Host: black until the copyright text, as the BT3 port.
- The Options' controller picture (Controller, 232x160 8-bit, upload 1fd05d12856851aa) is a PS Vita drawn in the
  game's own line-art style, in its palette's indices (tools/replace/vitapad.py -> upload_replace_pad.h, RLE, ~8 KB:
  our drawing, nothing of the game's). The labels' lines point at the Vita's buttons. The Save / Load help lines
  without "(PS2)" (tools/replace/help_ps2.py -> upload_replace_data2.h: only the cuts are kept).
- The select screens' flicker: the cloud band (and character select's bottom strip) are sprites baked into boxes
  (gs_gles.c sprite_bake_box); a sprite whose texture coordinates reach a texel past its box sampled the next
  sprite's texels with bilinear filtering, now one picture, now another as the clouds scroll by a fraction of a
  texel: the edges are now always clamped into the box. Host: the strips steady in a 20-picture sequence. Not seen on
  the Vita yet (r169b).
- The stage's intro: the cross fade between its shots ("BG CROSS FADE" 0x1ddea0) reads back the 512x448 frame (070)
  every step and writes it back before blending the new shot over it: on the Vita the CPU copies were ~21 ms a list
  (the hiccups) and the frame read back was not the GPU's (the cuts went to black first). Now the GPU does both:
  GsGpu_ReadBack (gs_core.c transfer_begin, trxdir 1) queues OP_SNAPSHOT (the target copied into s_snap_tex), the
  read back's words are FB_MARKER (gs.c rb_fill: 512x448-ish CT32 reads only), and an upload of nothing but the
  marker into a target is the snapshot copied back (OP_COPY_TO_TARGET count 2, copy_quad). The cuts are dissolves
  now, as on the PS2. Uniform-colour uploads into targets are glClear with a scissor (count 1, IW_COPY_FILL=0: not).
  IW_FB_FEEDBACK=0: the readback zeroes as before. The render line: "copies (n of them fills)".
- Glitches in the stage: vitaGL's glGenerateMipmap makes the levels with sceGxmTransferDownscale and no sync, so a
  texture uploaded and drawn in the same list (many as a stage loads) could be read from levels still being written;
  sceGxmTransferFinish before the next op that is not an upload (s_mip_wait: once for a run of uploads).
- Shader compiles in the fight's first seconds: more variants compiled at start-up (prog_load's seen[]: 0x009,
  0x010, 0x019, 0x0cb, 0x100, 0x249, 0x259, 0x289), and prog_load falls back to app0:shaders/<key>.bin (packed from
  vita/shaders/*.bin by the Makefile; none there yet: copy ux0:data/iw/shaders from a Vita that has played a fight
  into vita/shaders and rebuild, as MH3's offline shader bank).
- The fight's own pictures a second (20-23 on the Vita, the draw thread 87-100% busy) are unchanged: r169c / r169d
  (psp2prof on the draw / game thread) say where to go next.

Builds: 169c (clang PGO ThinLTO, the profile retaken on 169's sources, md5 d645ba31), 169p (169c with -DIW_PLAY, for
playing by hand, md5 1d25c1bb), both in iw-results. The Makefile now makes the Vita objects depend on VITA_PGO: with
a new profile only the changed files had been rebuilt and ThinLTO refused the mix ("linking module flags
'ProfileSummary': IDs have conflicting values"). Rounds for when the Vita is free (tools/vita/queue/r169*.req, iw-results/queue-ready): r169a Plains fight
IW_GPU_PROF=120 (pictures a second, the intro's captures, the copies / fills line), r169b character select then stage
select lingering (the flicker in the captures), r169c / r169d psp2prof 0x2 / 0x4.

## Play build 168p and the USB send (2026-11-05)

iw-vita-168p.vpk (md5 472c5837): 168c (clang PGO ThinLTO) built with -DIW_PLAY, for the user to play by hand: it does
not read ux0:data/iw/env.txt (r168d's settings are still there, IW_PAD_SEQ included: its round was stopped before
the empty file went back). make vita VITA_DIR=build/vita-play VITA_EXTRA="-DIW_NO_FNPROF -DIW_PLAY" VITA_TC=clang
VITA_PGO=pgo/iw.profdata VITA_LD=lld VITA_LTO=1 (build/vita-play: a copy of build/vita-pgo, so only plat_vita.c
rebuilt). The Wi-Fi upload of a VPK stalled at 0 bytes; iw-results/iw-usb.sh sends a build over the profiler's USB
link instead (retail-cp's copy from host0:, as the RL port's rl-usb.sh; 168c went in 3 s, 4.7 MB/s) and installs it
over Wi-Fi, writing queue/installed.md5; iwtest.sh now sends over that link first when it is up, Wi-Fi otherwise,
and finds psp2-tooling in Documents\vita-agent-use first (the files left OneDrive). After the user plays 168p, a
round's build is installed again (installed.md5 differs) as long as 168p went in through iw-usb.sh.

## Next on the Vita (once the user says it is free; NOT before)

Build 168 = 167 + the boot picture no longer drawn again by the GL after vitaGL's logo (it flickered back for a
moment before the game's first picture; the user wants it as the BT3 port has it: IW_BOOT_GL=1 the old way). In
iw-results: iw-vita-168.vpk (gcc, md5 81007d9a), iw-vita-168c.vpk (clang PGO, md5 165a7435). Queue files for what
r167 did not get (queue-ready/, not the runner's queue; copies in tools/vita/queue): r168d / r168e psp2prof on the
draw / game thread in a fight, r168g IW_AB=hoist, r168h GPU chunks, r168i IW_AB=scull. Move them into
iw-results/queue only once the user says the Vita is free.

## r167 (2026-11-04 evening): what the Vita said

- Fights (Plains, the an85-style sequence): 167c 22.3 pictures a second (mip on) / 21.6 (off), 167 (gcc) 23.1 /
  22.1 (r152a: 19-21); the draw thread 87-100% busy: still the limit. GPU per fight picture (IW_GPU_PROF=120):
  27-30 ms median (11500 2 + 150 2 + 070 one scene 17-30 + 000 1.7 + screen 2.4), against r152a's 36-52 with the
  frame in three scenes: hoisting, the scene plan and the shadow cull took ~25% off. The shadow cull on the Vita:
  664 of 675 shadow triangles left out a picture. The render thread 21-23 ms a fight list.
- IW_AB=mip: GPU +1-2 ms with mipmaps (29.8 / 28.9, 29.5 / 27.5), pictures the same: kept. IW_AB=date3 (r167f): GPU
  27.0 on / 28.6 off, the same: the two shadow passes cost nothing measurable after the cull: kept.
- gcc (167) against clang PGO (167c): the same to within noise (gcc a little ahead, its draw thread less busy):
  PGO buys nothing measurable here; both kept being built.
- Character select (r167c, IW_AB=mdec): 28-32 drawn a second (r152a: 17-20.5).
- r167d / r167e (the profiles): the settings upload timed out right after the Wi-Fi profiler's launch (uploads.log
  "Vita response timed out"), so the game ran with no settings (no pad sequence: the title and its demo) and the
  profiles are not of a fight. iwtest.sh now tries the settings upload three times (session recover between);
  iwtest.sh.bak167 the old one. r167d's profile anyway (the demo / menus, 59.5% busy): GsRef_Vif1 20.4% of the core
  (a third of the draw thread: the VIF decode with the unpacks and the call path inlined into it), the native loops
  (vh_*) ~20%, hfp_call 3, gs_stage_gif 2.7, ref_process 1.6, memmove 1.1, nat_call 1.1.
- r167g: the Vita froze on the LiveArea (its music playing) after r167f's game had closed normally (log fetched, no
  crash dump): the agent answered nothing ("an uncertain command is pending"), the game was never launched. r167h /
  r167i not run (moved out of the queue).

Builds 155-166 are in iw-results (iw-vita-155..166.vpk; 160c / 162c / 163c / 165c / 166c the clang PGO ThinLTO
builds), none tested on the Vita yet. Queue files for 166 ready in iw-results/queue-ready/ (the runner does not look
there; move them into iw-results/queue once the Vita is free; copies in tools/vita/queue/), in order: r166a 166c's fight (r146e's Plains sequence, 360 s, IW_AB=gssig), r166b 166's (gcc) the same with IW_AB=vcall:
gcc against clang PGO by their drawn a second (r152a: 19-21); r166c 166c character select (r158a's sequence,
IW_AB=mdec); r166d / r166e 166c's fight with psp2prof on core 1 (the draw thread) / core 2 (the game thread), "prof 170
20 0x2" / "0x4" (never 0xF). iw-vita-166.vpk md5 1be0e2da, 166c 7b87678b (PGO profile of 166's sources). If 166c
misbehaves where 166 does not, the clang build is the suspect (never run on the Vita before).
Then look at the per-function profile of the draw thread: per batch (~15.8 us in r152a: loops 5, VIF commands 3.2,
unpacks 2.4, uploads 1.4) the next step depends on where the VIF commands' and loops' time goes.
What the host says about the next step (callgrind, builds 163-166): the native loops are not where a batch's time
goes on the Vita (vh_5108cf4a_78's NEON loop ~24 instructions a vertex: a GPU transform would save little); the rest
of a batch (VIF decode, unpack copy, the call path, staging, program uploads) is ~2x the loop, now ~14% less than in
163, still diffuse; a bigger step needs the Vita's profile first (r166d), or the game's model drawing done natively.
On the game thread the port's own DMA path (dma_kick, mix_open, the queue entries, the event scans) is ~13% of its
instructions on the host, guest code most of the rest, flat (memset first, now native): the PGO build is the lever
there.
Older queue (superseded by queue166 unless a 159 result is wanted): queue159/: r159a character select with the cursor going round (r152a's pad sequence), IW_AB=mdec (decimated / in
step by turns); r159b the same with psp2prof on core 1 (the draw thread, "prof 85 20 0x2"); r159c on core 3 (the GS
thread, 0x8). Never cores 0xF. Then a fight round (Plains, 360 s) against r146e-r152a's 19-21 drawn a second (the draw
state key: the GS thread's "draw states" were 24-26% of it there), IW_AB=vifnext. Look at: character select's steps a
second (60?), drawn, "for an even pace", the draw thread's ms a picture, the mirror's copies; stage select; the fights'
music underruns (cri line); the pause; stage select's stars; the eyes; the boot picture / LiveArea.
Note: r152a's fights were the draw thread's (91-96% busy, the GS thread 57-59%, 60 steps, ~20 drawn): the draw state
key (158) lightens the GS thread (the select screens' limit) more than it can raise a fight's pictures; for those,
159's command read-ahead and pooled program pieces, and above all the per-batch cost (~12 us a batch, ~3 of it the
native loop: VIF commands' loads, unpacks, program uploads, the call). An idea not tried: a second draw thread on
core 0 for every other picture, VU1 memory brought up to date by replaying the last picture's uploads (UNPACK / MPG)
without its programs; first check with IW_VU_POISON=3 whether the poisoned words the kicks send (59% of the other
programs' in build 9x's check) all come from uploads rather than from programs' own writes.
Host soak (build 159, the draw thread 20 ms slower a picture): the whole sequence, character select and stage
select decimated, three rounds of the fight loop, no hang.
The CPU budget in a fight (r152a): cores 42% (render 38) / 95% (draw) / 89% (game 82 + its threads) / 74% (GS 59,
sound 9, timer 3) at 20 drawn a second: ~300% of 400% used, and the draw, GS and render threads' work grows with the
pictures (the game's does not: the decimation). A second draw thread (each walking every picture, the other's as
the picture skip does, programs off: ~1.5x on paper) has no core to run on: core 0 would need the render thread's
57% at 30 a second and the second draw thread's ~70%. So more pictures in a fight means less work a picture: the
draw thread's per-batch cost (VIF loads, unpacks, program uploads, the call, the staging: ~9 of ~12 us), or the
transform moved to the GPU (the native loops ~30% of the draw thread, the GS thread's homogeneous blocks ~30% of
it): vunative.py's dataflow could emit vertex programs as it emits the C loops, if each fast-path program's ADC
comes from its input (strip breaks) rather than from its clipping. Or, as MH3 did for GX, the game's model drawing
done natively (the packet builders, the VIF/VU path and the GS thread's blocks all skipped): the biggest and
longest.
PGO coverage (scratchpad pgo_match.py file.c: the Vita compile's PGO hash against the profile's): mismatched among
the hot ones, gs_vu1.c qcopy/qcopy_pf (NEON vs memcpy), GsVu1_Unpack, nat_call, hfp_call, kick_body,
GsVu1_Program, rec_call, rec_match; gs_core.c rect_blocks, hash_blocks, upload_record, transfer_finish; gs.c
gif_scan, ring_next, ref_process, ref_dma_data, tok_hash; gs_gles.c state_for_cached, GsGpu_Packed, texture_slot,
state_for; tasks.c task_call; kernel.c hle_dmah: PLATFORM_VITA blocks (host checks, the Vita's spin) inside them.
If 160c's A/B shows PGO is worth it, move those blocks into helpers (calls do not count in the hash) or build the
profile host with them out (IW_PGO_GEN), and take the profile again.

## Builds 161-162 (2026-11-04)

- Build 161 (iw-vita-161.vpk, md5 c5101f9b): 160 + the mirror's still references (gs.c still_ref, below) + the PC's
  checks out of the hot functions' control flow (runtime/pc_debug.h IW_PC_DEBUG, off in the profile's host build
  -DIW_PGO_GEN and on the Vita): the PGO profile now applies to them. pgo/iw.profdata taken again (build/host-pgogen:
  make host HOST_DIR=build/host-pgogen HOST_CC="clang-18 -fprofile-instr-generate" HOST_EXTRA="-O2 -DIW_NO_FNPROF
  -DIW_PGO_GEN"; the run: menus, character select with the cursor going round, stage select, ~10 min of fights with
  IW_TEST_DRAW_MS=25 IW_TEST_DRAW_SPREAD=1 IW_TEST_DRAW_ALL=1; llvm-profdata-18 merge). Scratchpad pgo_match.py
  file.c: the hot runtime functions match, left only qcopy / qcopy_pf / bytes_equal / hash_blocks (NEON against
  memcpy on the PC) and cold ones.
- The fight's VIF stream (host IW_BATCH_LOG=n, PC: the n-th list of a fight and the two after it, each unpack with
  where its data came from and each native call): a body part is its program uploaded (three MPG pieces at 0x000,
  0x100, 0x200: 256 + 256 + 77-92 instruction pairs, 4.7 KB; two programs A B A B), its constants (UNPACK 28
  quadwords to 0, MSCAL 0; 11 to 0x30), then one batch a triangle strip, longest first (UNPACK V4-32 to TOPS +
  MSCNT, 3 quadwords a vertex: 7-9 vertices on average, 6-51). Four character programs (6fcc31fd, 9d7b9307, 19b3e9d3,
  d8bfbb85: four materials, ~210 batches a list each, each reading its own part of hle_skin's output at 0x1e5xxxx
  once: nothing drawn twice) and the stage's 5108cf4a. ~640 MPG pieces a list. 6fcc31fd_150's loop is a 4x4 matrix
  times the position, ST passed on, RGBA and fog constant: the per-batch costs around it are most of the draw thread.
- Build 162: program pieces from the upload pool left there (gs_vu1.c sLz / micro_sync; IW_VU_LAZY=0: copied at once,
  IW_AB=vlazy): the compiled programs and the native loops never read micro memory, only the interpreter and the
  match's compares, which copy the pieces in first; an upload over part of a piece copies that one in, over all of
  it forgets it; the pool's writes copy in the pieces they go over. A body part's 4.7 KB not copied (~100 a picture).
  Host: of ~17000 pool hits a second all but a few hundred left in the pool; the VU1 line counts them.
- Build 162: a program piece's read-ahead only the lines GsVu1_Program's key reads, not up to 1 KB of it (gs_core.c;
  IW_AB=vmpgpf: the whole piece by turns).
- Build 162: the GS thread's draw states by a signature of the registers (gs_core.c gGsRegSig: each register's hash
  of the bits the state reads, XORed in and out as they change (SETRI, prim_update; gs_regsig_reset after the
  registers are put back whole); gs_gles.c dsig_find / dsig_put: the last four states of each context, with their
  texture slot as the MRU keeps it) instead of the key built and hashed (state_for_cached) at every change: the VU1
  programs' A B A B (an object, its outline) changes the state at nearly every block (r152a: "draw states" 26% of the
  GS thread; host perf draw_begin 22% of it, a quarter of that on the key's hash). IW_GS_SIG=0: not; IW_AB=gssig;
  IW_GS_SIG_CHECK=1 (PC): each state found also worked out: 9.2M, none different. Host fight: ~44-52k of ~50k states a
  second found by the signature. The gs line counts them.
- iw-vita-162.vpk (gcc, md5 c0687cbb) and iw-vita-162c.vpk (clang + PGO + ThinLTO, md5 d2cbb891; the profile taken
  again on 162's sources, pgo/iw.profdata; build/vita-pgo's objects deleted first: make does not see a new profile)
  in iw-results.
- Build 163: the game's memset (0x11def8, mislabelled ExecuteScript_MMI2 in the old map) and memcpy (0x11dd40) natively
  (hle_libc.c, the linker's --wrap: Makefile; IW_HLE_MEM=0: the recompiled ones): host perf of a fight's game thread
  (scratchpad perfgame.sh; very flat otherwise) had memset first at 3%, ~11000 calls a second (1.7 MB/s), memcpy ~1800
  (230 KB/s). The range mapped once (main memory or its uncached mirrors) and set / copied by the C library; the
  scratchpad, registers, ranges leaving main memory, overlapping copies and counts over 32 bits go to the recompiled
  ones (none in a fight); the registers left as the loops leave them. IW_HLE_MEM_CHECK=1 (PC): each call also run
  recompiled from the same state and compared: 2.98M calls, none different (an earlier run's 2 were another thread's
  writes into the range between the two runs). The ee line counts them. iw-vita-163.vpk md5 82dac4b2, 163c 30f60bd9
  (the PGO profile of 162).
- Build 164, the draw thread's instructions a batch (host callgrind of a fight's draw thread: scratchpad cgdraw.sh,
  build/host-prof = make host HOST_DIR=build/host-prof HOST_CC=clang HOST_EXTRA="-O2 -fno-omit-frame-pointer"): ~3370
  a fast-path batch, of which the native loop ~1250 on the PC (its FTOI scalar there; on the Vita the loop is NEON,
  vh_5108cf4a_78's 4-vertex loop 94 instructions, ~24 a vertex, so there the rest is most of it): vif 17%, the
  batch's packet after its vertices kicked separately (GsVu1_Kick 5%: reserve, copy, commit), the unpacks' copies,
  GsVu1_Call / hfp_call ~150 each, GsVu1_Program's memo loops. Now: the packet after a fast-path batch's vertices
  (up to 256 bytes, not wrapping) put right after the block in the room reserved with it (kick_inline; IW_AB=kinl:
  kicked by turns; the same bytes in the same order); the VIF NOP codes (~2.4 a batch, most DMA tags' first code)
  passed over before the decode (vif's own instructions -19%); GsVu1_Program's upload memo looked at only when an
  entry covers the upload's stretch of micro memory (sUpMemoCover: its two 64-entry loops were half of the function's
  instructions); kick_body's 16 KB buffer static (on the stack it moved every kick's callees 16 KB away); the VIF
  read-ahead's size read once. Host: ~3180 a batch (cg165, before the memo change). IW_MIX_LOG=n (PC): n mixed
  entries' segments in a fight. Host fight pictures as before, the checks (IW_GS_SIG_CHECK, IW_VU_SIG_CHECK,
  IW_VU_UPCACHE_CHECK, IW_UPMEMO_CHECK) clean. iw-vita-164.vpk md5 b928f4e6.
- Build 165: a batch continuation (MSCNT) whose program has a fast-path loop goes from GsVu1_Call straight to
  hfp_call when nothing asks otherwise (no dump / call log, natives and the fast path on, the match up to date, the
  worker off, not the one call in 64 that is timed; IW_AB=vcall: the long way by turns); a V4-32 unpack to consecutive
  quadwords copies at once from GsVu1_Unpack (unpack_body's own case, its format checks skipped); the upload memo's
  live entries kept together when one is forgotten (a fight's few from the game's image looked at, not the menus' 64
  slots: the cover bits alone did not do it, the image's uploads in a fight share micro memory's stretches). Host
  callgrind: ~3080 instructions a fast-path batch (cg166) against ~3370 in 163 (cg163), before the compaction; the
  checks clean (IW_UPMEMO_CHECK, IW_VU_SIG_CHECK, IW_VU_UPCACHE_CHECK, IW_GS_SIG_CHECK), fight pictures as before.
- Build 166: DMA tags without data whose two VIF codes are NOPs (MIX data of 8 bytes, references' TTE pairs of zeros)
  passed over by the draw thread when the VIF waits for nothing (GsRef_Vif1Idle): the effects' kind of object (its
  program, 28 + 11 quadwords of constants, a DIRECT of GS registers and one strip, IW_MIX_LOG) has ~4 a time, each a
  trip through vif before; an UNPACK V4-32's word count without the call (the last STCYCL's WL > CL kept, s_vif_wlgt).
  Host callgrind ~2910 instructions a fast-path batch (cg168) against ~3370 in 163: the characters' strips come inside
  big references (2-20 KB of hle_skin's output with their own UNPACK / MSCNT codes between the strips, TTE NOPs), so
  the per-strip work is vif's decode inside one stream: a "strip at once" path keyed on the tags' codes never matched
  and was taken out again.
- The clang PGO build's VU code checked under qemu (tools/vu/harness_clang.sh: the compiled programs and native loops
  built by clang-18 with the profile, as 166c; tools/vu/harness.sh OUT=vuh-gcc the same by gcc): a dump of 2000 fight
  calls (host IW_VU_NATIVE=0 IW_VU_REC_DUMP=file IW_VU_REC_DUMP_FRAME=9000; the dump now copies micro memory's pieces
  in first), "native": 433 native batches against the compiled programs, none different, for both compilers.
- Host A/B (scratchpad abshots.sh): menus the same to the pixel; fights with the decimation on diverge between runs
  (the AI: which steps are drawn changes what the game's random numbers are used for), so the picture check is with
  IW_DECIMATE=0 (ab162d).

## Builds 149+ (2026-11-03): select screens, stage intro, Square mashing

- Character select's wheels missing their bottom, stage select's ring and pictures gone for a picture after each
  change of stage: gs_gles.c noop_draw left out the game's depth clear (a full-screen draw at depth 0, ZTST ALWAYS,
  blend leaving the colour) when its list's later draws passed anyway. The wheels then failed against a sky band's
  depth (op 18, 0.000098 > the wheels' 0.000032, GEQUAL); a frame cut in two at a vertical blank (the new stage's
  pictures decoding) left the clear alone in its list, and the ring was tested against the last frame's depth.
  Draws that write depth are never left out now. Host: brightness per shown picture (IW_SHOW_STATS) had one-picture
  spikes of +7..+13 after every change of stage; none after.
- Debugging added: IW_CLOCK_STEPS=1 (IW_SHOW_VB and IW_GPU_AREA_VB count the game's logic steps: the same game
  state from run to run, unlike vertical blanks), the area log lists the homogeneous draws and the uploads (slot,
  size, tbp/psm/cbp, pixels with alpha 0, hash), IW_RB_LOG names each read back that waited.
- Stage intro stutter (r147a, Plains): the game reads the whole 070 buffer back 10-17 times a second for the
  first seconds of the intro; on the Vita most waited for the draw and GS threads (127 ms/s) and read (150 ms/s),
  on the host all were zeros at once. gs.c now also answers at once a read of pages the GPU has drawn into (frame
  and written depth buffers, gs_gles.c g_gpu_pages): GS memory never holds the GPU's picture, so what such a read
  gets there was never the picture anyway. IW_AB=rbgpu: not. The waits line counts the waits by reason (out of a
  fight, transfer setting unknown, pages with data) to tell on the Vita what remains.
- Square mashing (qte.c, --wrap=F_00203470 Player_QTEInputs): see the file's comment. The pad record: 0x4ad6c0 +
  0xbc * pad; +0x0c buttons held, +0x0e newly pressed (Square 0x8000, Triangle 0x1000, Circle 0x2000, Cross
  0x4000; Up 0x10 Right 0x20 Down 0x40 Left 0x80), +0xb4 bit 1 the vibration's enable (Options_ApplySettings ->
  0x14b370). Player+0x44 the pad (negative for the AI), +0x450 the stick quadrants' ring (4 shorts), +0x458 its
  newest, +0x459 its count. The stick prompt: LeverSpriteDraw_ (0x25c9a0, kinds 0-2: the HUD table's entries
  49/51/53 + side), LeverSpriteRotatingOnScreenDisplay_Fix__ (0x25cab0, entry 49 + side, turning), the HUD
  table = *(*(*(gp-0x7e30)+0x1114)+0x14), gp 0x4a35f0. Host IW_TEST_LEVER=step,kind shows it in a fight.
  The fatigue "lever" (0x203000) counts new presses of the d-pad and the face buttons: mashing already.
  The setting: the Controller options' Vibration (Options -> Controller; the options record 0x5c4cac + 0xa * pad,
  +8 the button config, +9 vibration 0 ON / 1 OFF; the pad record's +0xb4 bit 0 = off). Its label picture (176x64
  4-bit, "Config." / "Vibration", upload hash f67bc47eac668074) gets "Square Mash" painted in its own palette
  (tools/replace/labels.py -> runtime/upload_replace_paint.h, upload_replace.c's Paint list); its help line (120x52
  4-bit, hash 735180fa92eb6299) reads "Square instead of / turning the stick.".
  The prompt: the HUD picture (256x256 8-bit at tbp 2d60 in a fight: the stick's 8 frames in 60x48 cells, 4 a row,
  the star at 3,98, the "V") is changed as it is decoded (runtime/tex_patch.c: rows 0-95 hashed): Square buttons
  drawn like the game's quick-time buttons (the Dragon Rush / ultimate prompts' picture, 256x256 at tbp 2a00 in a
  fight: round buttons seen at an angle, up in its first row, pushed in its second), pushed down and coming up
  through the 8 frames. Host IW_TEST_LEVER=step,9 calls Player_QTEInputs with Square pressed and not.
- r149a (build 149, Plains, IW_AB=rbgpu): fights 15 drawn a second against 19-21 in r146e-r147a: the GS thread's
  "draw states" went from 27% to 46-53% of it (its states ~70 us each slower). The GPU page marking looked at every
  page of both buffers in each state worked out, in a shared map: build 150 marks only when the buffers change, in
  32-page words, from a copy of its own. The intro's waiting reads were all "setting unknown" (10.8/s): the scan's
  1 KB budget had reset the setting; build 150 answers those as the last read when that was of GPU pages.
- Build 151: the pause showed the stage alone from another camera, no fighters or gauges. Start in a fight
  (Battle_PauseLeave_ 0x209370, really the pause's start) sets battle+0x10000-0x73eb and makes a priority-0 task,
  Gs_DrawFrameCopyQuadTimed_ (0x27f5a0, countdown at +0x30), that the next step copies the displayed picture (000)
  into the buffer after the draw buffer (0e0, gp-0x753c holds its byte address); the pause menu
  (VsMode_PauseMenuMiscGraphicRender 0x24c950 -> Gs_DrawFrameCopyQuad 0x27f780) draws 0e0 behind itself, dimmed.
  The copy's step was usually undrawn (its transfers dropped): 0e0 still had the stage intro's last picture (the
  intro draws its effect there). tasks.c draws that step. Host IW_TGT_LOG=1 logs the targets each list draws into
  and from, when they change.
- LiveArea / boot: sce_sys/pic0.png (the system's picture while the app starts, 8-bit palette like BT3's) and the
  same picture in the app (vita/boot.z, zlib RGBA 960x544, plat_vita.c) until the game's first picture; both from
  bg0 + frame1 (tools/vita/bootimg.py). template.xml content-rev 2 and APP_VER (Makefile, the build's number) so
  that an install over the last one is taken as an update and the LiveArea read again.
- Stage select's star lines (r150a's capture: a bright line under or beside a star now and then; never on the host):
  the stars are 8-11 pixel sprites of a 64x64 picture (the star in its top left 24x24, solid pictures right of and
  below it) minified about 2:1; the baked box (sprite_bake_box) extends the coordinates past the box to the edges, so
  a pixel row more at an edge than the bake assumes reads the next picture. Sprites under 16 pixels keep the box in
  the shader now, minified ones keep their edges inside it.
- Build 152, the eyes (skin coloured in fights and character select, host too): each body part is drawn with its
  texture modulated (the face's picture white and grey, alpha 0x80 only in the eyes), then shaded with Cd - Cs * As
  from a ramp of skin / cloth colours (alpha 0x42) with TEST.DATE, DATM 0 (TEST 0x54000): the eyes, alpha 0x80 in the
  frame, are left white. The destination alpha test was not done at all. gs_gles.c date_mode / gc_blend do it by
  blending (P = 1 - Ad or Ad on what the draw adds, the shader multiplying the colour by its alpha when the blend's
  source factor is As: PV_PREMUL) for blends whose destination factor is 1 or 0; the shadows' DATE (TEST 0x5c00d,
  Cs*As + Cd*(1-As)) stays undone. IW_DATE=0: off. Host: IW_TGT_DUMP=fbp,step,dir dumps a target (target 150 is the
  shadow map), the area log gives the homogeneous draws' screen box, st range and alpha.
- Build 152, character select (r150a/r151a: the draw thread 87% busy, the game at 27-40 steps a second): its packet
  buffers are the same memory every step (IW_DMA_LOG=a-b: VIF1 chains from 0x7af9c0.. each step), the game waits for
  a step's transfers before writing the next. A step beginning with the draw thread not done with the last one's
  picture has its transfers dropped (tasks.c, at most one in two; IW_MENU_DROP=0 off, 2 every other step for tests;
  IW_AB=mdrop). Host IW_MENU_DROP=2: the same pictures as without. The perf report's frame line counts them.
  r152a (IW_AB=mdrop): 42.6 steps a second with it against 38.4, but 17 pictures drawn against 20.5: off by
  default (IW_MENU_DROP=1). Nothing there is saturated (draw thread 64%, GS 43%, the game 39%, the EE idle 75%): each
  step waits for its transfers to end before the next vertical blank, a picture's draw thread time (~17-20 ms) and
  the step's own (~9 ms) in series, so most steps take two blanks. What would help: the step's transfers ending
  before the draw thread has worked them (copied), or dropping by the 60 Hz clock with two drops in a row allowed.
- Build 154, character select in step with the draw thread (tasks.c, IW_MENU_ASYNC=1 default, IW_AB=masync): its
  transfers end at once as a decimated fight's (gs.c dma_ref's packet buffer rule: gp-0x77d0..gp-0x77cc copied,
  0x7af980-0x8af980 here, the rest by reference), and each step begins by copying to the mirror what the draw thread
  has not read yet of the last one (gs_dq_shadow, which waits for the one before). The picture skip is off there.
  Host, the draw thread made 20 ms slower a drawn picture (IW_TEST_DRAW_MS=20 IW_TEST_DRAW_ALL=1, GPU_NULL): 30 steps
  a second (every other blank) against 44 with all drawn (51 with the picture skip, 25.5 drawn). Pictures the same.
- Build 155, character select decimated (tasks.c, IW_MENU_DEC=1 default, IW_AB=mdec): in step (154) the game still
  waited for the draw thread a picture ahead, so the game's steps were the draw thread's pictures and everything in
  character select (the wheels turning, the cursor, the models' animation: all by the step) ran at that rate. Now
  the game steps at its own pace and a step is drawn when the draw thread is through the last drawn picture, or
  past the one before it and IW_MENU_FRAC thousandths (500) into the last (one picture ahead, its rest in the
  mirror); otherwise its transfers are dropped (as an undrawn fight step's), at most IW_MENU_RUN (4) in a row. After
  a dropped step nothing new references main memory, so the mirror's stretch stands (no second copy). Host, the draw
  thread 20 ms slower a picture spread over its entries (IW_TEST_DRAW_MS=20 IW_TEST_DRAW_ALL=1
  IW_TEST_DRAW_SPREAD=1, new: all at the picture's end made the mirror's wait for the entry being worked as long as
  the whole sleep): in step 30 steps a second, 31 drawn; decimated 59-60 steps, 32 drawn. Pictures the same as
  without (the cursor going down the wheel, the models and bust-ups loaded as it goes), the flow on to the fight.
  An even pace (IW_MENU_EVEN=1 default, IW_AB=meven): once a step had to be dropped with the draw thread's pictures
  taking 14.5 ms or more (gs.c g_draw_pic_us: its time from frame to frame that ran VU1 programs, its waits for work
  left out, averaged over ~8; in the frame line), the step after each drawn one is dropped too, so the pictures come
  every other step (30 a second, the wheels turning evenly) rather than one step apart and then two; back to every
  step once they take under 15.5 ms for 60 drawn steps. Host: +20 ms a picture 60 steps, 29.7 drawn, even; +12 ms
  (17-20 ms a picture measured) the same; +6 ms (10 ms) 60 drawn of 60.
  The mirror there (frame line: its copies a second and their size): a drawn step's picture the draw thread is not
  through when the next step begins has its rest copied, 1.4-1.5 MB a time with the draw thread 30 ms a picture
  (host +20 ms), ~350 KB at 19 ms. When the draw thread is on that picture and its time a picture less its time on it
  so far is under IW_MENU_WAIT_US (3000), the game waits for it instead (gs.c g_draw_pic_start_us; IW_AB=mwait): host
  +12 ms, half the copies become waits, still 59-60 steps a second.
- Build 157: stage select decimated too (tasks.c: its wheel's tasks 0x2d9420 / 0x2d9270 / 0x2d9a80 seen last step,
  IW_MENU_STAGE=1 default; host with the slow draw thread: the stage pictures, the ring and the stage intro as
  without). The mirror leaves pictures' bytes to main memory (gs.c s_imgset, IW_SH_IMG=1 default, 2 counted only, 3
  PC: the references it copies and the set's stretches near them): the draw thread records each whole run of GIF
  IMAGE data (tags and bytes, 4 KB or more) that it found where a reference lies; a reference that is such a run (or
  one after its first quadword: the texture packets' VIF codes) is marked (DmaRef pad 0x200, MixSeg flags 4) and read
  from main memory instead of being copied. A picture's bytes the game changes meanwhile only come a picture early;
  the disc's reads forget the stretches they overwrite (cdimage.c). Character select (host, +20 ms): the copies
  ~1.45 MB -> ~0.58 MB each (0.9 MB of pictures), the game thread's mirror share 17-18% -> 12.7%; stage select's
  copies were 2.9 MB each. Fights' copies are hardly pictures (skinned vertices). Pictures through character select
  (the cursor going down the wheel), stage select, the stage intro and the fight as without.
- Build 156, the GS thread's uploads (stage select r152a: the GS thread 88% busy, 287 ms/s in uploads, 3060 a second;
  character select 142 ms/s): each upload marks every block it covers with its id and owner (rect_blocks), the owner
  change looked up in the uploads' table block by block (block_owner: pend_of of the old owner, 4096 entries), the
  block's number through Gs_BlockPtr. Stage select uploads 600x450 8-bit pictures several times a picture (1100
  blocks each; host IW_UPLOAD_COUNT=lo-hi with IW_WATCH_TASK=2d9270: the uploads by kind and way, here all tokens
  known). Now the block numbers are worked out in the loop and a run of blocks taken from the same upload is counted
  down at once (the same counts as block by block); the texture identity's walk (each texture a draw state reads)
  works its block numbers out the same way. IW_RB_FAST=0: as before; IW_RB_CHECK=1 (PC): both ways compared, none
  different through the menus, character select, stage select and a fight.
- Build 158, the GS thread's draw states (character select r152a: "draw states" 12% of the GS thread, ~157 worked
  out a picture; host ~260): the state table's key held whole registers, but character select's sprites each come
  with their own region clamp (CLAMP's MINU..MAXV, not read by the state), TEST's upper word and FOGCOL hold junk the
  game leaves there (FOGCOL's upper bits change from draw to draw, read only with FGE anyway). The key keeps only the
  bits state_for reads (IW_SCACHE_FULLKEY=1: whole), and the table is 1024 entries in pairs (IW_SCACHE_SMALL=1: 256,
  one way). Host: states worked out 4500-5100/s -> 2200-2350/s; the rest are textures uploaded to another place
  each picture (TBP moves round a ring in GS memory), whose slot is found by identity anyway. IW_SCACHE_CHECK=1 (PC):
  each state found also worked out and compared: 500000, none different. IW_TGEN_LOG=1 (PC): the targets'
  generation moves and the table's misses every 120 lists; IW_SCACHE_LOG=n: n missed keys.
  In a fight (host, the same run with IW_SCACHE_FULLKEY=1 against without): 1220-2567 states worked out a second
  -> 106-180 (fogcol's junk most of it): the fight's "draw states" were 27% of the GS thread on the Vita (r146e).
- Build 159: the next VIF command's line asked for as a command with data (or DIRECT) begins (gs_core.c; IW_AB=vifnext;
  host perf: 57% of vif's own time on the instructions after each command's load); VU1 program pieces of an odd
  number of instruction pairs kept in the upload pool too (a character's programs come in three pieces, the last of
  77-92 instructions, read from the game's packets each time): host fight, of 4693 uploads a second 4511 from the
  pool and 180 known from the game's image (before: ~700 a second from the packets). IW_VU_UPCACHE_CHECK=1: 100000
  hits, none wrong.
- Build 160 (after Grarak's MH3 port's docs/optimizations, now cloned in the scratchpad): the mirror's stretch read
  with relaxed loads and a fence only inside it (two barriers an entry less; the A9 waits at each dmb: ring_next,
  ref_process and ring_done had the most in the ELF); the draw thread looks on 2 ms before it sleeps (IW_DQ_SPIN_US:
  core 1 is its own; MH3's draw thread spins up to 20 ms, a parked thread's wake 0.1-1.9 ms there; character select
  woke it ~400 times a second). And a clang + PGO + ThinLTO build of the same code beside the gcc one (iw-vita-160c:
  make vita VITA_DIR=build/vita-pgo VITA_EXTRA=-DIW_NO_FNPROF VITA_TC=clang VITA_PGO=pgo/iw.profdata VITA_LD=lld
  VITA_LTO=1; MH3: +13% from PGO on the Vita). The profile (pgo/iw.profdata): host clang-18 -fprofile-instr-generate
  -O2 -DIW_NO_FNPROF (build/host-pgogen), one run: the menus, character select with the cursor going round, stage
  select, 10 min of fights, the draw thread slowed as the Vita's (IW_TEST_DRAW_MS=25 SPREAD ALL: the decimation's
  undrawn steps as common as there); LLVM_PROFILE_FILE, written every 20 s by kernel.c; llvm-profdata-18 merge. The
  generated game and VU loops match it whole; runtime functions with PLATFORM_VITA blocks inside them do not (gs_vu1.c
  10 of 54, gs_gles.c 10 of 123, gs_core.c 5 of 102: -Wprofile-instr-out-of-date) and keep the plain -O2. Never run
  on the Vita before as far as the notes go: an A/B against 160 first.
- Build 161, the mirror leaves still references to main memory (gs.c still_ref; IW_SH_STILL=1 default, 2 counted,
  IW_SH_STILL_N=3, IW_AB=shstill): r152a's fights copied 0.8-1 MB a drawn step on the game thread (the decimation's
  drawn step 28-30 ms there against 10 undrawn: D x 29 + (60 - D) x 10 = 1000 puts the game thread's own limit at
  ~21 drawn a second, the draw thread's at ~20: both have to come down). Host IW_SH_HIST=2 (new: each copied
  reference's bytes against the last time that place and length was copied): ~70% the same. A reference of 2 KB or
  more outside the pages the skinning writes (hle_skin.c g_skin_pages, on the Vita too now: a byte a 4 KB page)
  whose sample (every 8th 32-byte block, the last 32 bytes) was the same the last 3 times the mirror met it is marked
  to be read from main memory. Host fight, the draw thread 30 ms slower a picture: of ~300-380 KB a step not yet read,
  ~120 KB copied, the rest pictures' bytes and still references; the game thread's mirror share 17-20% -> 11-20%
  (with the waits). Fight pictures (transformations, beams, the HUD) as without.
- Build 154, the upload tokens' hash (gs.c tok_hash): a picture uploaded from the same place with the same length and
  the same sample (every 8th 32-byte block and the last 32 bytes) keeps its hash. Character select's uploads are 4-64
  KB (under the sparse hash's 256 KB), 1.8 MB a picture, all repeats: Gs_TokenHash was 22% of the draw thread (host
  perf). IW_TOK_FP_CHECK=1 (host) hashes anyway and logs a sample that missed a change: none through the menus,
  character select with the cursor moving, stage select and a fight (99% known by the sample). IW_TOK_FP=0: off.
  The rest of the draw thread there (host perf): vif 19% (75% of it the stall on each VIF code's load: the stream is
  memory-bound), the GS thread's wakes 14%, memmove 7%, VU1 programs' uploads (7236/s, none the same again).
- Build 153, the fights' music stuttering (r147a-r152a, host an83/an87 too, later in a fight): its stream comes in
  16 KB chunks (85 ms) and only ~10 a second (40.8k samples/s for 48k, 130 underruns a period). cri.c handed a chunk
  back to the EE only once played; with the stream's IOP buffer one chunk, each waited a DTX round and the EE's refill
  after it. CRI's IOP module hands a chunk back once it has moved its PCM on to the sound chip: cri.c now copies a
  chunk's PCM when it comes (2 a channel, IW_CRI_COPY=0: not) and hands it back at once.

## The render decimation (build 90): the fight at full speed

The game is a list of tasks (0x140200 runs them in priority order once a step; each has a name at +0). A fight's
step: the draw band, priorities 0x3000-0x3fff ("[BTL] PRE DRAW", "BG DRAW", "[PLY] DRAW" (the skinning),
"[PLY] SHDW DRAW", "BG TRS DRAW", "AR DRAW", "FIX DRAW" (the HUD), ...), then the logic ("[BTL] MAIN" 4100,
"[PLY] MAIN" 5000, "[PLY] POST EXEC" 5300, "[CAM] MAIN" 5500, "BG MAIN", "AR UPDATE", ...), then system tasks
("# FADE #", "# EFFECT #": these draw every step). On the Vita the draw band is ~3/4 of the game thread.

tasks.c (iw_call hands it each task call from 0x14023c): in a fight, a step the game starts behind its 60-a-second
clock leaves the draw band out (not tasks named MAIN), its VIF1 / GIF transfers are dropped (hw.c g_dec_drop: the
overlays would pile up on a picture not redrawn), and kernel.c's timer thread gives its vertical blank as soon as the
game is ready to flip (catch-up blanks). Async: while decimating, transfers end at once (gs.c, hybrid mode) with
what lies in the game's packet buffer (gp-0x77d0..-0x77cc, 0x7af980-0x8af980: rewritten from its start every step)
copied and the rest by reference; a step is drawn when the draw thread is past the last drawn picture's queue mark,
and a drawn step's draw tasks wait for that mark. The render thread does not show a copy of a picture already
shown (the game copies its picture into the displayed buffer at every flip).

Host checks: IW_SHADOW (a step run without its draw band and compared): only the camera matrix (52e700, written by
PRE DRAW) and the players' screen positions computed from it (player+0x1a50) differ, i.e. a stale camera for the
undrawn steps; IW_DMA_CHECK with the decimation: no referenced data changed before the draw thread read it (2.5 GB);
IW_TEST_DRAW_MS=40 (a drawn picture costs the draw thread 40 ms more): 60 steps/s, 19.5 drawn/s.
IW_DECIMATE=0 off; IW_DECIMATE_ASYNC=0 (or IW_AB=dasync) waits for each drawn picture; IW_DECIMATE_MAX (5) undrawn
in a row at most; IW_DECIMATE_CAP (8) steps behind before the clock lets go. The "tasks:" line: steps/s and drawn.

## Where a decimated fight's time goes (r99a, build 99: 60 steps/s, 19-21 drawn/s)

- cpu: game 68% (core 2) + l2pf 18% (core 2, below the game) = core 2 93%; draw 83% (core 1); gs 62% + audio 8% +
  timer 4% (core 3, 76%); render 35% (core 0: 65% of a core free).
- The game's thread: a drawn step 31-33 ms (26-27 of it its tasks: [PLY] DRAW 7 ms, SHDW DRAW 4, BG DRAW 3.5,
  BG POST DRAW 1.8, the logic ~4), an undrawn one 9-10 ms (3.9 of it tasks). Build 102's report splits the rest:
  the drawn step's wait / mirror copy, the EE idle, the game's other threads (host: the undrawn steps' idle is the
  early blank waiting for the draw thread to be ready, i.e. the draw thread).
- The draw thread (sampled): unpacks 19%, VU1 fast-path loops 27%, VU1 calls (the rest) 11%, waiting for the GS
  thread 11%, programs recognised 5%, program uploads 4%, GIF kicks 3%, compiled programs 3%, waiting 2-4%.
- The GS thread (sampled): homogeneous blocks 33%, draw states 21%, GIF 15%, textures 5%, waiting 20%.
- ~3400 draw calls a list (only ~170 states): the render thread 17 ms a list.
- With IW_DMA_MIX on the game waited 32 ms/s for room in the 512 KB draw queue (0 with it off), and l2pf touched
  ~1 GB/s (28 MB/s with it off): to look into (host IW_L2PF=1).
- Undrawn because the draw thread was busy ~70%, behind the clock ~30%.

## Builds 137-140, r138a, r139a/b (2026-10-29 night)

- Build 137: the sampled EE place kept per guest thread across a switch (r136a's "system calls 76%" was a resumed
  thread running on with the blocked one's place).
- Build 138: no catch-up blank while the game's main thread runs (it sets its flip flag before its frame's last
  scratchpad transfers; a blank taken before their end handlers did not flip: 13-16 ms sleeps in r136a's traces).
  r138a Plains IW_AB=vbdmac (both waits on / off): drawn 23.3 / 19.8 (r131a, the DMA-end wait alone: 20.8 / 18.3).
- Build 139: the scratchpad's whole loads / saves lazy (hw.c g_spr_lazy_src): a fight's step swaps all 16 KB of it
  out and in twice through two save areas (0x18b7d0 / 0x18b860: 0x4b64c0 / 0x4ba4c0, ch8 out, ch9 in) and nothing
  else touches it (host: no CPU access to it in a fight, IW_SPR_CHECK=1 found no difference across a fight and its
  menus). ch8 / ch9 went from 12-14 ms/s each to 0.5 on the Vita. The ee line has per-channel KB/s, a timed sample
  of the safe points, and the slow memory path's accesses by region (none to the scratchpad; ~100k/s uncached RAM,
  ~50k/s hardware registers).
- r139a Plains IW_AB=vbdmac: 22.2 / 20.6; r139b Mountains IW_AB=vbdmac: 21.3 / 19.3 (r132b: 19.2 / 18.2). In
  both the GS thread is now the limit: it waits 8-9% (sampled), the draw thread waits for it 18%. Yet its run
  time (cpu line) is 52% of the time: ~40% of it runnable or blocked somewhere not marked. Core 3 is the system's
  too (our threads there add up to ~69%): build 140's IW_AB=gs0 / gsswap / gsalone move it (or the sound / timer
  threads) at run time.
- Safe points on the Vita (r139a): the kernel's lock ~0.4 us, the delivery ~2 us of machinery plus ~1 us per guest
  handler (1.5 a delivery), the reschedule ~0.3 us; ~6000 a second. Build 140: the DMA queue's two DMAC handlers
  (0x13ba90, 0x13bc50) natively (kernel.c hle_dmah, IW_HLE_DMAH=0 / IW_AB=dmah; host IW_DMAH_CHECK=1: 524k
  compared, none differ), and the handler scan only over the slots in use.
- 2026-11-03 evening: the user moved the folder off OneDrive: now C:\Users\<user>\Desktop\Dragon Ball Z - Infinite World
  (device_bash: $HOME/mnt/<user>--Desktop--Dragon Ball Z - Infinite World; WSL: /mnt/c/Users/<user>/Desktop/...). The
  runner scripts' R path changed to it (iw-auto.sh, iwtest.sh, iwlog.sh, iwdisc.sh; .bak-onedrive copies); the
  bt3-results queue and psp2-tooling stay under OneDrive/Documents. iw-vita-146 / 147 uploaded (md5 72629b81 /
  8c578538), queue/r146a-f, r147a as .hold.
- 2026-11-03 (the Vita away): whole-game instruction profiles on the host with callgrind (build/host-prof: make host
  HOST_DIR=build/host-prof HOST_CC=clang HOST_EXTRA="-O2 -fno-omit-frame-pointer"; valgrind --tool=callgrind
  --fair-sched=yes --instr-atstart=no --separate-threads=yes, callgrind_control -i on once the fight runs, -d after
  ~10 min; IW_VU_WORKER=0 IW_ARENA_HOST=1 to look like the Vita; without --fair-sched the game's DMA wait 0x13b630
  spins and starves the others). Per fast-path batch: GS thread ~2440 instructions (GsGpu_HV 27%, draw_begin 15%,
  hv_from_soa + the SoA ADC loop ~29%, Gs_Gif 12%), draw thread ~3400 (vif 17-22%, natives ~25%, gs_stage_gif +
  memcpy ~10%), audio thread (cri_mix 63%, ams_mix 35%) a third of the GS thread's instructions, and on the Vita it
  shares core 3 with the GS thread. Normalise per GsGpu_HV call, and only across windows with the same mix
  (GsGpu_Transfer showed up in some windows at 16%).
- Build 142: the fast path's vertices one after another (g_hv_aos, hv_put4s / hv_puts write records; the GS thread
  no longer converts): GS thread -24% instructions a batch, draw thread +2% (IW_HV_AOS_CHECK: 412M vertices the
  same; IW_HV_AOS=0 / IW_AB=hvaos). The state MRU by hash + index order: no measurable change (kept; the slot memo
  check clean). IW_HV_DIRECT on top: GS -10% a batch, draw +7%: only if the GS thread stays the limit.
  [PLY] DRAW inclusive (host, IW_FN_STACK): skinning 24%, DMA kicks 16%, packet builders ~25% (0x132c18, 0x1327f0,
  0x1324a0, 0x133770, 0x141c90), hair / cloth physics PhysGroup_Update 15% (BoneChain_*), 0x13a1f0 5%.
- Build 143 = 142 + vitaGL e119b3e. Build 144: 142 + the reads back's scan budget inline, the chain's counters once
  a chain, sb / sh map the uncached mirror inline (iwcpu.h: gen-usa rebuilt), the dump check, no io counters.
  Build 146: 144 + the CRI mixer's fast way at the output rate (IW_CRI_CHECK clean, ~3/4 of the frames; IW_CRI_FAST=0)
  + the strips' ADC bytes read in the index loop. Build 147 = 146 + vitaGL e119b3e.
  Queue (scratchpad queue146/, the user's folder was empty): r146a hvaos, r146b gsswap, r146c gs0, r146d gsalone,
  r146e dmah, r146f IW_HV_DIRECT=1 + hvaos, r147a (new vitaGL) hvaos; Plains, 360 s. (Builds 140-145 superseded.)
- 2026-11-03: build 140 built (iw-140.elf, vpk md5 73c43a0f, LiveArea in it). Build 141 = 140's objects linked
  with vitaGL e119b3e (2026-11-02: uniform fast paths, glUseProgram dirty flags, matrix ops, per-FBO MSAA; our patch
  rebased: tools/vitagl/vitagl-iw-e119b3e.patch, the custom_shaders.c part now upstream; built in /root/vitaGL-new
  into build/vitagl-new; make ... VITAGL_DIR=build/vitagl-new), vpk md5 79967d6e. NOTE build/vita-nofn/iw.elf is
  141's now: a plain make would not relink it with the old vitaGL (touch build/vitagl/libvitaGL.a first).
  Queue files ready in the scratchpad (queue140/: r140a gs0, r140b gsswap, r140c gsalone, r140d dmah, r140e dmah +
  IW_HV_DIRECT=1, r141a dmah): the user's Desktop folder looked empty (moved?), not uploaded yet.
- PAUSED here (21:30, the user asked to stop for the usage limit). Build 140's sources are committed but NOT built
  for the Vita yet (iwcpu.h changed: the whole gen-usa rebuilds, ~30 min on this container's 2 cores). Next:
  make vita (nofn), save build/elfs/iw-140.elf, upload as iw-vita-140.vpk (unique staged name, check the md5),
  then queue Plains rounds: r140a IW_AB=gs0, r140b IW_AB=gsswap, r140c IW_AB=gsalone, r140d IW_AB=dmah
  (queue/r123b.env.txt's pad sequence, secs 360). queue/r138b.hold is stale (build 138): leave it.
- LiveArea (the user's, 2026-10-29 23:40, for all builds from now on): vita/sce_sys from their iw-livearea.vpk
  (icon0.png; livearea/contents template.xml (style ad0, frame1 at y 60), bg0.png, frame1.png), packed by the
  Makefile's VPK_ASSETS. Nothing else taken from it (its param.sfo and eboot are another game's). Its startup.png
  and bg.png were Super Mario Galaxy leftovers (bg.png unused by the template): startup.png (the gate) is made
  here from their own bg0 + frame1 logo, 280x158. bg0.png replaced 23:55 by their edited sky (1254x747, scaled to
  840x500, 256 colours); startup.png remade from it.
- POST EXEC (2270e0, ~2 ms a step, every step) inclusive (host build/host-stk, -DIW_FN_STACK, IW_FNPROF_TASK):
  AllAnimations_ 52%, Char_UpdateFootIK 15% (the IK solver 9%), stage collision 9%; the self time is flat (the
  sine / cosine table lookup 0x127a10 7%, the VU0 math routines 0x136000-0x13d000 2-4% each).

## r131a, r132a/b, build 133 (2026-10-29 night)

- r131a Plains IW_AB=vbdmac: drawn 20.8 with build 131's wait for undelivered DMA ends against 18.3 without.
- r132a Plains IW_AB=dahead (build 132): drawn 22.3 / 20.9 (steps 59.2 / 58.2). Undrawn still mostly "behind the
  clock" (123-205 a period against 32-90 busy): the game's thread is the limit, the draw thread close (waits 14-26%),
  the GS thread too (waits 13-25%). r132b Mountains IW_AB=rbfast with the 1 KB scan: drawn 19.2 / 18.2.
- Build 132's "ee thread, sampled" (Vita, Plains): guest code ~65%, DMA kicks ~10% + their copies 2%, interrupts
  ~5%, system calls ~12%, skinning ~3-4%, the mirror 1.5-5%, the scan 0.2-0.8%. The system calls: ~20000 a second,
  ReferThreadStatus / GetThreadId / ChangeThreadPriority ~5000 each, Suspend / ResumeThread ~2500: all CRI ADXM's
  lock / unlock (0x157c90 / 0x157d18, called through CRI's function pointers: seven system calls a pair).
- Build 133: those two natively (kernel.c hle_adxm_lock / unlock, config/hle.txt asguest; only table.c changed in
  the regen, the calls being indirect). Host: the system calls 20000/s -> ~1000/s, fights loop. IW_AB=adxm. Also a
  startup measure of an LwMutex lock + unlock, a cond signal, an atomic pair and the clock (the kernel's lock is
  taken ~6 times a transfer; interrupts are ~9 us a transfer).
- Build 134: the INTC / DMAC raises without the kernel's lock while a guest thread runs (atomic bits and the
  pending flag, deliver_locked clearing the flag before it looks; the lock only to wake the timer thread when the EE
  is idle): ~2 of the ~6 lock pairs a transfer gone. The ee thread line splits the DMA kicks (interrupts raised, ends
  handed on, queue entries opened).
- Build 135: the draw thread reads a mixed entry's referenced pieces ahead (3 segments on, 256 bytes each;
  IW_MIX_PF / IW_MIX_PF_BYTES, IW_AB=mixpf): each batch's data came from main memory as its first VIF code was read.
- r135a Plains IW_AB=adxm: drawn 21.5 / 20.9 (+3%): the system calls ~20000/s -> ~1200/s in its periods, but most
  of their time had been the guest thread switches the lock / unlock causes (ChangeThreadPriority's reschedule; a
  switch is a host thread handed the baton), which stay. The ee thread line's system calls by number (both kinds of
  period mixed): 29 ~50%, 32 (SleepThread, the switch's latency) ~28%, 30 ~13%.
- r135b Plains IW_AB=dfrac, FRAC2 750: 500 drawn 23.6, 750 22.2 (busy then holds most undrawn steps): 500 stays
  (250 was worse too).
- r135c Plains IW_AB=mixpf: drawn 21.6 / 20.5, the draw thread 33.3 / 36.1 ms a picture: on.
- Build 136: the alarms' clock (a system call) not read while no alarm is set (deliver_locked looked twice an
  interrupt); the lock measures now with the startup lines (they were lost before the log opened).

## r130a-c (build 130) and build 131 (2026-10-29 evening)

- r130a Plains IW_AB=dahead: drawn 18.3 with it against 16.4 without (draw thread 36.8 / 38.3 ms a picture), but the
  ahead blanks were few (0.2-0.6/s) and the game's thread still idled 28%. Its traces (scratchpad stepline.py,
  stepev.py, stepat.py): an undrawn step ~10 ms, 6.4-8.8 of it tasks, then ~1.6-2.1 ms to the next step (the
  blank 0.3-0.6 ms after the last task, the CRI vsync thread 4 ~0.4-0.7 ms, thread 5 ~0.3-0.5, the main thread's
  own ~0.3-0.5 with handlers); and one undrawn step in ~14 slept 13-16 ms more: the catch-up blank came with the
  scratchpad transfers' (ch8 / ch9) DMA end interrupts raised but not delivered, deliver_locked ran the blank's
  handler first, the game did not flip and slept till the next real blank. Build 131: the catch-up blank waits for
  them (IW_AB=vbdmac). Drawn steps also idled 2-4 ms before their blank (the draw thread finishing the last
  transfers; the C events now say which condition held it).
- r130b Mountains IW_AB=rbfast: no lens-flare stall in that run (BG PRE DRAW 1-7 ms/s either way); the reads were
  answered at once when on; but the scan of every transfer cost ~25 ms/s of the game's thread (kicks 96 against 71
  ms/s). Build 131 scans a VIF1 transfer's first 1024 bytes only (IW_RB_SCAN), the GIF channel's whole.
- r130c Plains IW_AB=skinpar: drawn 18.3 / 17.2, the skinning 28.7 against 34.9 ms/s, the helper 49% of the groups.
- Uploading VPKs: device_commit_files took an old copy of a staged path that had been rewritten; use a new staged
  file name for each upload and check the md5 on the device.

## Build 128: the skinning on two cores

- hle_skin's walk (the node matrices, in the guest's order) stays on the game's thread and notes each bone group
  with its matrix; the groups are then taken in turns from a counter by the game's thread and a helper on core 0
  ("skin", priority 150, above the render thread); the call returns when all are done, so nothing the game sees
  changes order. Host IW_SKIN_PAR_CHECK (the groups in order on a copy, compared over the span they wrote): 3250
  calls, five models, 0 words differed. The skinning was ~2.7 ms of a drawn step on Plains (r123b). The tasks line:
  "of them on two cores, n% of the groups by the helper". IW_SKIN_PAR=0, IW_AB=skinpar.
- Build 127 counts the decimation's early / ahead blanks when they are given.
- Queued (held): r128a Plains dahead + traces, r128b Mountains rbfast, r128c Plains skinpar, r128d Plains dfrac.

## Build 126: the game runs ahead of the decimation's clock

- IW_DEC_AHEAD=K (2): a step done before its time gets its blank at once while the game is fewer than K steps ahead
  (before: only when the next step could be drawn at once, IW_DEC_EARLY). The time the game's thread idled waiting
  for the clock (r123b Plains: 2.4 ms an undrawn step, 3.2 a drawn one, 23-26% of the thread) goes to its next
  steps; a step it is ahead for draws as soon as the draw thread is ready. Bound: 60 x 8.9 + D x 18.5 = 1000, D ~25
  if all of that idle was the clock (r126a's trace tells). The pace holds a picture ready before its step's time.
  "flip: ... n/s the game ahead of the clock". IW_AB=dahead.
- Queued (held for the shared Vita): r126a Plains IW_AB=dahead + traces at 150/210/270 s; r126b Mountains
  IW_AB=rbfast with IW_DMA_SLOW_US=8000; r126c Plains IW_AB=dfrac.

## Builds 123-125 (2026-10-29 evening): the heavy stages' stalls were the game's reads back

- r122b (Archipelago) / r123a (Mountains): periods at 43-55 steps/s, "BG PRE DRAW" (1e0da0) 180-340 ms/s in them
  against ~3 normally. Host IW_DMA_SLOW_US / IW_RB_LOG: the game reads GS memory back (0x128b90, a StoreImage): the
  lens flare, 8x8 of the depth buffer (page 1c00, PSMZ32) at the sun's place, from BG PRE DRAW, a few a second; the
  fight's end blur (Battle_FinishBlurEffectUpdate_, 1ddea0), the whole second picture (page 0e00, 512x448). Before
  each, a packet ending in FINISH and a loop on CSR till it comes: till the draw and GS threads had worked through
  everything queued, up to a picture's worth (host Mountains: 1e0da0 800 ms/s, 39 steps/s). What it reads is the GS
  thread's GS memory, which the GPU's drawing never reaches: every read was zeros.
- Build 125 (IW_RB_FAST, on with the GPU back end): hw.c scans each VIF1 / GIF transfer as it is kicked (the VIF
  codes, DIRECT's GIF tags, A+D quadwords; data skipped): a FINISH is signalled then (the GS thread does not again:
  g_finish_early), and BITBLTBUF / TRXPOS / TRXREG / TRXDIR are noted; gs_readback answers zeros at once when the
  pages read hold nothing (no upload owns a block there, every word 0: GsRef_RectEmpty), else waits and reads as
  before. Host Mountains: all reads at once, FINISH at the kick or from dropped transfers, BG PRE DRAW ~2 ms/s.
  "gs csr: FINISH n/s (n/s at the kick)", "waits: n readbacks/s (n of them at once; ...)". IW_AB=rbfast to compare.
- Build 124: a slow read writes only the deferred uploads in the pages it reads (IW_RB_ALL=1 / IW_AB=rbrect: all,
  as before); the reads' times in the waits line ("writing uploads", "reading").
- IW_DMA_SLOW_US=n (now on the Vita too): each kick longer than n us logged (channel, tags, bytes, task, drawn).
- r123a (vsig A/B, Mountains) / r123b (upc A/B, Plains), read right (the A/B mark is in the vu1 line after its
  period's tasks line: scratchpad ab.py): the draw thread 34.3 ms a drawn picture with vsig against 36.8 without,
  drawn 18.1 / 16.9; upc 32.3 against 34.5, drawn 20.8 / 19.4. Both ~6-7%: on.
- Where Plains' drawn pictures go now (r123b): undrawn mostly "behind the clock" (165 against 53 busy): the game's
  thread. A drawn step 30.6 ms (24.9 tasks, 3.2 idle, 2.8 other threads), an undrawn one 11.3 (6.9 tasks, 2.4
  idle, 1.2 other): 30.6 D + 11.3 (60 - D) = 1000 gives D = 16.7, as measured. Each ms off the undrawn step is worth
  ~3 drawn a second, off the drawn one ~1. r125b traces Plains (IW_TRACE_AT 150,210,270) for the undrawn steps'
  2.4 ms of idle (the catch-up blank's way back to the game's main thread), and A/Bs IW_DEC_SHADOW_FRAC 500 / 250
  (IW_AB=dfrac: the next picture begun when the draw thread is a quarter into the last, not half).

## Builds 120-122 (2026-10-29 afternoon)

- r120a froze ~18 s in (the Bandai Namco screen), every thread's log too: the log's ring lock was a bare spin; the log
  thread (priority 190) shares core 0 with the render thread (160), and render preempting it while it held the lock
  then spinning on it stopped both for good (the GS, draw and game threads behind them). Build 121: a short spin,
  then sceKernelDelayThread; and a watchdog ("WATCH:" lines, written straight to the file) when no picture or step
  has come for 4 s. (r121a never ran: the agent's "uncertain command" state.)
- Build 120's startup TLB benchmark (taken out in 121): a read a page apart over 32 MB 337 ns (heap), 352 (user
  block), 328 (physically contiguous block) against 142-173 a line apart: no bigger pages to be had.
- Build 120: "pictures done X ms after their swap" (decimation line): the swap to the display callback.
- The draw thread in r117a's profile (build 117 rebuilt bit for bit: build/elfs/iw-117.elf; the profiler's first
  second and its last 1.5 s, before / after its freeze): unpack_body 21%, vif_body 8%, GsVu1_Call 7%, the uploads'
  match ~12% (GsVu1_Program 4.1, hash_blocks 3.5 (texture uploads), rec_match 2.5, bytes_equal 2.4), the fast-path
  loops ~26% (5108cf4a_78 3.4, 19b3e9d3_160 3.0, d8bfbb85_180 2.5, 6fcc31fd_150 2.4, 9d7b9307_150 2.3, ...).
- Build 122: the uploads' match remembered by micro memory's state (blocks keyed by the upload that wrote them),
  the pieces copied from a pool the caches keep. Host: 98% of matches from the memo, 100% from the pool, none wrong.
  IW_AB=vsig / upc to compare on the Vita.

## Build 119: the game beyond the title demo (host, 2026-10-29)

- A Duel fight's intro (Plains) hung the host at 100%: 0x128b90 sends a packet ending in a FINISH write and loops
  on CSR till it comes; in an undrawn step the decimation dropped the transfer (hw.c g_dec_drop), so FINISH never
  came. Build 119 scans dropped transfers (GIF channel, VIF1 DIRECT) for SIGNAL / FINISH A+D writes and raises them
  ("gs csr: ... (n/s from transfers dropped)": 10-14/s in a fight's first seconds). The title demo never did this.
- IW_PAD_SEQ: a test script that waits for the game's own states instead of timing (screens load at different
  speeds; even two host runs differed). The task list (tasks.c) names each screen and its function changes with the
  screen's state: "# TITLE #" 2da2e0 waits for START (2da1f0 is leaving it for the attract loop), 2da070 the New /
  Load menu (ready once "# HELP UPDATE #" 2c3ff0 is there); "# MC MAIN #" 2b4140 / 2b3a60 / 2b3d50 the memory card's
  three questions; "# FADE #" 27d630 no fade; "#MAIN MENU UPDA" 2c58a0; "# VS MODE #" 2de300 the Duel menu; "VS
  CHARASEL" 2dc8d0 with "CHARASEL" 2b9fd0 (choosing) / 2b9c60 (chosen) and "# CHARASEL #" 2c0ef0 (options);
  "STAGE SELECT" 2d9420; "[FIX]PAUSE" 24f890 the after-fight menu (Battle Again first); "#MISSION SELTOP" 3660c0;
  "#MISSION SEL#" 2fe060 the story map (Goku walks; a mission is picked when *(gp-0x7064)+0x330 is non-zero: its
  first, Kame House at (920, 700), Goku starts at (942, 742) in *(gp-0x7064)+0x1d0); 2fbb30 the mission's settings;
  "[MSNF] MAIN" 2f39d0 the field. Scratchpad seq.sh K (Duel on stage K: 0 World Tournament, 1 Time Chamber (the
  demo's), 2 Archipelago, 3 Mountains, 4 Plains) and seqsm.sh (the story's first mission, flying in a loop).
- IW_MC=mct: a memory card folder of the run's own (empty: New Game asks the same questions as on the PC).
- The story map's mission needs Goku walked onto it (cross does nothing elsewhere): not a bug.
- Without converted movies the host plays OPENING2 on the emulated IPU with the right half garbage (the Vita has
  the mp4s; not seen there).

## The Wi-Fi profiler freezes the game (r115h, r117a)

- psp2prof over Wi-Fi (prof 155 20): the port's threads all stop a second or two into the capture and run again when
  it ends (r117a's timeline: render / draw / game 0% from 2 to 18 s), disc reads of 2.5 and 16.6 s around it, the
  fight's steps 1-2 a second. Runs without it (r115i-k) have no such stall; r108a's "fight's end" stall sat in its
  capture window too. Do not profile with it until that is understood; its numbers come from the first seconds only.
- r117a's env upload timed out (the harness then sent an empty env.txt): no A/B, no traces that run.

## r115h-k (build 115-116), 2026-10-29 morning

- r115h: the pace v2 reset took the delay uncapped (405 ms): the render thread held each swap, the GS thread waited
  for it, the game crawled (drawn steps 3.5-6.3 s). Build 116 holds the picture in vitaGL's display callback instead
  (the render thread goes on), its delay the 4th latest of the last 32 pictures' readiness (+2 ms, at most 120).
- r115h: a disc read of 44 KB took 1549 ms at the fight's end (the 2 s stall where no thread ran: the read was done
  in the EE's thread, which holds the one EE); fights read 19-45 chunks of 220-330 KB a period, 34 ms each, 86 ms/s
  of the game's thread. Build 116: libcdvd's sceCdRead (no wait, an end function) on a thread of its own.
- r115i IW_AB=gqpf: drawn 20.1 off / 19.4 on, the draw thread's waits for the GS thread lower off: off by default
  (build 117). r115j the VU worker by turns (IW_VU_RP=0): worse (17.5-19.1 against 19.5-22.3), the worker 68% of
  core 0. r115k IW_AB=l2pf: no difference (it read 220-660 MB/s in r115i): off by default (build 117).

## Queued for the Vita (builds 109-115, waiting on the device link: queue/*.hold, rename to .req in order)

- r115a: psp2prof 155-175 s (the fight's middle), the pace A/B (v2), timeline windows at 186/194/197 s (the fight's end).
- r115b IW_AB=gqpf (the GS queue's PLDW read-ahead, r108a: half of gs_stage_reserve stalled after it), r115c the VU
  worker by turns with IW_VU_RP=0 (it keeps core 0), r115d the GS queue 128 / 256 KB by turns, r115e IW_AB=l2pf,
  r115f IW_AB=l2dd (the prefetcher's dedup), r115g IW_HV_DIRECT=1 (the arena is cached memory now).
- Since 108: rec_match / nat_match on compact tables; the upload compare skipped for an A B A B piece; the GS
  thread's last four draw states first, with their texture slots; the draw queue kept whole after a big entry; the
  32-bit clock read; the scheduler's loop over the slots in use; disc read stats ("disc reads:").
- r109a (prof cores 0xF) froze the Vita at the game's launch (no route to host), and the link has kept an
  "uncertain command" since: the agent's serve needs a restart on the PC. Profile with the default cores (0x7).

## r108a (build 108): the profile, the pace, the fight's end

- psp2prof over Wi-Fi caught the fight's last 8 s (prof 180 20: the fight runs ~148-188 s after the launch; use
  prof 155 20 0xF for its middle and core 3, the GS thread). Draw thread (77% of core 1): unpack_body 13.9%, the
  native loops ~20%, vif_body 6%, gs_stage_reserve 5.2% (half of it stalled on the GS queue's PLDW read-ahead: the
  samples sit after the pldw), GsVu1_Call 4.3%, GsVu1_Program 3.3%, bytes_equal 2.4%, rec_match 2.4% (its loop
  over gVu1Rec's 24-byte entries, cache misses), gs_stage_gif 2.5%, hash_blocks 2.1% (upload tokens), kick_body 2%.
  Game thread (70% of core 2): gs_dq_shadow 4.9% (the mirror's copy), chain 3.6%, dma_kick 2.9 + dma_to 1.2 +
  mix_tag 1.0 + mix_open 1.0, then guest code spread thin (none above 1.8%). l2pf 13.7% of core 2.
- Undrawn because the draw thread was busy ~150-176 a period against 2-40 behind the clock: the draw thread is the
  limit (and the GS thread behind it: the draw thread waits for it 11-19%).
- The pace (IW_AB=pace): uneven by 0.03-0.30 refreshes a picture against 0.84-0.96 without; v1's delay crept up to
  123-154 ms (v2: follows the latest picture, at most IW_PACE_MAX_MS 120).
- The fight's end: two periods at 40.7 and 28.7 steps/s (the logic slowed), the VU1 time per picture 73-96 ms
  (natives 20-28 us a vertex: waits for the GS queue inside them), the game waiting for draw-queue room 595 ms/s,
  and a 2 s stretch (prof 2-4 s) where no thread of the port ran at all. Build 110 traces it (IW_TRACE_AT 186,194,197:
  Q/q queue waits, M/m the mirror, X/x the GS thread waiting for the render thread, Z resizes, p paced swaps).

## How a fight's picture goes (r73a's timeline, IW_TRACE_AT; tools/prof/timeline.py)

- The game's main thread (0x1425f0) sleeps till each vertical blank (woken by CRI's vsync thread, 0x157fc8) and goes on
  only after its vertical blank handler (0x142800) has flipped, which it does at the first blank where the game's
  DMA queue (0x4ac8c0, its handlers 0x13ba90 / 0x13bc50 kick the next transfer at each one's end) is empty. The flip
  interval is 1 blank in fights too ("flip:" in the perf report): the PS2 aims at 60, and the fight's logic takes one
  step a picture (the few reads of the frame time at gp-0x7610 are not the fight's), so a fight at 15-20 pictures a
  second runs at a quarter to a third of its speed.
- Per picture: the game's thread 16-24 ms (its logic before the first transfer ~10 ms, during which the draw thread
  waits), the draw thread 36-50 ms of work from ~10 ms on, then the wait for the next blank: 3 or 4 blanks a picture.
  ~100 VIF1 transfers a picture, one after another through the game's DMA handler; half by reference.
- The draw thread is the bottleneck. Its memory: a fight's VIF data is ~3.5 MB a picture (2.7 MB of it the skinned
  vertices hle_skin writes, at 0x1e6xxxx-0x1ebxxxx one after another, the packets at 0x7cxxxx).

## What helped (A/B in one run unless said)

- The unpacks reading their data ahead (IW_UNPACK_PLD, 256 bytes; build 83, r83a: a fight drew 16.1 pictures a
  second against 11.9 without, +35%; unpacks 9.4 ms a drawn picture against 17). The startup benchmark (r83a): the
  unpack copy from memory the caches do not have 98 MB/s, read ahead 256 bytes 267 (512: 280); from the L2 451, read
  ahead 744. The draw thread waited for each line in turn; the L2 prefetcher thread does not get far enough ahead.
  Build 84 adds the VIF stream read ahead at each command and the next queue entry's first lines (IW_AB=upld covers
  all three).

- The GS queue 128 KB (r75b: +10% drawn against 512 KB; r75c: 64 KB worse than 128).
- dtail: a transfer's last 16 KB of references copied and its end signalled before the draw thread works them
  (r74a: +4%).
- l2pf: a thread on the game's core, below its threads, reads the VIF data the draw queue points at into the L2
  ahead of the draw thread (r75ab: +11% drawn). On by default (IW_L2PF=0: off).
- The draw thread's own VIF read-ahead off (r75d: +5% with l2pf on).
- The skinning prefetching its inputs and outputs (chain(): 21% of the game thread in r68a, 14% in r75a).

## What did not

- Two draw threads, a picture each (the draw thread is the limit): host IW_VU_POISON=3 (VU data memory and VF poisoned
  at each picture's end): the fast path's vertices never carry the poison, but 59% of the words the other programs'
  XGKICKs send do (12.2 M of 20.8 M): GS setup packets left in VU memory by an earlier picture and kicked again. A
  second VU1 would need those (when written, to both), not just its picture's data. Left.

- The two players' animation update (0x2383a0, "[PLY] POST EXEC" calls it for each, ~1 ms each) on two threads, as
  Grarak's MH3 port runs guest code on a worker: host IW_PLY_CHECK=97 (both orders from one snapshot, compared):
  the two calls share scratch (a matrix block at 0x4ac0c0-0x4ac140, 0x49bf0c-0x49bf28, 0x49c298 the current
  player) and order-dependent counters (0x423c30, 0x424940..., 0x427138: an allocator), 100-125 words differ by
  order in most checks. Not separable without privatising those; at most ~1 ms a step to gain. Left.
- The L2 prefetcher on core 0 (r104a, IW_L2PF_CORE=0, IW_AB=l2pf): drawn 24.3 / 20.1 / 12.1 on
  against 18.1 / 21.3 off, noise; it takes a third of core 0. Off.

- The VU worker with copies (build 84, IW_VU_WORKER=2: r84a): each job carries its own copy of the batch's
  quadwords (a host run poisoned what vl_ stores into VU memory after each batch: nothing read it later; the copy
  check, 250000 batches, all the same as from VU memory), so nothing waits on VU memory. But on core 0 above the
  render thread it slept whenever render had a list (a third of the batches woke it: system calls), and the GS
  thread waited for every block it had not done: a fight drew 7-8 pictures a second with it, 15-16 without. Off
  again; IW_VU_CORE / IW_VU_PRIO / IW_VU_SPIN to try other places (build 85).

- The copier (IW_DMA_COPY=6/7), even with a 1 MB draw queue (r74e): the game runs ahead but the draw thread is slower
  per picture and the game's thread busier (memory bandwidth): drawn 11.6 against 15.3.
- Ending transfers at once (IW_DMA_EARLY): the game rewrites a quarter of the RET-tagged data (its packets) right
  after; garbage data hung a VU program (r73c, and the PC).
- IW_ARENA_CACHED: an 18 MB block of its own leaves no memory for the draw thread's stack (fatal at start).
- The caches for the fast path itself: IW_VU_WARM (r75e2) 5.1 us a batch as it comes, 5.0 again at once.
- -Os for the fast path: bigger code.

## Queued / to look at

- r76a: IW_L2PF_SEQ_KB=32 (read on along the skinned vertices' stream past the last reference), IW_AB=l2seq.
- r78a/b/c: build 78 (one fast-path body for whole and last groups; VIF read-ahead off): warm probe, baseline,
  profile.
- IW_VGL_CACHED=1 (r72c): the GS thread ~10% less busy, no glitch seen in its captures; not the bottleneck.
- The picture skip in heavy fights skips every other picture (r75b: game 19, drawn 10): a policy question.
- Per batch (~3300 a picture) the draw thread spends ~12 us, the fast path's function ~3 of it: VIF commands, the
  unpacks' copies, GsVu1_Call, staging. Program uploads ~300 a picture (rec_match, bytes_equal, the copies).

## Tools

- tools/prof/timeline.py log [--strip MS] [--from MS]: per-picture timeline from IW_TRACE_AT windows.
- tools/prof/iwprof_report.py, scratchpad thrprof.py / pcs.py: per-thread function shares, hot pcs (use the ELF of
  the build that ran).
- The host reaches the attract fight in ~130 s with IW_GPU_NULL=1 (no rendering) and IW_DMA_COPY=2.
- The VU harness: OUT=name REUSE=1 NORUN=1 bash tools/vu/harness.sh; qemu-arm build/vuharness/name
  scratchpad/h31/vudump.bin hfprun 2000 check|vs.
- Regenerating the native loops: VUSPLIT=4 python3 tools/vu/vunative.py SLUS_218.42 gen-usa/vu1_native.c (3 min;
  gen-usa is not in git: gen-usa/bak76 has build 76's).
