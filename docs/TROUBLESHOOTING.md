# Troubleshooting

Symptom first. Each section says what to look at and what it usually means.

## Read the log first

Every launch writes `work\logs\play-<time>.log`; setup writes `<install>\setup\setup.log`. The first twenty lines of
the play log are the ones that matter:

```
runtime: nxrt starting (ABI ...)
gfx: features: geometry 1 float64 1 ... hostMemImport 1 pushDesc 1 uboRobustness 0
gfx: swapchain 2560x1440, 4 images, format 64, color space 1000104008 (hdr10), present mode fifo
```

- `gfx: features:` is what the driver says it can do. A `0` where you expect a `1` is a real clue; `hostMemImport`
  missing means the runtime cannot import the guest's memory, and nothing will work.
- `gfx: swapchain` shows the actual resolution, colour space and present mode.
- If the log stops before `swapchain`, the failure is in device creation, not in the game.
- `runtime: host symbols:` says whether `xc3_rt.map` beside the DLL was read; with it, frames in a report read
  `xc3_rt.dll+0x1a2b (function)` instead of bare offsets.

Two switches turn the log into a diagnostic (`nxrt.ini`):

```ini
[gfx] validation = 1     ; Vulkan validation layer VUIDs: the first thing to try
[gfx] log_fps = 1        ; one line per second: frame times and GPU time of the present pass
```

## The window is black

1. **Is the GPU doing anything?** With `log_fps = 1`, a present pass time of 0.02 ms or more means the GPU executes
   and the picture is wrong (go to step 3). Zero or no line means it is not executing (step 2).
2. **Was the device lost early?** Search the log for `device lost`, `VK_ERROR_DEVICE_LOST`, `vkQueueSubmit2`. A device
   lost at startup makes every later command a no-op: the game keeps running, audio works, and every pixel is black.
   Try, in order:

   ```ini
   [nvn] gpl = 0            ; VK_EXT_graphics_pipeline_library, the newest and least tested path
   [nvn] async_submit = 0   ; one submission in flight instead of several
   [gfx] present_mode = fifo
   ```

   Then run with `validation = 1` and keep the first twenty VUIDs.
3. **The GPU runs, but the image is empty.** `[nvn] fb_debug = 1` explains why a sampler binding is or is not
   treated as a self-sampled attachment. The log also warns when a binding gets a dummy view because the sampled
   format does not match the shader.
4. **Black title screen on a fresh install**: the shader cache is probably incomplete. Check
   `<install>\shader_cache\spirv` is populated and that the prefill step of setup finished.

## The driver crashes, or the window closes

The event log will show `nvlddmkm` or `amdgpu` errors. A TDR is not a timeout here; raising `TdrDelay` does not
help.

- `[nvn] gpl = 0` first, then `[nvn] async_submit = 0`.
- Run with `[gfx] validation = 1` and send the first VUIDs with your GPU and driver version.

## The frame rate is wrong

- **Not your display's rate.** `[xc3] fps` in `nxrt.ini` and `[display] fps_limit` in `controls.ini` set the cap, and
  the lower one wins. Cutscenes run at `[xc3] cutscene_fps` (60). If the log asks you to run Set up again, the game stays
  at 60 until you do. F10 shows the counter.
- **Low everywhere.** Lower `[upscale] render_quality` or the window size. `[gfx] log_fps = 1` shows frame time;
  `[nvn] replay_stats = 60` shows whether the cost is CPU (replay) or GPU.
- **"Preparing shaders" before the game.** Normal at the first start and after a new graphics driver; it takes from one to several
  minutes, depending on your processor. You can close the window: the next start goes on from there. If it comes back at every
  start, check that the game can write `pipeline_cache.bin` in its folder, and send the log.
- **Stutters.** Look for `hitch:` lines. Slow frames while loading a new area are texture uploads and shader pipeline
  compiles.

## Graphics look wrong

- **Flat colour or missing geometry**: a shader that did not translate. Search the log for `no translated shader`.
  Blocks the game asked for and the cache lacked are collected (`work\missing-*`) and translated by
  `tools\run\fill-cache.ps1`; restarting the game then picks them up.
- **Missing or wrong textures**: the ASTC-to-BC7 transcoder runs in the runtime; a broken transcode shows as flat or
  black textures. The encoders come from `fetch_third_party.ps1` in a source build.
- **Black or garbled surfaces on NVIDIA**: stencil-plane samplers; see `tools/shader/PATCHES.md` and
  `tools/shader/patch_ds_samplers.py`.
- **Rows of black lines or flickering with DLSS** (#58). Check the NVIDIA app first: *Graphics -> Global settings (or this game's profile) -> DLSS Override - Model presets*. A forced model ("Latest", M or L) takes priority over the one the game asks for, and models M and L draw black lines; the same thing was found on the sibling XC2 project (its issue #74, RTX 5080 at 4K) and went away once the override was cleared. Set it to "Use the game's setting" for `xc3_boot.exe` (a per-application profile works when the global override must stay on). If the lines remain, send the play log: the `dlss: DLSS: mode ...` lines show the mode and the model (`model preset K` is what the game asks for when a native-size input was seen), and `outside every mode's range` lines show a render size DLSS did not take.
- **DLSS drops back to the built-in upscaler** (#63). `Exceeded VRAM budget` from Streamline means the card's video memory is full (4K on 6-8 GB cards); lower `[upscale] render_quality` or the output size. The log line `nvn.pool: vram: used / total` shows how close it is.
- **A black 3D scene, or lighting that looks wrong, since this update**: the game now builds its 3D picture at the chosen size itself. Put `engine_scale = 0` under `[xc3]` in `nxrt.ini` to go back to the old way, and tell us your card, output size and render quality.
- **FSR 3 option does nothing**: `amd_fidelityfx_loader_vk.dll` and `amd_fidelityfx_upscaler_vk.dll` must be in
  `upscalers\fsr3` beside the exe. The launcher can download them.

## No audio

The runtime decodes Opus in software and plays it on the host's audio device. Check the log for `audio:` lines naming
the output device, and the game's own volume settings.

## The game will not start

| what you see | what it means |
|---|---|
| `MapViewOfFileEx error 487` | the previous instance has not released its memory yet; wait about 25 s after it exits |
| it starts and exits immediately | read the log; a missing RomFS or add-on path is the usual cause |
| stops at the add-on mount (`aoc9:/`) | the add-on content is missing; `<install>\game\dlc\010074f013263009\romfs` and `<install>\game\dlc\indices.txt` must exist |
| `permission denied` when linking | the game is running; it is single-instance |
| `0xC0000135` at start | a DLL is missing beside the exe: `xc3_rt.dll` and the five FFmpeg DLLs |
| `VK_ERROR_INCOMPATIBLE_DRIVER` right after start | the GPU driver is older than Vulkan 1.3; update it |

## Setup stops at the prefill step

`the headless prefill named no block` means the short headless run never got as far as drawing. It is the first thing
that touches Vulkan, so a driver problem shows here. The reason is in `<install>\setup\prefill.log`.

- **`VK_ERROR_INCOMPATIBLE_DRIVER` or `Vulkan 1.3 is required`**: install the newest driver for the card.
- **`no Vulkan loader found`**: `vulkan-1.dll` is not on the machine; no driver is installed for the adapter in use
  (a VM or remote desktop session does this too).
- **`no usable Vulkan 1.3 GPU`**: Vulkan starts, but every GPU it lists falls short; the line names what each lacks.

## Setup stops earlier

| step | usual cause |
|---|---|
| ingest | the file is not the game's `.nup`, is truncated (`nup_extract.py --verify`), or has no add-on package |
| lift / link | out of disk space (about 60 GB needed), or a previous run of the game still holds files |
| shaders | the harness or `spirv-val` is missing from the package; unpack it again |

## When you report a problem

Open an issue with the play log and `setup.log`, your GPU and driver, and which build you ran. If you can, say whether
it also happens with `[dlss] upscaler = taau` and in a 1280x720 window: that separates renderer problems from
upscaler problems.
