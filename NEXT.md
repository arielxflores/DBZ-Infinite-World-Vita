# Where the Vita port stands (performance), and what to test next

Updated 2026-10-28, build 70 (builds 68-70 not yet run on the Vita).

## Measured on the Vita (builds 63-67)

- Title screen: build 63 ran at 21 pictures/s, with choppy music. Build 65 runs at 40 drawn / 48 game pictures/s and
  the music is whole (upload tokens: 72 MB/s of repeated pictures no longer copied). It is now GPU-bound: one
  ~16-24 ms list, of which target 070 (the layers) is 10-23 ms, at 960x583. Baked sprite boxes cut the layers'
  GPU time by ~20% (r66b). Half precision saves ~5% (r65c).
- The New Game / Load Game menu ran at 17.5 pictures/s before the upload tokens (r69z, a pre-65 build: 3 MB of
  uploads a picture); not measured since.
- Fights (attract demo): ~15 game / ~13-14 drawn pictures/s in every build so far. The game's logic takes one step
  per picture, so the fight itself runs slowly, not just choppily. The draw thread (VIF + VU1 + GS staging, core 1)
  needs ~42 ms of work per drawn picture. In by-reference mode (IW_DMA_COPY=2, the default) the game waits for each
  VIF1 transfer: s_libdma_sync_timeout spins on D1_CHCR STR before every Dma_StartSend (~2000-3000 transfers/s).
- The draw thread in a fight (r66a, which ran build 65's binary: profile it with iw-vita-65.elf), share of its core:
  the fast path's vertex loops (vh_*) 24.5%, memcpy 13% (VitaSDK's memcpy is sceClibMemcpy, in SceLibKernel; mostly
  the unpacks' V4-32 copies into VU memory, ~34 MB/s), waiting for the game (ring_next) 11.6%, vif 10.9% (a third of
  it in the read-ahead loops: IW_AB=vifpf tells), gs_stage_reserve 6.6%, GsVu1_Call 5.2%, rec_match + bytes_equal
  4%, hash_blocks 1.9%, hv_tag_ok 1.8%, gpu_arena_direct 1.7% (a barrier per batch: gone in build 70).
- The GS thread (core 3) is ~54% busy in a fight: ~37 ms a drawn picture. The profiles sampled cores 0-2 only
  (profile core 3 too: prof ... 0xf), but its "where" samples (r67a) say: homogeneous blocks 20% (GsGpu_HV: the
  vertices transposed into the arena, ~1.9 MB a picture written to vitaGL's VGL_MEM_RAM, which is uncached
  USER_RW_UNCACHE memory: ~130 MB/s), draw states 12%, GIF 10%, textures 3%, uploads 2%, waiting ~50%. A cached
  arena would need a cache write-back the user side does not have (no sceKernelDcache* in user mode;
  sceKernelSyncVMDomain only for JIT blocks), so: fewer, aligned, whole-line stores into it instead (hv_from_soa
  writes 16 + 16 + 4 bytes a vertex, unaligned), if the profile confirms it.
- IW_HV_DIRECT=1 (the draw thread writing vertices into GPU memory) was slower (r64h/l: 12 and 10 against 13-15).
- Copy mode (1) made the game thread copy 3.5 MB per picture at ~200 MB/s: the game ran at 17.5/s and its thread was
  75% busy. The fight's VIF1 data is ~85% inline (CNT) and ~15% REF, so the hybrid mode (4/5) is not worth having.
- GS queue prefetch A/B (r67a): no clear difference.

## Tools

- tools/prof/iwprof_report.py: the sample's pc is the instruction to run next; build 70's script no longer takes 4 or
  8 off it (that put a function's first samples into the one before it: render_thread, plat_audio_open ... on the
  draw thread). Use the ELF of the build that ran: the capture's iw.elf data size says which (65: 0xaa57b4).
- The VU harness (tools/vu/harness.sh, qemu-arm) links again; "hfprun N check" compares four at a time with one at
  a time (vertex by vertex: the last group's lanes past a batch's end are left as they come), "hfprun N vs" the fast
  paths with the compiled programs (33 of 450 differ by a rounding of x / y / z in both builds 69 and 70).
- Regenerating the native loops: VUSPLIT=4 python3 tools/vu/vunative.py SLUS_218.42 gen-usa/vu1_native.c (3-4 min;
  gen-usa is not in git, the generators are).

## Build 70's changes to the fast path (r66a: the one at a time tail was 60% of vh_19b3e9d3_160's samples, the four
## at a time loop 20%)

- A batch's last vertices (fewer than four, 388 of 494 batches in the harness's dump) go through the four at a time
  loop once more, their VU memory stores masked (soa_st4s_n), the lanes past them read from what lies beyond and
  written only into the vertex block's last group. IW_AB=tail: one at a time every other period (VUSOA_TAIL=0 when
  generating: not at all).
- The tag check inline on the integer side (hv_tag_okm), not through a call with the vector on the stack.
- The one at a time path's stores from the NEON registers (hv_puts).

## To test when the Vita is free (queue files in iw-results/queue, r68*.hold)

1. IW_DMA_COPY=7: alternates mode 2 and mode 6 (the copier thread on core 0) each perf period. fightstats.py groups
   the periods. Expect the game's pictures/s to rise with the copier (and the picture skip to keep the game's
   pace). With a profile of all four cores. On the PC (2 cores, so no faster) the copier took the game's waits for
   the draw thread from ~390 ms/s to ~4 ms/s once its big references (all DIRECT pictures, 46-270 KB) went into its
   pool; the game's thread then waits for the frames ahead instead, which the picture skip now sees. The EE's idle
   time is its threads asleep till the vertical blank ("ee idle:"): the game's frame loop checks at each blank
   whether its drawing is done.
2. Shader cache (build 68): the first run writes ux0:data/iw/shaders/*.bin; the second must look the same and start
   without "made in 500 ms" stalls.
3. IW_DMA_COPY=6 with IW_VU_WORKER=2 (the VU worker on and off by turns, now that the game no longer waits for
   the draw thread), and IW_DQ_AHEAD=1 with 6.
4. IW_AB=vifpf; IW_AB=tokens; IW_AB=tail (the fast path's last vertices four at a time or one at a time).
5. The "ee idle:" line (build 70): what the game's thread waits for when it is idle (the thread, its wait, the guest
   address that called, and what woke it). The fight's EE is idle ~79% while only ~5% of it is waiting for the
   draw thread's transfers.

## Ideas not done

- Per-target render scale for 2D-only targets: the title's layers at 1x would be ~2.3x cheaper on the GPU.
- Zero-copy unpacks: vh_* reading their input from the VIF data instead of VU memory (needs vunative.py changes).
- psp2prof stack snapshots (stack=BYTES in the request), if the Wi-Fi build supports them: callers of SceLibKernel time.
