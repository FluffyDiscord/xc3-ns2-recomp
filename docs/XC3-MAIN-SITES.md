# XC3 3.0.0 `main` hook sites: how they were found and what each one is for

`xc3/sites/sites-main.txt` lists the hook sites for Xenoblade Chronicles 3 (Switch 2 Edition) 3.0.0's `main`. They were
found for the binary `xc3/recomp/xc3/config.py` targets (main build id
`D93B70BCB9347C11C815F29B6F18BDA0C4ACBEF1`), and they are the addresses `xc3/src/xc3_boot.cpp` arms for the frame
boundary, the unlocked frame rate, the scene-size pinning and the ultrawide camera.

This file is the method, so the sites can be re-found if the binary ever changes.

## Finding `main` and its frame loop

`symat.py` (and `git`-style symbol tables in general) cannot name `main` here: the module has no symbol for `nnMain`,
and the 27 sized `FUNC` symbols in the lift are all leaf helpers. `main` was found from the exception-handling tables
instead: the FDE entries give sized function ranges, and `nnMain` is the outermost range whose code calls
`__nx_startup`. From there the call chain is

```
nnMain
 └─ main+0x13260
     └─ main+0x1481500
         └─ main+0x148d400   <- the per-frame loop body
```

`main+0x148d400` is the condition function of the frame loop (`while (f_710148d400())`). It is the natural frame
boundary: it runs exactly once per frame on the main thread and is cheap enough to hook (the frame counter, the fps
pacing and the play mode's frame update all hang off it). It is an `entryhook`, so the lifted code calls the runtime
before the body runs.

Every other line was found by cross-referencing a call site against its effect, then confirmed in play:

| site | how it was verified |
|---|---|
| `inline 7100010d08` (frame-step update) | the guest clock's real delta replaces the clamped `v0` (which is `interval × vsync period`, so at 120 Hz the game would run 2× fast); with the hook a walk covers the same world distance per second at 60 and 120 Hz, and cutscenes stay on their fixed step |
| `entryhook 71011f8950`, `71011fec50` (ScnObjCam) | the perspective setter and the projection updater both write the 16:9 constant 1.7778; with the hook the log shows the window aspect (e.g. 2.3889 at 3440×1440) and circles stay circles |
| `inline 7100fec414`, `inline 7100fed068`, `7100fed098`, `7100fed180`, `entryhook 7101079770`, `710107a170`, `inline 71010749ac` | pinning the primary scene size: the render targets stay at the wanted size instead of the game's own re-derivation, and the reconstruction output is allocated at the size it is drawn at |
| `entryhook 7100f71b60` (tutorial queue type 8) | the queue entry read `+0x100` before type 2 was initialised; guarded, the tutorial prompt no longer faults at boot |
| `entryhook 7100fa36e0` (game spinlock) | a busy spin on a guest word replaced with a yielding host exchange; the frame times stop showing the spin as stolen CPU |

## What is *not* here

Any site that is XC1 DE's or XC2's. This file is for the XC3 3.0.0 binary that `xc3/recomp/xc3/config.py` names; the
old XC1 DE sites that used to sit in the tree were archived from a different binary and must not be mixed in (their
`main+0x…` arithmetic lands on unrelated code).

## Adding a site

1. Find the function with the FDE/`symat` method above, or from a call site you already have.
2. Decide the kind: `entryhook` for a function entry, `inline` for one instruction inside a function (all registers are
   in `c`), `midhook` when you want the original to continue from that instruction.
3. Add one ASCII line, re-lift `main`, and check the boot log for the handler's line (each armed hook logs once).
