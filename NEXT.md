# Where the Vita port stands (performance), and what to test next

Updated 2026-10-28, build 68 (not yet run on the Vita).

## Measured on the Vita (builds 63-67)

- Title screen: build 63 ran at 21 pictures/s, with choppy music. Build 65 runs at 40 drawn / 48 game pictures/s and
  the music is whole (upload tokens: 72 MB/s of repeated pictures no longer copied). It is now GPU-bound: one
  ~16-24 ms list, of which target 070 (the layers) is 10-23 ms, at 960x583. Baked sprite boxes cut the layers'
  GPU time by ~20% (r66b). Half precision saves ~5% (r65c).
- Fights (attract demo): ~15 game / ~13-14 drawn pictures/s in every build so far. The draw thread
  (VIF + VU1 + GS staging, core 1) needs ~50 ms per drawn picture. In by-reference mode (IW_DMA_COPY=2, the default)
  the game waits for each VIF1 transfer: s_libdma_sync_timeout spins on D1_CHCR STR before every Dma_StartSend
  (~2000-3000 transfers/s). It is idle 70-80% of the time.
- Copy mode (1) made the game thread copy 3.5 MB per picture at ~200 MB/s: the game ran at 17.5/s and its thread was
  75% busy. The r64i A/B was confounded with the draw queue size; that toggle is off by default from build 67.
- The fight's VIF1 data is ~85% inline (CNT) and ~15% REF, so the hybrid mode (4/5) is not worth having. Its
  REF data also changes under references (480-byte per-object blocks).
- memcpy by call site (IW_MEMSTATS=1, tools/prof/memstats.py), fight: unpack_body 34 MB/s, vif's collect buffer
  7.6 MB/s (build 67 unpacks pieces as they come), kicks 1.9 MB/s.
- GS queue prefetch A/B (r67a): no clear difference.

## To test when the Vita is free (queue files in iw-results/queue)

1. Build 68, IW_DMA_COPY=7: alternates mode 2 and mode 6 (the copier thread on core 0) each perf period.
   fightstats.py groups the periods. Expect the game's pictures/s to rise with the copier. Also try IW_DQ_AHEAD=1
   with 6, so the copied data stays closer to the L2.
2. Shader cache (build 68): the first run writes ux0:data/iw/shaders/*.bin; the second must look the same (compare
   the captures) and start faster, without "made in 500 ms" stalls.
3. IW_AB=vifpf and IW_AB=tokens (r67b/d were cancelled).
4. A title GPU profile at IW_GPU_PROF=30 (r67e was cancelled).

## Ideas not done

- Per-target render scale for 2D-only targets: the title's layers at 1x would be ~2.3x cheaper on the GPU.
- Zero-copy unpacks: vh_* reading their input from the VIF data instead of VU memory (needs vunative.py changes).
- psp2prof stack snapshots (stack=BYTES in the request), if the Wi-Fi build supports them: callers of SceLibKernel time.
