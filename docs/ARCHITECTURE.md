# Architecture

How a retail Switch 2 build of *Xenoblade Chronicles 3* (v3.0.0) becomes a native Windows program.

```
ExeFS (NSO modules) --nxrecomp lift--> C++ --Zig--> lifted libraries --+
                                                                        +--> xc3_boot.exe
runtime (fefw-recomp: kernel, services, NVN/NVN2 -> Vulkan) = xc3_rt.dll --+
        |
        +- NVN calls --> command replay --> Vulkan        shaders: SASS --> SPIR-V (offline harness)
```

## The lift

The game's NSO modules (`main`, `sdk`, `subsdk0..3`, `rtld`) are translated to C++ ahead of time by
[nxrecomp](https://github.com/drakolordx7/nxrecomp) (ARM64 to C++). The lifter profile is
`xc3/recomp/xc3/config.py`: module list, build ids and load bases for program `040074F013262001`. The patches
this project applies to the lifter (Switch 2 instruction families, the game profile) are in `tools/lifter/patches/`.
Hook sites are listed in `xc3/sites/`.

The lifted C++ is compiled and linked with the bundled Zig into `xc3_boot.exe`, a small stub that imports
`xc3_rt.dll`. Game-specific boot glue is `xc3/src/xc3_boot.cpp`; the Opus and audio hooks are
`opus301.cpp` and `audio301.cpp` (the `301` in these names is a historical suffix).

## The runtime

`third_party/fefw-recomp` is a vendored fork of the `fefw-recomp` Switch runtime (see its
[MODIFICATIONS.md](../third_party/fefw-recomp/MODIFICATIONS.md) and [UPSTREAM.md](../third_party/fefw-recomp/UPSTREAM.md)).
It provides what the console would:

- **kernel**: SVCs, memory (the Switch 2 address space), threads, handles.
- **services**: filesystem (RomFS, saves), display, input, audio, add-on content (`aoc`), time.
- **NVN / NVN2**: the game's graphics API is replayed, not re-implemented. The guest's command stream is recorded
  and executed against Vulkan.

The game module is `third_party/fefw-recomp/runtime/games/xc3ns2`. The game mounts its add-on content as `aoc`
index 9 (and the DLC as 1 to 4), so the runtime serves them from `[aoc] dir`.

## Render Threads

```mermaid
flowchart LR
    G[game threads] -->|command lists| T["nvn-render<br/>translates state, resources, barriers, descriptor sets; presents"]
    T -->|command stream| R["nvn-record<br/>records and submits"]
```

`nvn-render` calls Vulkan's `vkCmd*` functions as usual. `src/gfx/command_recorder.cpp` stands behind volk's pointers and
copies each call for the open command buffers into a 2 MiB ring. `nvn-record` runs them in order and hands the
submissions to the queue. All other command buffers go straight to the driver.

`nvn-render` waits for `nvn-record` (`recorder::drain()`) before DLSS or FSR 3 record into the command buffer, before
sparse binds, before the present and at shutdown. `[nvn] render_threads = false` runs everything on `nvn-render`.

The game's threads leave out the core of processor 0. When at least seven equal cores remain, each of these threads uses
one hardware thread per core, `nvn-render` prefers the core that no console core prefers, and `nvn-record` prefers the
core of processor 0 (`[sched] render_place`). Without this, Windows puts busy threads on both hardware threads of one core
while other cores are free.

### Starting the GPU Early

The game, the replay and the GPU work on one frame at the same time:

- `[nvn] replay_ahead` splits a command list that the game is still recording into parts. `nvn-render` replays each part
  as soon as the game hands it over.
- `[nvn] send_ahead` submits a part before the game's own submit. A worker first copies the memory the game changed.
- Each submission starts with a full barrier, so a later part sees everything an earlier one wrote.

> [!WARNING]
> A part that starts early reads the game's memory as it was at the handover. The game must not change that memory
> afterwards. XC3 fills some bones, object data and effect constants late, so hooks fill them first.

In the main scene the GPU is faster than the replay and waits for it. Smaller parts don't help. Only a faster replay or
less GPU work after the scene shortens the frame.

### Measuring a Frame

Record a trace with `[prof] trace` and `[prof] gpu_passes`:

- Set a frame limit. Without one, frames queue up and the time to the finished picture says nothing.
- `send.ahead` marks when a part is queued for `nvn-record`. The GPU gets it later.
- The trace times every call from the game into the runtime, which adds up to 1 ms to a frame of XC3.
- Synchronization validation ignores what shaders read and write unless `syncval_shader_accesses_heuristic` is on. It
  reports false hazards, so compare two builds.

## Textures

The game's textures are ASTC, which desktop GPUs do not support. The runtime transcodes them to BC7 (astc-encoder and bc7enc_rdo, fetched by `fetch_third_party.ps1`).

## Shaders

Shaders are translated offline from NVN2 SASS to SPIR-V by Ryujinx's translator plus this project's own front end for
the newer instruction set, then checked with `spirv-val`. The setup extracts every shader from the game's own files
(`tools/shader/cache/extract_xc3.py`, about 23k shader programs, about 89% of them found in the game files) and translates them into
`<install>/shader_cache/spirv`. The few that exist in no file are collected by a short headless run and translated the
same way. The game never waits for a translation at run time; only the driver's pipeline compile happens on first use.

## Upscaling

The built-in TAAU is the default. AMD FSR 3 is loaded from `upscalers\fsr3`, and DLSS goes through NVIDIA Streamline
(`[dlss] upscaler`). `[upscale] render_quality` sets the internal resolution.

## Setup

`tools/setup/xc3_setup.py` ties the above together for a player: extract from the `.nup`, lift, link, shaders,
prefill. The Tauri launcher in `launcher/` drives it and starts the game.

## Repository layout

| path | what |
|---|---|
| `xc3/` | the game-specific half: boot glue, lifter profile, hook tables |
| `third_party/fefw-recomp/` | the runtime fork (GPL-3.0), including the shader harness and texture tools |
| `launcher/` | the Tauri launcher (`xc3-launcher.exe`) |
| `tools/setup/` | first-run setup, environment checks, pinned dependencies |
| `tools/build/` | lift, link, packaging scripts |
| `tools/run/` | start the game from a profile, collect missing shaders |
| `tools/analysis/` | `.nup` extraction |
| `tools/shader/` | shader extraction, cache building, sampler patch |
| `tools/lifter/` | patches for the lifter |
| `config/` | `nxrt.ini` template, key table, run profiles |
| `docs/` | this documentation |
