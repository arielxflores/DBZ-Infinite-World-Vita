# Dragon Ball Z: Infinite World on the PS Vita: how the port works

There is no source decompilation of Infinite World. The Rage-lab repository is a Ghidra project of the PAL
executable (SLES_553.47): about 10,000 functions, half of them hand-named. The port therefore:

1. **Recompiles the executable to C** (`tools/iwrecomp`): each of the game's ~14,400 functions (Ghidra's map,
   gaps filled, plus entry points into function middles) becomes one C function. Registers live in C locals
   inside a function and are stored back at calls and returns, so the compiler can keep them in ARM
   registers. Calls are C calls, switch tables are C switches. About 5 ARM instructions per PS2 instruction.
2. **Replaces the PS2 around it** (`runtime/`):
   - EE kernel: threads (one host thread each, one runs at a time as on the single EE core), semaphores,
     interrupt handlers (VBLANK at 50 Hz, DMA ends), alarms;
   - hardware: DMA controller, timers, interrupt controller, VIF / GIF, GS registers;
   - IOP (high level): SIF RPC servers for the CD (on the disc image), files, memory card (a folder),
     pad, CRI's ADX audio channel (accepted, silent for now), module loading;
   - GS: for now the Tenkaichi 3 port's software reference renderer (`runtime/gsref`), shown on the Vita
     screen. A GPU renderer comes next.

## On the Vita

- Title ID `DBIW00001`, data folder `ux0:data/iw/`:
  - `disc.iso`: your disc image (put there once with `iwdisc.sh`)
  - `log.txt`: the log (every run appends; a run starts with `new run`)
  - `mc0/`: memory card 1
- Quit: hold START + SELECT + L.

## Test round

    bash iwdisc.sh /mnt/c/path/to/InfiniteWorld.iso     (once)
    bash iwtest.sh <build number> [seconds]

`iwtest.sh` expects the VPK as `OneDrive/Documents/iw-results/iw-vita-<N>.vpk` and leaves
`iw-results/test-<N>.zip` (log + captures) to attach in the chat.
