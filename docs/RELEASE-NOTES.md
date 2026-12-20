# Release notes

## 0.0.4

- **DLSS** (#58, #63, #62): in Performance mode the game uses model K once it also gets a native-size input, because NVIDIA's default model M draws rows of black lines there. A model forced in the NVIDIA app (Latest, M or L) overrides it and brings the lines back: see [TROUBLESHOOTING.md](TROUBLESHOOTING.md). When Streamline warns that the video-memory budget is exceeded (4K on an 8 GB card), DLSS now stays on instead of falling back to the built-in upscaler for the rest of the session. Frame generation has one depth and motion slot per frame in flight.
- **Fixed render size** (#31, #55): `lock_render_size` works on game version 3.0.0, and a locked dynamic-resolution rung stays inside the top rung's 16:9 size. At 4K Performance the 960x540 rung still switches between DLSS and the built-in upscaler when the game drops that far.
- **Cutscenes** (#59): when the hardware movie decoder hands over to the CPU, the packets since the last key frame are replayed instead of leaving a broken picture.
- **Button prompts** (#40): the icons follow the confirm button, the pad buttons are named, the atlases are patched again when the game reloads them, and `auto` follows the connected pad instead of always picking Xbox.
- **Pipelines**: the shipped list grows from 2,298 to 20,192 keys and is built ahead at start-up, so fewer effects stutter the first time they appear. **Run Set up again** after updating: that is the step that adds the new keys to your own list (yours is kept, the missing ones are appended). The first start after that takes longer while they are built.
- **The preload pack is kept** (#60): the launcher no longer deletes the shader preload pack the game wrote at every start.
- **Flat-interpolated values** (#49): they come from the last vertex of the primitive, as on the console. Reported as wireframe-like lines on AMD, not confirmed fixed: if you still see them, tell us with `[nvn] provoking_vertex` set to `first` and `last`.
- **Mods** (#57, #64): [MODS.md](MODS.md) explains how to install mods and re-translations, and the mod application id defaults to Xenoblade 3's title id.
- **Experimental, off by default: `[xc3] engine_scale = 1`** (#44, #50, #58): the game builds its 3D targets at the size `[upscale] render_quality` asks for instead of the runtime scaling them afterwards. On the RX 9070 XT of #44 it removed the stair-step lines and shimmer on rock at native 1080p, and at 4K Performance it keeps the upscaler's input at a constant 1920x1080. It needs game version 3.0.0 and a 3D size of at most 1920x1080: 4K Quality or Balanced and 1440p native keep the runtime scaling. Add it to `nxrt.ini` under `[xc3]` (`engine_scale = 1`), and tell us how it looks.

Update note: your saves, settings and the extracted game stay.

## 0.0.3

- **More of the game's shaders are found at Set up.** The shader extractor reads the game's groups through exact tables, Firehawk archives and zstd records: 28,797 blocks instead of 20,428 (18,111 programs), and the two auto-exposure shaders now translate. Fewer parts of a scene are missing and fewer pipelines are built while you play. **Run Set up again** after updating.
- **Missing shaders are translated while you play** (`[nvn] live_translate`): a draw whose shader was not in the cache no longer waits for the next launch.
- **Particles and cutscenes** (#26, #44, #17): a SPIR-V switch fall-through in the particle simulation shaders is worked around, stream-out is more stable, and the pipeline keys and large GPU allocations behind the cutscene stutter are fixed.
- **No more frozen picture when DLSS cannot take the render size** (#47). When the game's dynamic resolution goes below the smallest size DLSS accepts, the frame is drawn by the built-in upscaler instead of staying stale.
- **Button prompts** (#48): `[prompts] style = playstation` or `xbox` (F1 > Controller) now changes the icons in the game, live. `auto` and `switch` leave them alone. The confirm/cancel swap of #40 is not part of this.
- **Frame generation**: the HUD-less colour capture is on by default (#25), there is a Frame Generation selector in F1 > Graphics, and the depth polarity and exposure flags now reach FSR and DLSS.
- **Controls**: the 3D navigation picker is opened by holding ZL+R3 and its chords are remappable in F1, so the camera reset no longer opens it (#10).
- **AMD**: unaligned vertex streams are realigned, the destination-alpha blend of RGBX targets and the multiple-render-target clear match the console.
- **Frame rate** (#2, #28): draws whose pipeline is not ready are skipped only on recent or main targets (`[nvn] pipe_skip`), the translation wait lock is gone when `live_translate` is off, and the texture and sampler pool snapshots keep four pools instead of one (about 6 % less render-thread time in the busy scenes of our tests).
- **Set up**: the language written in `nxrt.ini` is kept (#1), the output of a failing step reaches `setup.log` (#21), and a missing DLC pack says whether it is optional and where its files go (#43).
- **Mods** (#1): the Xenoblade 3 Unburger re-translation boots without hand-editing its IPS, because the recompiler now lifts `adr x30, #8; b helper` as a call.
## 0.0.2

- **Red particles and explosion effects are back** (#4, #11). The particle systems stream their state out of a geometry shader;
  that stage is now captured, and its unwritten output components are zeroed as the console does (Vulkan leaves them
  undefined, which launched the particles off screen).
- **Frame rate** (#2, #11): the asynchronous-replay defaults (`mirror_capture`, `snapshot_instances`, `present_ahead`, all
  `auto`) now also apply on game version 3.0.0, so the game thread no longer waits on the GPU where the card has the video
  memory for it. Settings you made in `nxrt.ini` still win.
- **GPU pipelines are prepared during setup**: the setup pairs the game's vertex, fragment and geometry shaders and builds the
  pipeline cache ahead, which reduces the stutter the first time an effect appears. The shipped pipeline list is merged into
  the one your install already recorded, and the shader blocks the game dumped while you played are translated on the next
  Set up.
- **Menus at 1440p output** keep their size (#3).
- **Native HDR** on game version 3.0.0 (scene highlights above paper white, HUD held at paper white), and the device loss when
  opening the X menu with native HDR is fixed.
- **Mods**: code-cave patches may use the padding after an NSO segment.
- Updating from 0.0.1: see the release page. Your saves, settings and the extracted game stay.

## 0.0.1 – first public release (release candidate)

- One input: your own *Xenoblade Chronicles 3 – Nintendo Switch 2 Edition* `.nup` (v3.0.0). The
  launcher extracts the ExeFS and the add-on contents, recompiles the game for this PC, translates the
  game's shaders and starts it. Nothing derived from the game ships in this package.
- 60 fps target, window or fullscreen, TAAU / AMD FSR 3 / NVIDIA DLSS upscaling (`F1` settings overlay, `F10` FPS
  counter). The launcher downloads the AMD FSR 3 (and NVIDIA DLSS) packages from Settings > Upscaler.
- Keyboard + mouse and gamepad. F1 > Controls > "Confirm button" swaps A and B on the pad.
- The 3D pass follows `Render quality` in `F1`. It starts at `Native` (the game's own dynamic resolution); on a laptop-class
  NVIDIA card pick **Quality** (the 3D pass renders at 1280x720 and holds 60 fps).
- AMD graphics cards: a pass that reads its own colour target takes a snapshot copy instead of reading it in place
  (`[nvn] feedback_loop_hw`, automatic: off on AMD, on elsewhere), because the in-place read made shadows on walls
  unstable in the opening on an RX 9070 XT.
- The game log counts the shaders the cache lacked in the run ("N missing so far this run").
- Game pipelines are built as the game meets them, so the first fights and new effects can stutter for a moment. A
  list of the pipelines of the opening and first fights ships with the package and is built ahead at start-up; the
  game records the new ones it meets and builds them ahead on the next launch.
- Known issues: see [../TODO-XC3.md](../TODO-XC3.md) and [COMPATIBILITY.md](COMPATIBILITY.md). A few shaders exist
  in no game file; they are collected during setup and, if any is still missing, while you play (the cache is
  completed in the background on the next launch).
