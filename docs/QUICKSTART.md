# Quickstart

From your own `.nup` to the title screen. If a step fails, see [Common failures](#common-failures).

## What you need

| you need | why |
|---|---|
| your own `.nup` of *Xenoblade Chronicles 3 - Nintendo Switch 2 Edition* (v3.0.0) | the only game input; nothing is distributed with this project |
| Windows 10/11 x64 | |
| a Vulkan 1.3 GPU with a current driver | the runtime renders through Vulkan |
| about 16 GB of RAM | the runtime's memory limit is 24 GB of virtual address space |
| about 60 GB of free disk | the `.nup` is only read; extraction is about 33 GB, plus the build and caches |

The `.nup` holds the packages the setup uses: the program (`040074F013262001`, whose ExeFS is what is lifted) and the add-on
contents. Add-on 9 (`010074F013263009`, about 27 GB) is the game's data and is required: the game mounts it as `aoc9` and stops at
boot without it. Add-ons 1 to 4 (`010074F013263001` to `4`, about 5 GB) are the DLC packs.

## Using the release package

The release package needs nothing else installed: no MSVC, Python, .NET or Zig.

1. Unzip the package anywhere and run `xc3-launcher.exe`.
2. Choose your `.nup` file.
3. Press **Set up**. The first setup takes a long time (extraction, lift, compile, shader translation). The step
   list and the log keep moving; it is not hung.
4. Press **Play**.

Setup does this, in order:

1. Extracts the ExeFS and the add-on contents from the `.nup` (`tools/analysis/nup_extract.py`).
2. Lifts the ARM64 NSO modules to C++ with nxrecomp and links `xc3_boot.exe` + `xc3_rt.dll` with the bundled Zig.
3. Extracts every shader from the game files (about 20k blocks) and translates them into
   `<install>/shader_cache/spirv`.
4. Runs a short headless prefill that collects the few shaders that exist in no file.

If a step stops, read `<install>/setup/setup.log`.

### Install layout

```
<install>/exefs                      the game's NSO modules
<install>/romfs                      the program's placeholder RomFS (dummy.bin)
<install>/game/romfs                 junction to it
<install>/game/dlc/<16-hex id>/romfs add-on contents (id 010074f013263009 is the game's data)
<install>/game/dlc/indices.txt       add-on index list ("1 2 3 4 9", one per line)
<install>/shader_cache/spirv         translated shaders
<install>/launch.env                 switches the game needs, written by setup
<install>/nxrt.ini                   runtime settings
<install>/mods/<mod>                 mod folders (see MODS.md)
```

Saves go to `save/` next to the launcher. The folder can be moved or renamed; paths inside it are relative.

### Optional: FSR 3

Press the launcher's FSR 3 button to download AMD's `amd_fidelityfx_loader_vk.dll` and
`amd_fidelityfx_upscaler_vk.dll` into `upscalers\fsr3` beside the exe. Then pick FSR 3 in the F1 overlay. DLSS is
selected with `[dlss] upscaler` in `nxrt.ini` and needs NVIDIA's Streamline DLLs (see
[SETTINGS.md](SETTINGS.md)).

## Building from source

Use this if you work on the project. The release package does the same steps with bundled tools.

```powershell
# toolchain on PATH for this session (LLVM, CMake, Ninja, Vulkan SDK, dotnet, Zig, FFmpeg)
$env:XC3_ENV = "$PWD\tools\setup\xc3-env.ps1"
. $env:XC3_ENV

# one-shot: doctor, sources, runtime, extract, lift, link
python tools\setup\xc3_setup.py --repo $PWD --install D:\xc3-install --nup D:\dump\xc3.nup
```

This path does not translate shaders. For the shader cache, and for the manual step-by-step flow, see
[BUILD.md](BUILD.md).

## Controls

| action | keyboard / mouse | gamepad |
|---|---|---|
| A (confirm) | left mouse, `E`, `Enter` | A |
| B (back) | `Space`, `Esc` | B |
| Plus | `Tab` | Plus |
| Move | `WASD` / arrow keys | left stick |
| Camera | `IJKL` | right stick |
| Settings overlay | `F1` | |
| FPS counter | `F10` | |

Bindings are in `controls.ini` and can be changed from the F1 overlay.

## Common failures

| symptom | cause |
|---|---|
| setup stops at ingest, "the exefs could not be unpacked" | the file is not the game's `.nup`, or it is truncated; `python tools\analysis\nup_extract.py --nup <file> --verify` checks every extent |
| setup stops at ingest, add-on content missing | the `.nup` has no `010074F013263009` package; the game cannot boot without it |
| setup stops at prefill | usually a GPU driver older than Vulkan 1.3; see [TROUBLESHOOTING.md](TROUBLESHOOTING.md) |
| the window opens and closes | read `work\logs\play-<time>.log`; a missing add-on path is the usual cause |
| `MapViewOfFileEx error 487` | the previous instance has not released its memory yet; wait about 25 s |

## Where to go next

- [BUILD.md](BUILD.md): the step-by-step build and the shader cache
- [COMPATIBILITY.md](COMPATIBILITY.md): what works and known issues
- [TROUBLESHOOTING.md](TROUBLESHOOTING.md): the game runs but looks or behaves wrong
- [ENVIRONMENT.md](ENVIRONMENT.md): the toolchain in detail
