# Known issues and roadmap

State: the game boots, plays the opening (cutscenes, movies, subtitles) and runs at a 60 fps target (Quality render mode on a
laptop-class NVIDIA GPU). This is a milestone, not a finished port. Only the first part of the game has been exercised so far.

## Known issues

- **Missing shaders.** About 89% of the game's shaders are extracted from its files. The rest exist in no file: the game builds
  them at run time. They are collected during setup and while you play (`NXRT_NVN_DUMP_MISSING`) and translated on the next
  launch, so a new area can render with gaps (`nvnProgramSetShaders: no translated shader ... program not linked` in the log)
  until the next launch.
- **Stutter on first sight.** Each pipeline the game needs for the first time (a new effect, the first fight) is built while
  it waits: 0.3 s to 1 s each. A 10-minute run of the opening and first fight met 142 new ones on a fresh key list and 23 on
  the second run. The package ships a list of the pipelines seen so far (`config/pipeline_keys.seed`, copied to
  `pipeline_keys.bin` at setup) and the runtime adds the ones it records. Playing further areas still stutters until they are
  recorded; building such pipelines off the render thread would fix it for good.
- **Save pictures not checked.** The slot pictures (a small CPU-readable render target copied back after the pass) work in the
  XC1 port; they have not been tried in this game yet: the test run had not reached a save.
- **Render quality.** The default is Native; pick Quality (the 3D pass locked at 1280x720, upscaled) on a GPU-bound laptop,
  which stays near 52 fps in crowd scenes at the game's native dynamic resolution. Native and the other modes are in the `F1` overlay. Heavier
  scenes than the opening have not been measured.
- **Texture and cinematic effect errors.** Some textures and cinematic effects may still be wrong. They have not been
  catalogued.
- **Hardware coverage.** Testing is limited to one NVIDIA laptop GPU; per-vendor GPU and driver results are not recorded yet.
- **Frame generation** options exist in the runtime but have not been validated for this game.
- **Stencil samplers on NVIDIA** (`VUID-vkCmdDrawIndexed-format-07753`) rely on `tools/shader/patch_ds_samplers.py`
  being run on the player's own cache; see `tools/shader/PATCHES.md`.

## Roadmap

- Play through more of the game (field, battles, menus, saves) and fix what shows up, with a log and screenshot for each.
- Shrink the set of shaders that exist in no file, or make their collection part of normal play.
- Record results per GPU vendor and driver.
- Handle the hook sites that have no code yet (frame boundary, frame step, scene targets, tutorial queue, spinlock); see
  "Sites without a handler" in `docs/XC3-MAIN-SITES.md`. The `main`-relative hooks behind `XC3_ARM_XC3_MAIN_SITES` in
  `xc3_boot.cpp` belong to other game builds.
- Finish renaming internal identifiers that still carry a `301` suffix (`opus301.cpp`, `audio301.cpp`,
  `XC3_301_*` switches) in one mechanical pass, so the launcher, scripts and `launch.env` stay consistent.
- Host the pinned nxrecomp tarball referenced by `tools/setup/deps.lock.json` under this project's own releases
  (it currently points at the upstream project's release) and re-check its sha256.

## Debug aids

- `XC3_FS_TRACE=1` with `NXRT_LOG_LEVEL=info` logs every `nn::fs` path and mount; read `work/logs/play-*.log`.
- `[gfx] validation = 1` and `[gfx] log_fps = 1` in `nxrt.ini`; see [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md).
- `NXRT_NVN_DUMP_XFB=<folder>` writes the stream-out (transform feedback) vertex shaders the runtime builds, for `spirv-val`.
