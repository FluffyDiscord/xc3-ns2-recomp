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
| `entryhook 7101167ec0` (UI draw-list walker) | it draws one layout object and calls itself for each child object (`bl` at `+0x1168078`); recording the object per activation gives each UI draw its object tree, and the ultrawide UI fit then moves each group (a prompt's icon and label, a list's rows) as one: the title's corner texts, the options list and its highlight and the loader text land together in screenshots |
| `inline 71010793d8`, `7101079554` (scene scale apply) | `+0x10792b0` stores the 3D scene scale at `RTmgr+0xabc/+0xac0` from a fixed branch (1.0 or 0.5, in `s0`) and a computed branch (the dynamic-resolution level's ladder entry, in `s8`/`s9`), the computed branch compares it with the stored one first and rebuilds the 3D set on a change, the fixed branch's compare ignores the value. The scale is against the full table size (3440x1440): 0.5 set before the computed compare and before the fixed store holds the scene at the upscaler's output size (1720x720) for `native` render quality (0.9 gave a 3096x1296 set, above the upscaler's 1720x720 output, which the game draws without its upscaler: a black scene). Not yet confirmed in play |
| `entryhook 7101150760` (UI layout position setter) | it writes an object's x,y at `[obj+0x140]+0x10`; the marker projections reach it through the thunk `+0x1146e50` from `+0x7bdc40`, `+0x7be890`, `+0x8c1f3c`, `+0x8c2b9c` (enemy labels, name plates) and from `+0x648dd0` via `+0x708410` (quest markers). Recording those objects keeps the ultrawide UI fit from moving them to the screen edges |
| `main+0x116ea44` (UI blur target creation, not hooked: the runtime matches it as a return address) | `+0x116e960` creates the menus' blur targets from the size at `+0x818`/`+0x81c` (256x256): the object at `+0x3f8` (return `+0x116ea08`) and the one at `+0x10` (return `+0x116ea44`). A frame trace of the title menu shows the `+0x10` target drawn from the whole 3440x1440 window with five filtered taps per texel, the `+0x3f8` target blurred from it with five taps in texture coordinates, and the panel drawn from the `+0x3f8` target. Not yet confirmed in play |
| `inline 710127a7e4` (Frame Warp camera) | after `bl 0x11f8960` every matrix of the ScnObjCam in `x22` is current (view `+0x000` and projection `+0x040`, row-major with the translation in the last column, eye `+0x3d4`); the field camera is the view whose eye is one of the last 32 eyes `inline 71002ba460` saw (the newest of equal ones: a still camera repeats its eye), at the screen's aspect, looking at that update's orbit target (about 4 views a frame share the eye). Run on the field save: about 60 such views a second, all facing the target, drawn 20 to 45 ms after their update; the orbit target lands at the screen's centre (within 0.001 of it) (`%TEMP%\xc3-run-fw7.log`, `fw11.log`, `fw16.log`) |
| `entryhook 71002bc0b0`, `inline 71002bc504`, `71002bc518`, `71002bc5d4`, `71002bc608`, `71002ba460` (Frame Warp turn) | the field camera controller's stick turn (one caller, `71002ba044`; main thread, skipped while bit 0 of `+0x2ed` is set): `x0` = controller (yaw `+0x250` and pitch `+0x258` in radians, pitch limits `+0xec`/`+0xf0` in degrees less `+0x260`, input held off while the float at `+0x294` is above 0), `x1` = the step (seconds `+8`, turn steps `+0xc`); the invert options in `w8` before the `fcsel`/`cmp` at `bc504`/`bc518`; the turn per step at full stick curve, in radians, in `s0` at `bc5d4` (yaw: `lerp(+0x100, +0x104, camera speed / 4)`) and `bc608` (pitch: `+0x10c`, `+0x110`). Then `ba2ec`..`ba438` builds eye = target + d (sin yaw cos e, sin e, cos yaw cos e), e = pitch + `+0x260`, target = `+0x5390` raised; at `ba460` (`x19` = controller, after the collision pull at `ba45c`) the eye is at `sp+0x50` and the target at `sp+0x40`; the stick the turn read is at controller `+0x1b0`/`+0x1b4`. Run on the field save: rates 4.189 rad/s yaw and 2.618 rad/s pitch, the game's stick flipped on both axes against the controller's, and the yaw these rates predict from the controller matched the game's own yaw over 55 turns (`%TEMP%\xc3-run-fw9.log`) |
| `entryhook 71011f8950`, `71011fec50` (ScnObjCam) | the perspective setter and the projection updater both write the 16:9 constant 1.7778; with the hook the log shows the window aspect (e.g. 2.3889 at 3440×1440) and circles stay circles |
| `inline 7100fec414`, `inline 7100fed068`, `7100fed098`, `7100fed180`, `entryhook 7101079770`, `710107a170` | pinning the primary scene size: the render targets stay at the wanted size instead of the game's own re-derivation |
| `inline 71010749ac` (upscaler output remake) | `+0x1074950` remakes the upscaler's output only when the 3D size differs from the one it stored; at boot it made an 8x8 stand-in and stored the base size, so a 3D set at the base size (`native` render quality) kept the stand-in and DLSS refused it (`slEvaluateFeature failed`, a black scene). The handler lets the remake run when the stored output size is not the wanted one (`[[x19+8]+0x1914]`). Not yet confirmed in play |
| `entryhook 7100f71b60` (tutorial queue type 8) | the queue entry read `+0x100` before type 2 was initialised; guarded, the tutorial prompt no longer faults at boot |
| `entryhook 7100fa36e0` (game spinlock) | a busy spin on a guest word replaced with a yielding host exchange; the frame times stop showing the spin as stolen CPU |

## Graphics options (PR 151)

The "Graphics options" and "Draw, enemy and grass distance" blocks port jmars125/xc3-recomp pull request 151, whose
patches target the Switch 1 2.2.1 `main` (build id `82D187FE...`). Version Tracking matched few renderer functions
between the builds, so each site was found again by two independent anchors: strings (`gTBlurMask`, `dofpam`,
`screen_effects`, shader uniform names such as `gOfs1` and `gShwTexSize`), distinctive constants (the 0x2960-byte
PopBudgetManager, the 0x35c0-byte contact tracker, 70 enemies, 25.0 / 100.0 character shadow distances) and the same
call graph and field layout, with struct offsets re-read from this binary. Every patch word was disassembled with
capstone and checked against this `main`. The handlers are `arm_graphics_options` and `arm_distances` in
`xc3/src/xc3_boot.cpp`.

These sites are checked against the binary and in the boot log, not yet in play.

## What is *not* here

Any site that is XC1 DE's or XC2's. This file is for the XC3 3.0.0 binary that `xc3/recomp/xc3/config.py` names; the
old XC1 DE sites that used to sit in the tree were archived from a different binary and must not be mixed in (their
`main+0x…` arithmetic lands on unrelated code).

## Adding a site

1. Find the function with the FDE/`symat` method above, or from a call site you already have.
2. Decide the kind: `entryhook` for a function entry, `inline` for one instruction inside a function (all registers are
   in `c`), `midhook` when you want the original to continue from that instruction.
3. Add one ASCII line, re-lift `main`, and check the boot log for the handler's line (each armed hook logs once).
