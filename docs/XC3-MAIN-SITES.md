# XC3 3.0.0 `main` hook sites: how they were found and what each one is for

`xc3/sites/sites-main.txt` lists the hook sites for Xenoblade Chronicles 3 (Switch 2 Edition) 3.0.0's `main`. They were
found for the binary `xc3/recomp/xc3/config.py` targets (main build id
`D93B70BCB9347C11C815F29B6F18BDA0C4ACBEF1`). `xc3/src/xc3_boot.cpp` handles them, except those in "Sites without a
handler".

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
boundary: it runs exactly once per frame on the main thread. No code handles this site: the frame limiter waits in the
present call (boot log: `limiter in the present call (no frame update to hook)`).

Every other line was found by cross-referencing a call site against its effect, then confirmed in play:

| site | how it was verified |
|---|---|
| `entryhook 7101167ec0` (UI draw-list walker) | it draws one layout object and calls itself for each child object (`bl` at `+0x1168078`); recording the object per activation gives each UI draw its object tree, and the ultrawide UI fit then moves each group (a prompt's icon and label, a list's rows) as one: the title's corner texts, the options list and its highlight and the loader text land together in screenshots |
| `inline 71010793d8`, `7101079554` (scene scale apply) | `+0x10792b0` stores the 3D scene scale at `RTmgr+0xabc/+0xac0` from a fixed branch (1.0 or 0.5, in `s0`) and a computed branch (the dynamic-resolution level's ladder entry, in `s8`/`s9`), the computed branch compares it with the stored one first and rebuilds the 3D set on a change, the fixed branch's compare ignores the value. The scale is against the full table size (3440x1440): 0.5 set before the computed compare and before the fixed store holds the scene at the upscaler's output size (1720x720) for `native` render quality (0.9 gave a 3096x1296 set, above the upscaler's 1720x720 output, which the game draws without its upscaler: a black scene). Not yet confirmed in play |
| `entryhook 7101150760` (UI layout position setter) | it writes an object's x,y at `[obj+0x140]+0x10`; UI at a world position reaches it through the thunk `+0x1146e50` from `+0x7bdc40`, `+0x7be890`, `+0x8c1f3c`, `+0x8c2b9c` (enemy labels, name plates) and via `+0x708410` from `+0x64965c`, `+0x6496cc` (quest markers), `+0x96ebe0` (target ring), `+0x96dc18`, `+0x77f994` (talk bubble), `+0x8b1440`, `+0x8c61bc`, `+0x8c61e0`. The ultrawide UI fit records how far the projected point is from the object and moves its draws by the part of the edge shift that point has (none at the centre, all of it at an edge). The canvas place itself has to stay the game's: every draw item whose bounds leave the canvas is skipped (`+0x1150690`, `+0x114f278`, `+0x115b258` and others compare `[item+0x400..0x40c]` with 0 and 1) |
| `inline 7100649634` (s2), `71007be2b4`, `71008c25b4`, `710096dc08`, `710096eb38` (s0), `71002b1b40` ([x20]), `710077f988` (world points on the canvas) | where each kind of world UI has its point's final canvas x: the quest marker, the enemy label, the name plate, `+0x96dc18`'s widget and the target ring after their own clamps (the ring also picks a side for a target behind the camera there, `+0x96eaf0`), everything else at the shared projection `+0x2b1af0` (leaf `+0x1467810`, always given 1920x1080); `+0x77f988` is a talk bubble that takes a fixed place instead. They only record the point: the canvas spans the whole 3D frame, so the game's own clamps and on-screen tests stay right on `0..1920` |
| `inline 710114e994` (layout object constructor) | the object in `x19` is new: a mark left by the object that had this memory before is dropped. `[obj+0x3c0]` is the canvas x the object draws at in this frame, which the game moves between the places the setter was given (twice as many frames as places at 60 fps) |
| `main+0x116ea44` (UI blur target creation, not hooked: the runtime matches it as a return address) | `+0x116e960` creates the menus' blur targets from the size at `+0x818`/`+0x81c` (256x256): the object at `+0x3f8` (return `+0x116ea08`) and the one at `+0x10` (return `+0x116ea44`). A frame trace of the title menu shows the `+0x10` target drawn from the whole 3440x1440 window with five filtered taps per texel, the `+0x3f8` target blurred from it with five taps in texture coordinates, and the panel drawn from the `+0x3f8` target. Not yet confirmed in play |
| `inline 710127a7e4` (Frame Warp camera) | after `bl 0x11f8960` every matrix of the ScnObjCam in `x22` is current (view `+0x000` and projection `+0x040`, row-major with the translation in the last column, eye `+0x3d4`); the field camera is the view whose eye is one of the last 32 eyes `inline 71002ba460` saw (the newest of equal ones: a still camera repeats its eye), at the screen's aspect, looking at that update's orbit target (about 4 views a frame share the eye). Run on the field save: about 60 such views a second, all facing the target, drawn 20 to 45 ms after their update; the orbit target lands at the screen's centre (within 0.001 of it) (`%TEMP%\xc3-run-fw7.log`, `fw11.log`, `fw16.log`) |
| `entryhook 71002bc0b0`, `inline 71002bc504`, `71002bc518`, `71002bc5d4`, `71002bc608`, `71002ba460` (Frame Warp turn) | the field camera controller's stick turn (one caller, `71002ba044`; main thread, skipped while bit 0 of `+0x2ed` is set): `x0` = controller (yaw `+0x250` and pitch `+0x258` in radians, pitch limits `+0xec`/`+0xf0` in degrees less `+0x260`, input held off while the float at `+0x294` is above 0), `x1` = the step (seconds `+8`, turn steps `+0xc`); the invert options in `w8` before the `fcsel`/`cmp` at `bc504`/`bc518`; the turn per step at full stick curve, in radians, in `s0` at `bc5d4` (yaw: `lerp(+0x100, +0x104, camera speed / 4)`) and `bc608` (pitch: `+0x10c`, `+0x110`). Then `ba2ec`..`ba438` builds eye = target + d (sin yaw cos e, sin e, cos yaw cos e), e = pitch + `+0x260`, target = `+0x5390` raised; at `ba460` (`x19` = controller, after the collision pull at `ba45c`) the eye is at `sp+0x50` and the target at `sp+0x40`; the stick the turn read is at controller `+0x1b0`/`+0x1b4`. Run on the field save: rates 4.189 rad/s yaw and 2.618 rad/s pitch, the game's stick flipped on both axes against the controller's, and the yaw these rates predict from the controller matched the game's own yaw over 55 turns (`%TEMP%\xc3-run-fw9.log`) |
| `entryhook 71011f8950`, `71011fec50` (ScnObjCam) | the perspective setter and the projection updater both write the 16:9 constant 1.7778; with the hook the log shows the window aspect (e.g. 2.3889 at 3440×1440) and circles stay circles |
| `inline 71010749ac` (upscaler output remake) | `+0x1074950` remakes the upscaler's output only when the 3D size differs from the one it stored; at boot it made an 8x8 stand-in and stored the base size, so a 3D set at the base size (`native` render quality) kept the stand-in and DLSS refused it (`slEvaluateFeature failed`, a black scene). The handler lets the remake run when the stored output size is not the wanted one (`[[x19+8]+0x1914]`). Not yet confirmed in play |

## Sites without a handler

The lifted code has a hook at these addresses, but no code in the repository handles them, so the game keeps its own
behavior there.

| site | what the address is |
|---|---|
| `entryhook 710148d400` | the frame boundary (see above) |
| `inline 7100010d08` | the frame step: `v0` is the vsync interval times the vsync period |
| `inline 7100fec414`, `7100fed068`, `7100fed098`, `7100fed180`, `entryhook 7101079770`, `710107a170` | creation and reassignment of the primary scene's render targets |
| `entryhook 7100f71b60` | the tutorial queue, type 8 |
| `entryhook 7100fa36e0` | a busy spin on a guest word |

## The Game's Frame Limiter

`main+0x1443300` holds the game at 60 fps. It loops until the elapsed time (virtual `+0x98`) reaches
the vsync period (virtual `+0xc8`) times the vsync interval (0 counts as 2) times 0.997, and it is the only place in `main` that uses
0.997. In a run with `[xc3] fps = 120` every frame took 16.62 ms, which is 0.997 / 60 s.

`arm_limiter_sleep()` replaces the function that returns the elapsed time (`main+0x14565d0`). When the limiter calls it,
the thread waits until the frame is due: it sleeps up to 1 ms before that and pauses the processor for the rest. The game
does not poll the clock.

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
