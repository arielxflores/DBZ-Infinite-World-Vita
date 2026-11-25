## Build 212 (draft)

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
