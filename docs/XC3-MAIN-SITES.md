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
boundary: it runs exactly once per frame on the main thread. `arm_frame_boundary()` handles it: the frame limiter and the
low-latency modes wait there (boot log: `frame boundary: armed at main+0x148d400`).

The game has a logic thread (this loop) and a drawing thread. In one frame the logic thread passes the boundary, starts the
drawing thread, moves the world (30 times a second, `main+0x143cf50` says if this frame does) and waits in the game's own
limiter. The drawing thread records the picture of the step before.

As built, the drawing thread submits and presents a picture (`main+0xfba990`) at the start of its *next* frame.
`arm_present_at_once()` calls that function as soon as the recording ends (`main+0x143ca88`) and skips the late call.
Films keep the late call: a worker copies each film picture into the memory the GPU reads (`main+0xf93fc0`), and the game
waits for it only in the next frame (`main+0xf94480`). An early submit would show half of the new picture and half of an old one.

## The Field Camera

The game draws a blend of the last two camera steps (`main+0x146ca60`, reached from `main+0x146c850`), so the picture shows a
camera 17 to 50 ms old before it is recorded. `arm_field_camera()` keeps the steps and their blend for the camera's place and
adds the stick's turn in every picture:

1. At the frame boundary the stick's average since the last boundary adds its part of a step (frame time times 30) to the
   waiting turn. The average follows the stick's whole path, so a change of direction inside a frame does not jump.
2. When the drawing thread starts a picture, the blended camera turns about its target by the waiting turn.
3. The next step takes the waiting turn instead of its own reading of the stick, so both always agree and the speed stays
   the game's. The rest of a turn that is too large for one step waits for the next one.

The limit in point 3 matters because of the game's check for camera cuts (`main+0x1467df0`): an eye that moves more than 2
units and turns more than 5 degrees between two steps is a cut, and the game then draws the older step. A full turn at the
farthest zoom of the field save moves the eye by 1.9 units. A step may always take one full turn. A quick mouse turn may take more, as
long as the eye moves 1.6 units and turns 20 degrees at most (`find_largest_turn()`). If the check still finds a cut and the target did
not jump, the picture gets its turn from the older step.

The mouse turns the camera at the same place: its motion since the last frame goes into the waiting turn as it is, without the
thumbstick's curve. `[mouse] stick_scale` sets the counts for a full step turn (10 times its value). With Frame Warp on, and outside the
field camera, the mouse still moves the right stick.

Walls are looked for two steps ahead on a held stick, where the camera is when the step is drawn. Only the distance is
kept from there: the eye then turns back to the step's own angle.

World UI (quest markers) is placed by the logic with its newest step, which is up to 16 degrees behind the drawn camera.
Each marker keeps its world point, and its draws move to where the drawn camera has that point
(`project_into_drawn_picture()`, the game's own projection `main+0x1467810`). A marker held at the screen's edge stays there
until its point is inside again.

Measured on the field save (RTX 4090, 3440x1440 DLAA, no window), from the moment the stick turns the camera to the
finished picture: 76 ms before, 17 ms now. Over stick swings of 0.3 to 1.1 seconds the drawn camera stays within 0.1 degrees
of the stick's path at the game's 240 degrees a second.

Every other line was found by cross-referencing a call site against its effect, then confirmed in play:

| site | how it was verified |
|---|---|
| `entryhook 7101167ec0` (UI draw-list walker) | it draws one layout object and calls itself for each child object (`bl` at `+0x1168078`); recording the object per activation gives each UI draw its object tree, and the ultrawide UI fit moves everything under one top object as one. In a trace of the title screen's options (three layouts: list, panel, button hints) no layout changes its side, and the minimap, objective, button hint and party list sit at the screen edges. A layout object has its drawing layer at `+0x120` (16 bits, read by `+0x1146fb0`, set by `+0x1146fa0`): in runs the display of the field and of fights was on `0x26` to `0x2d`, the main menu and its pages on `0x34` to `0x3e`, title, load and options menus on `0x38` to `0x3e`, the loading screen on `0x59` and the title's button hints on `0x5a`. The ultrawide UI fit moves only layouts below `0x30` to the screen edges |
| `inline 71010793d8`, `7101079554` (scene scale apply) | `+0x10792b0` stores the 3D scene scale at `RTmgr+0xabc/+0xac0` from a fixed branch (1.0 or 0.5, in `s0`) and a computed branch (the dynamic-resolution level's ladder entry, in `s8`/`s9`), the computed branch compares it with the stored one first and rebuilds the 3D set on a change, the fixed branch's compare ignores the value. The scale is against the full table size (3440x1440): 0.5 set before the computed compare and before the fixed store holds the scene at the upscaler's output size (1720x720) for `native` render quality (0.9 gave a 3096x1296 set, above the upscaler's 1720x720 output, which the game draws without its upscaler: a black scene). The other qualities hold the scene at level 0 (1148x480), a third of each side rounded up to a multiple of 4 |
| `entryhook 7101150760` (UI layout position setter) | it writes an object's x,y at `[obj+0x140]+0x10`; UI at a world position reaches it through the thunk `+0x1146e50` from `+0x7bdc40`, `+0x7be890`, `+0x8c1f3c`, `+0x8c2b9c` (enemy labels, name plates) and via `+0x708410` from `+0x64965c`, `+0x6496cc` (quest markers), `+0x96ebe0` (target ring), `+0x96dc18`, `+0x77f994` (talk bubble), `+0x8b1440`, `+0x8c61bc`, `+0x8c61e0`. The ultrawide UI fit records how far the projected point is from the object and moves its draws by the part of the edge shift that point has (none at the centre, all of it at an edge). The canvas place itself has to stay the game's: every draw item whose bounds leave the canvas is skipped (`+0x1150690`, `+0x114f278`, `+0x115b258` and others compare `[item+0x400..0x40c]` with 0 and 1) |
| `inline 7100649634` (s2), `71007be2b4`, `71008c25b4`, `710096dc08`, `710096eb38` (s0), `71002b1b40` ([x20]), `710077f988` (world points on the canvas) | where each kind of world UI has its point's final canvas x: the quest marker, the enemy label, the name plate, `+0x96dc18`'s widget and the target ring after their own clamps (the ring also picks a side for a target behind the camera there, `+0x96eaf0`; before that, `entryhook 710096ef00` replaces the ring's own projection with the shared one for points in front of the camera, or the ring would keep the world point of the UI that was projected before it. For a point behind the camera the ring's own function runs: only that one turns the point around, at `+0x96f084`, and the side is picked from it), everything else at the shared projection `+0x2b1af0` (leaf `+0x1467810`, always given 1920x1080); `+0x77f988` is a talk bubble that takes a fixed place instead. They only record the point: the canvas spans the whole 3D frame, so the game's own clamps and on-screen tests stay right on `0..1920`. With `[xc3] panini`, `71002b1b40` also writes the point back where the bent picture shows it: `x1` is still the camera the leaf used, with its state at `+0x80` and the vertical field of view in degrees at state `+0x1f8` |
| `inline 7100fccf98` (for `[xc3] panini`), `7100fcd99c` (for the jitter) (render view update) | `+0xfccf00` updates one render view (`x19`) from its camera and is called once a frame per view (`+0xfee338`, in the view loop at `+0xfee06c`). `s6` holds the camera state's vertical field of view (`+0x1f8`, degrees), loaded by the instruction before and not yet used, `s4` the width over the height of the view's 3D size. The function builds the view's projection, frustum planes and last-frame matrices from them and keeps the angle at view `+0x5f4`. The engine object at view `+0x8e0` has the index of the current view at `+0x4af8` (stored at `+0xfee254`): 0 is the screen's. In a run at 3440x1440 it had the aspect 2.3889 and 45 degrees in the field. The same function sets the picture's jitter at view `+0xdf0` (last picture's at `+0xe00`). It comes from the game's DLSS object (`+0x1074d20`, at `+0xfcd8e8`) or, without DLSS, from a table in the view (`+0xfcd998`). Both arrive at `+0xfcd99c` in pixels in `s0` and `s1`, where the hook sets them to 0 for upscalers that gather no pictures. The ambient occlusion pass asks the same object at `+0x10a3104` to turn its sample pattern (`gDither`). The hook leaves that alone: it moves nothing, and the pass filters over time itself |
| `entryhook 710002f170` (effects' camera) | fills the camera block in `x1` that the effect library draws one of its passes with (particles, trails, smoke), from the view in `x2`. A view keeps its projection twice: with the picture's jitter at `+0x170` and without it at `+0x1b0`. `w3` picks the second one and also leaves the jitter out of the view-projection. It is 1 for all see-through passes: `+0x2fd90`, `+0x300a8` (both before the post effects and the upscaler, which start at `+0xfef6a0`) and `+0x302b0` (after them). DLSS, FSR and TAAU take the jitter out of everything they are given, so effects drawn without it moved against it by up to 3 pixels from frame to frame at 3440x1440. The hook sets `w3` to 0 for all callers but the last. Measured with DLAA on the particles of a fallen soldier: they followed the jitter by 1.1 (x) and 1.2 (y) pixels per pixel of the game's picture, and by less than 0.2 with the hook (middle value of 14 parts of one recording each) |
| `inline 710114e994` (layout object constructor) | the object in `x19` is new: a mark left by the object that had this memory before is dropped. `[obj+0x3c0]` is the canvas x the object draws at in this frame, which the game moves between the places the setter was given (twice as many frames as places at 60 fps) |
| `main+0x116ea44` (UI blur target creation, not hooked: the runtime matches it as a return address) | `+0x116e960` creates the menus' blur targets from the size at `+0x818`/`+0x81c` (256x256): the object at `+0x3f8` (return `+0x116ea08`) and the one at `+0x10` (return `+0x116ea44`). A frame trace of the title menu shows the `+0x10` target drawn from the whole 3440x1440 window with five filtered taps per texel, the `+0x3f8` target blurred from it with five taps in texture coordinates, and the panel drawn from the `+0x3f8` target. Not yet confirmed in play |
| `inline 710127a7e4` (Frame Warp camera) | after `bl 0x11f8960` every matrix of the ScnObjCam in `x22` is current (view `+0x000` and projection `+0x040`, row-major with the translation in the last column, eye `+0x3d4`); the field camera is the view with the eye the turned camera has, at the screen's aspect, looking at its orbit target (about 4 views a frame share the eye) |
| `entryhook 71002bc0b0`, `inline 71002bc504`, `71002bc518`, `71002bc5d4`, `71002bc608`, `71002ba460` (field camera turn) | the field camera controller's stick turn (one caller, `71002ba044`; main thread, skipped while bit 0 of `+0x2ed` is set): `x0` = controller (yaw `+0x250` and pitch `+0x258` in radians, pitch limits `+0xec`/`+0xf0` in degrees less `+0x260`, input held off while the float at `+0x294` is above 0), `x1` = the step (seconds `+8`, turn steps `+0xc`); the invert options in `w8` before the `fcsel`/`cmp` at `bc504`/`bc518`; the turn per step at full stick curve, in radians, in `s0` at `bc5d4` (yaw: `lerp(+0x100, +0x104, camera speed / 4)`) and `bc608` (pitch: `+0x10c`, `+0x110`). Then `ba2ec`..`ba438` builds eye = target + d (sin yaw cos e, sin e, cos yaw cos e), e = pitch + `+0x260`, target = `+0x5390` raised; at `ba460` (`x19` = controller, after the collision pull at `ba45c`) the eye is at `sp+0x50` and the target at `sp+0x40`; the stick the turn read is at controller `+0x1b0`/`+0x1b4`, its curve in `s8` at `bc5d4` and `s10` at `bc608`. Run on the field save: rates 4.189 rad/s yaw and 2.618 rad/s pitch, the game's stick flipped on both axes against the controller's, and the yaw these rates predict from the controller matched the game's own yaw over 55 turns (`%TEMP%\xc3-run-fw9.log`) |
| `inline 71002ba300` (field camera, wall two steps ahead) | the angles the field camera's eye is built from, loaded and not yet used: `s1` = yaw, `s0` = -(pitch offset + pitch), `x19` = controller. The controller's own angles stay as they are, and the collision pull at `+0x2bed70` runs after it |
| `inline 71002bae60` (field camera, final eye) | the eye at `sp+0x50` and the target at `sp+0x40` are final and `x19` is the controller. Every path of the step reaches it. Near the ground the game moves the eye again after `ba460`, so an eye read at `ba460` is not always the one that is drawn. `+0x14340` then points the camera from the eye at the target, so a target moved here (`[xc3] camera_lower`) turns the view and changes nothing the controller keeps |
| `entryhook 7100fba990`, `inline 710143ca88` (present at once) | `fba990` submits the command set that is *not* the one at `[[main+0x1ae9478]]`, presents its picture and acquires the next; `143ca88` follows the call that ends the recording. The handler points the index at the other set for the call, so the set just recorded is presented |
| `entryhook 71011f8950`, `71011fec50` (ScnObjCam) | the perspective setter and the projection updater both write the 16:9 constant 1.7778; with the hook the log shows the window aspect (e.g. 2.3889 at 3440×1440) and circles stay circles |
| `inline 71010749ac` (upscaler output remake) | `+0x1074950` remakes the upscaler's output only when the 3D size differs from the one it stored; at boot it made an 8x8 stand-in and stored the base size, so a 3D set at the base size (`native` render quality) kept the stand-in and DLSS refused it (`slEvaluateFeature failed`, a black scene). The handler lets the remake run when the stored output size is not the wanted one (`[[x19+8]+0x1914]`). Not yet confirmed in play |

## Sites without a handler

The lifted code has a hook at these addresses, but no code in the repository handles them, so the game keeps its own
behavior there.

| site | what the address is |
|---|---|
| `inline 7100fec414`, `7100fed068`, `7100fed098`, `7100fed180`, `entryhook 7101079770`, `710107a170` | creation and reassignment of the primary scene's render targets |
| `entryhook 7100f71b60` | the tutorial queue, type 8 |
| `entryhook 7100fa36e0` | a busy spin on a guest word |

## The Game's Frame Limiter

`main+0x1443300` holds the game at 60 fps. It waits for the display's image (`main+0xfa9160`, `nvnSyncWait`), then loops until the
elapsed time (virtual `+0x98`) reaches the vsync period (virtual `+0xc8`) times the vsync interval (0 counts as 2) times 0.997. It is the
only place in `main` that uses 0.997. With only this limiter every frame takes 16.62 ms, which is 0.997 / 60 s.

`arm_limiter_sleep()` replaces the function that returns the elapsed time (`main+0x14565d0`). When the limiter calls it,
the thread waits until the frame is due: it sleeps up to 1 ms before that and pauses the processor for the rest. The game
does not poll the clock. Above 60 fps the function reports one second, so the loop ends in its first pass and the wait for the
image stays. The runtime's own limiter holds the rate then. While that one does not wait (loading, Reflex), this function
waits for the frame at the higher rate.

## The Frame Rate above 60 fps

`arm_frame_clock()` in `xc3/src/xc3_boot.cpp` compares the instruction word at every site below before it adds a hook. The hooks
change nothing at 60 fps or less, except the one for baked UI animations. The addresses and their meaning come from reading the binary.
Runs in the field at 60, 72, 90, 144 and 165 fps confirm the clock: 30 world steps and 60 counter ticks a second at every rate, and UI
layouts advance 1.00 s a second (measured at 60 and 165 fps). The effects, fades and cutscene flags are not confirmed by a run.

The world moves 30 times a second at any rate: `main+0x148d400` takes the length of the last frame from `[[main+0x1b0ca20]+0x2f9c]`
and counts down to the next step. The game starts to measure that length after the runtime's limiter has waited, so the frame boundary
writes the length there. At 60 fps the game's own limiter holds the rate, and its value stays.

That length is the time the frame stays on the screen, not the time between two frame starts. Frames start up to some milliseconds early
or late, and a steady camera turn shakes when the game takes that for their length. The driver reports when each picture reached the
screen (`VK_EXT_present_timing`, `gfx/extras/screen_times.cpp`). `nxrt::ScreenClock` learns from it how long a frame is on its way, and
names the refresh the new frame will be shown at. The game takes the measured time between two frame starts without these reports (no
driver support, frame generation, Frame Warp, `present_mode` `mailbox` or `immediate`). Measured in a window at 3440x1440 and 164.9 Hz
over 3,500 field frames: the length matches the time on the screen in 97 % of the frames, 86 % with the measured time.

A VRR screen shows a frame when it is finished, so the measured time is used there too. NVIDIA's driver reports a VRR screen as fixed and
repeats old times for new pictures. `ScreenClock` finds VRR by the reported times: on a fixed refresh at least 48 of 64 pictures come
whole refreshes after the one before.

The rest of the game takes 1/60 s a frame, or counts frames:

| site | what the hook does above 60 fps |
|---|---|
| `inline 7100010d08` | object step: `s0`, `s1` and `[x19+0x214]` = the frame's length when it is under 1/60 s |
| `inline 7101149634`, `71011496a8` | UI layouts: the frame's length in `s1`; `s0` = its inverse, or the length times the UI speed `[x19+0xb0]`. The UI manager stores them once per world step, and every layout adds the stored length in every draw |
| `inline 71004d1aa4`, `71004d1ac0`, `71004d1b40`, `71004d1b84` | effects: `s0` = the mean frame length of the last world step, or 30 times that. This row and the last two change nothing while that mean is 1/60 s or more |
| `inline 710104aba4`, `710104ac3c`, `710104de74` (`w8`), `7100febdc8` (`w9`) | releases that wait for a number of draws: the counter moves 60 times a second |
| `entryhook 7100063380` | deletes objects that waited for a number of draws. It runs 60 times a second: at 240 fps the logic thread freed a model's data while the drawing thread still read it |
| `inline 7100010684`, `7100010874` (`w8`) | launcher shutdown (`main+0x10640`), which waits 3 and 2 frames: the counter moves 60 times a second |
| `inline 7101157c30`, `71011513f8`, `7101151420` | UI motion between world steps: `s0` = frames in a world step (2.0 at 60 fps) |
| `entryhook 7101157e60` | baked UI animations (menu parts, the ability wheel, damage numbers): the function looks up the entry of the whole step in time, 30 a second. The hook runs it for this step and the next. It blends each part's own place (`+0x40`) and color (`+0xa0`), then applies the parent's into `+0x00` and `+0x80`, as `main+0x11583e4` does. The parts are at `[[x0+0x5a8]+0x30]`, `0xd0` bytes each, and each one's time is the float at `+4` of its track at `[x0+0x5c0]`. A part that hides, shows or jumps half a screen between two steps keeps the game's own look |
| `inline 7100ffa9dc`, `7100ffaa38`, `7100ffaa98`, `7100ffaaf4` | fades: `s0`, the share of a fade in one draw, times the frame length over 1/60 s |

Cutscenes and films run at `[xc3] cutscene_fps`. Any of these marks one:

- Bit 2 of `[launcher object+0x1fc]`, in `w8` at `main+0x10d08`: a fixed step. `main+0xff70` sets it, from `main+0x40a954`, while an event
  or a title menu is up. The offset, bit and callers match the Switch 1 game's.
- The event id at `[[main+0x1b286d8]+0x1e0]`: `main+0x3876a0` stores it when a story event starts and `main+0x387700` clears it at the end.
- `media::is_movie_playing()` for films.

## Distant Characters

The world moves 30 times a second, and every character near the camera gets a new pose each time. The game saves work on the others: each
has a level at `+0x12c` of its distance component, from 0 (near) to 3 (far). Once a step, `main+0xc931a0` decides whether a character's
animation runs, with values from `/param/devxml/LOD.bin` (`x20+0xab8` is its start):

| site | in the game's file | what the hook does |
|---|---|---|
| `inline 7100c932f0` | `+0xb44` = 2: level 2 gets a cheap animation with few real poses | `w10` = no level |
| `inline 7100c93390` | `+0xb38` = 1, `+0xb3c` = 2: steps without a pose after each pose at level 2 and 3 | `w9` = 0 |

Without the hooks, a character at level 3 gets 10 poses a second. The game still skips characters outside the view (`+0x132`).

## Shading Values of Models

A weapon that appears out of fire changes its shading values, not its pose. The logic writes such values once a step. They wait in one of
three slots, and every written value sets a mark in its slot. `main+0x1032f40` prepares a model (`x19`) for each picture and copies the
marked values of the due slot into a fourth slot, which the model is drawn with.

There are seven tables of such slots, at `+0x1e0` to `+0x218` of the model's data (`[model+0x30]`). The game blends the first one, the
material colors, with the slot of the next step (`main+0x103f360`). The share is at `[[model+0x78]+0x70]`, the same as for the bones. The
other six are copied as they are, so their values change 30 times a second at any frame rate. The hooks blend those too:

| site | what the hook does |
|---|---|
| `inline 710101e7a8`, `7101030c5c`, `71010318c8`, `71010415c8`, `71010417b4` (`x0`), `7101047808`, `7101047c08`, `710104800c`, `7101048060`, `710104c8d4`, `710104ce54` | how visible a whole model is (`+0xa88`), one site for each kind of model: the same blend for its own three slots at `+0xa70`, where an empty slot holds the largest float |
| `inline 7101033070` | before the six copies: remembers which tables have marks in the due slot (`[[main+0x1ae9cc0]]`). The copies clear the marks |
| `inline 71010330a0` | after them: blends each value that is marked in the next slot too, and sets the marks again. They stay cleared after the last picture of a step (`[[main+0x1aee8c0]]`), as in `main+0x103f360` |

## Native Scene Code

`xc3/src/xc3_native_scene.cpp` replaces the functions that took most of the drawing thread's time in the field. Each one writes the
same bytes as the lifted code, or records the same bindings. An instruction word at every address is compared first.

| site | function |
|---|---|
| `entryhook 7101027b40` | writes the rows of grass, plants and small objects. The sine and cosine of the one-byte angle come from a table |
| `entryhook 7101025820`, `71010262c0` | select blocks of instances and single instances: box, distance and fade tests |
| `entryhook 7101056fc0` | selects the grass, plants and small objects of a map: four workers and the drawing thread run the tests, the drawing thread adds the results in the game's order (`xc3/src/xc3_parallel_scene.cpp`, `[xc3] parallel_scene`). The rows come from `xc3/src/xc3_instance_rows.cpp`, see [Rows of Grass and Plants](#rows-of-grass-and-plants) |
| `entryhook 71010f0a80` | sorts the lights into the cells of the view. The game's own function runs on a worker, with its own registers and stack, while the drawing thread goes on |
| `entryhook 7101061160` | sways the plants and writes their matrices, 176 steps a frame. The game's own function runs on a worker, as for the lights. It starts as soon as the grass of a map has a visible plant, when the wind is the one of the last frame and only the first of the eight views is drawn. The plants and a map share that wind, the flag `+0xb180` and the engine's current view |
| `entryhook 7101102ac0` | resets the mark of how much a frame has used of the 100 MiB buffer for swaying plants. After a frame that used 8 MiB or less, each plant binds 24 MiB instead of the whole rest, so its data stays in video memory |
| `entryhook 7100fc2f10` | records the scene. The hook first waits for the lights and plants the workers write and hands the list of the rows to the graphics card |
| `entryhook 71010e58c0` | walks the tree of a map's parts and updates the parts in range and view. A nested walk gets the occluders and blend distances of the outer one; the game leaves two of them unset |
| `entryhook 71010e5b60` | detail level and visibility of map parts. It holds its own copy of the radius change of `[xc3] max_lod` |
| `entryhook 710103ed00` | scale and world box of a model, from its bones or from its own box. When a value is not a number, the lifted code runs |
| `entryhook 71010e3c40` | marks the materials and textures of a map's visible meshes, and what still waits for a texture. The two passes over all materials and meshes run only when a texture is missing |
| `entryhook 7100f9fff0` | the six planes of a turned box. When a side has no length or a value is not a number, the lifted code runs |
| `entryhook 7101104200` | binds the textures of a material. Neighboring slots go out as one binding. When a stage or slot is out of range, the lifted code runs |
| `entryhook 7100fb7fe0` | binds a constant buffer at every stage and slot where the current program reads it |
| `entryhook 7100fb67a0` | copies constants word by word: one copy |
| `entryhook 7100fb75e0`, `7100fb7680`, `7100fb7700`, `7100fb6100` | find a sampler, constant block, block member or option of a program by its name. The game compares the names one by one through an import (about 2,800 comparisons a frame in the field) |
| `entryhook 710103ddb0` | moves a model's vertices with its bones. Models out of view are recorded first and get their bones (`main+0x103bbe0`) and matrices (`main+0x103c120`) later, for the shadow views (`main+0x103d830`). The hook calls the game's `main+0x1035dc0` first, which fills them unless bit 3 of `[model+0xb14]` says it is done |
| `entryhook 7100fddce0` | first draw of an effect at half size. The game fills the effect's 160 bytes of constants after it recorded this draw, in `main+0xfdcbb0`. The hook fills them first, because the GPU may already have started on the frame |
| `midhook 71010f21fc` | the last part of `main+0x10f0c60`: joins the light lists of all 3,840 cells into one (`xc3/src/xc3_native_scene.cpp`). The hook also restores the registers the function saved |
| `midhook 7101017c9c`, `7101017f2c` | draw the instances of a mesh that blends into the ground (`xc3/src/xc3_blended_objects.cpp`). The second site is the same loop for meshes with their own draw order |

## Rows of Grass and Plants

Each visible plant or small object has a row that its draw reads: a turned and scaled matrix of half floats (28 bytes), or a position,
color and normal (20 bytes). The game has six functions that write them, picked by the flags at `+0x22` of a cell:

| flags | single instances (`main+0x101f4e0`) | plants in blocks (`main+0x101f470`) |
|---|---|---|
| `1` | `main+0x1027b40`: matrices | `main+0x102a260`: matrices, plants fade one by one |
| `1` and `4` | `main+0x1027480`: matrices, a draw for each size, pressed down by characters | `main+0x1029620`: the same, plants fade one by one |
| `1` not set | `main+0x1028100`: positions | `main+0x102ac00`: positions and normals, plants fade one by one |

`xc3/src/xc3_instance_rows.cpp` replaces all six while the map is selected on several threads. It keeps the game's layout and lists runs of up
to eight instances instead of rows. One compute dispatch writes the rows from that list in front of the frame's commands
(`third_party/fefw-recomp/runtime/include/nxrt/instance_rows.h`). The rows are the same bytes as the game's.

- Plants in blocks stay in a buffer on the graphics card. A block is uploaded when it is first visible. The game rewrites the flags of a block
  (`+2`) when it makes one (`main+0x1020190`), so a mark in the unused bits 12 to 14 shows which blocks are there already.
- Bit 15 marks blocks whose plants have all faded in. Such a block is listed without a look at its plants, unless it is close to where they fade.
- Long lists of blocks are split at blocks noted in the last frame. Bit 11 of the first block in that memory guards this: a new map clears it,
  and then the notes are not used.
- The rows share no memory page with other data of the game, because a page that the processor writes is copied over the card's.
- Worker threads write the same rows when the card cannot: `[xc3] gpu_instance_rows`.

With `[xc3] grass_density` above 1, each plant of the grass gets that many rows one after another: its own, unchanged, and copies of it.

- Grass is a group of blocks with byte 1 = 3 (a jittered grid) and byte 5 = 0 (tiles of 5 m). Byte 0 is the number of plants on each side of
  a tile. The other groups are flowers, single tufts and flat decoration, and get no copies.
- Copies stand on a spiral around the plant, at most 0.6 times the distance between two plants away from it, on the slope of the plant's normal
  (`+16`, stored as -x, y, -z). Their places, turns and sizes come from the plant's address, so they stay the same in every frame.
- Each copy has its own distance from the camera at which it has shrunk to nothing. A block uses the smallest of five row counts that loses no
  visible copy, and each row count has its own spans.
- The game counts the rows of a draw in 16 bits and never checks the end of its buffer (32 MiB a frame). A cell that would not fit gets fewer
  copies. The plants of the game are always all there.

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
