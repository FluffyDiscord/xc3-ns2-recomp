# Environment and toolchain

Everything needed to lift, compile and run the game from source on Windows. Players using the release package need
none of this: the package bundles Python, Zig and the shader tools.

Run `pwsh -NoProfile -File tools\setup\check-env.ps1` first. It reports what is missing and can fill in the Python
packages the lifter needs. `tools\setup\doctor.ps1` checks versions against `tools/setup/deps.lock.json`.

## 1. Host toolchain

Put these on `PATH`, or dot-source `tools\setup\xc3-env.ps1` (set `XC3_ENV` to its path; the build scripts
dot-source whatever `XC3_ENV` points at). The script has fixed install locations; edit it for your machine.

| tool | used for |
|---|---|
| CMake 3.28+ and Ninja | the runtime build |
| LLVM / `clang-cl` 18+ | compiling the runtime (`llvm-objdump`, `llvm-cxxfilt` come along) |
| MSVC 14.4x + Windows SDK | headers and libraries `clang-cl` links against |
| Zig (`XC3_ZIG`) | compiling and linking the lifted code into `xc3_boot.exe` |
| Vulkan SDK 1.4+ | `glslc`, `spirv-as`, `spirv-dis`, `spirv-val`, validation layers |
| .NET SDK 10 | the shader harness (Ryujinx's translator) |
| Python 3.12 | the lifter, setup and analysis tools (`XC3_PYTHON` names the interpreter) |
| FFmpeg shared GPL build (`NXRT_FFMPEG_DIR`) | the film decoders: `avcodec-63`, `avformat-63`, `avutil-61`, `swresample-7`, `swscale-10` |
| vcpkg `libvpx`, `libvorbis` (`x64-windows-static`) | linked into the runtime; set `VCPKG_ROOT` |
| PowerShell 7 (`pwsh`) | the build scripts use `ForEach-Object -Parallel` |
| Git | |

## 2. Python packages

| package | needed by |
|---|---|
| `lz4` | the lifter: NSO LZ4 segments |
| `capstone` 5.0.9 exactly | the lifter: jump-table disassembly |
| `zstandard` | `tools/analysis/nup_extract.py`, for compressed packages in a `.nup` |

`ModuleNotFoundError: No module named 'lz4'` or `'capstone'` means the environment is incomplete;
`check-env.ps1` can install them from a local copy.

## 3. Build and run

| what | command |
|---|---|
| lift | `tools\build\build.ps1 -Exefs <exefs> -Run:$false -LiftOnly -Modules 'main,sdk,subsdk0,subsdk1,subsdk2,subsdk3,rtld' -LiftDir <lift> -ObjDir <obj> -LibDir <lib>` |
| link | `tools\build\build-release.ps1 -LiftDir <lift>`: `xc3_rt.dll` and the stub `xc3_boot.exe` |
| play | `tools\run\play.ps1 -Profile xc3` |
| package | `tools\build\make-package.ps1 -Out <dir>`, checked with `verify-package.ps1` |

Details and the shader steps are in [BUILD.md](BUILD.md).

## 4. Data layout (read-only, never committed)

| path | what |
|---|---|
| `xc3\game\xc3\040074F013262001\exefs\` | the ExeFS: `main`, `sdk`, `subsdk0..3`, `rtld`, `main.npdm` |
| `<your romfs>\` | the program's placeholder RomFS (`dummy.bin`), `[fs] romfs` / `NXRT_FS_ROMFS` |
| `<dlc root>\010074f013263009\romfs\` + `<dlc root>\indices.txt` | the add-on contents (add-on 9, about 27 GB, is the game's data and required; 1 to 4 are DLC), `[aoc] dir` / `NXRT_AOC_DIR` |
| `<cache>\spirv\<hash>.spv` | the translated shaders, `[nvn] shader_cache` |
| `<install>\save\` | save data (`[fs] save_dir`) |
| `work\` | scratch: dumps, logs, missing-shader blocks (git-ignored) |

## 5. Tools

| task | tool |
|---|---|
| environment check | `tools\setup\check-env.ps1`, `tools\setup\doctor.ps1` |
| first-run setup (all steps) | `tools\setup\xc3_setup.py` |
| `.nup` list / verify / unpack | `tools\analysis\nup_extract.py --list / --verify / --tid <id> --part <part> --out <dir>` |
| shader extraction and translation | `tools\shader\cache\extract_xc3.py`, `build_cache.py` |
| collect missing shaders | `tools\run\prefill.ps1`, `tools\run\fill-cache.ps1` |
| stencil sampler fix | `tools\shader\patch_ds_samplers.py` |
| lifter patches | `tools\lifter\apply-patches.ps1` |
| GPU timing | `tools\perf\capture-prof.ps1`, `tools\perf\prof_report.py` |
| guest function names in dumps | `<exe>.names` beside the exe (written by the lift) |

## 6. Diagnostics

Every switch lives in `nxrt.ini` next to the executable, or as an `NXRT_*` environment variable, which wins. The key
reference is `third_party/fefw-recomp/runtime/docs/CONFIG.md`.

| switch | what it does |
|---|---|
| `[gfx] validation = 1` | the Vulkan validation layer's complaints, with VUIDs. Start here for anything that looks wrong on screen |
| `[gfx] log_fps = 1` | one line per second: frame times and the GPU time of the present pass |
| `[nvn] replay_stats = 60` | the replay phase breakdown every 60 frames |
| `[prof] gpu_passes = 1` | GPU time per render pass |
| `[nvn] fb_debug = 1` | why a sampler binding is or is not treated as a self-sampled attachment |
| `[nvn] gpl = 0` | turns off `VK_EXT_graphics_pipeline_library`; the first thing to try if the device is lost |
| `[nvn] async_submit = 0` | serialises submissions; narrows down a hang |
| `NXRT_NVN_DUMP_MISSING=<dir>` | writes every shader block the cache lacked |
| `XC3_FS_TRACE=1` with `NXRT_LOG_LEVEL=info` | logs every `nn::fs` path and mount |
| `XC3_UW_TRACE=1` | the ultrawide UI fit logs each layout it sees and every move to a screen edge |

The log names the device's capabilities once, near the top:

```
gfx: features: geometry 1 float64 1 ... hostMemImport 1 pushDesc 1 uboRobustness 0
gfx: swapchain 2560x1440, 4 images, format 64, color space 1000104008 (hdr10), present mode fifo
```

A feature that reads 0 where you expect 1 is the first thing to look at.

## 7. Pitfalls

1. `xc3\sites\*.txt` and `xc3\build\sites-*.txt` must stay pure ASCII.
2. After editing a `sites-<module>.txt`, delete `<lift>\<module>\.base`, or the lift is not redone.
3. `build.ps1 -LiftOnly` stops after the lift; the link is `build-release.ps1`.
4. The game is single-instance: wait about 25 s after it exits before starting it again (otherwise
   `MapViewOfFileEx error 487`), and do not link while it runs (`permission denied`).
5. Leave `[gfx] present_mode` at `fifo` unless you know your surface supports another mode; an unsupported mode
   degrades silently.
