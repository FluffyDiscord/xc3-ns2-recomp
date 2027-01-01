# Building

Windows x64 only. The build has three parts: the runtime (C++/Vulkan, `xc3_rt.dll`), the lifted game code (the
NSO modules translated to C++), and the boot executable that links them. Players do not need any of this: the
launcher runs the same steps with bundled tools (see [QUICKSTART.md](QUICKSTART.md)).

The toolchain is described in [ENVIRONMENT.md](ENVIRONMENT.md). This page is the manual path.

## 1. Toolchain

Put the tools on `PATH` for the session by dot-sourcing the environment script:

```powershell
$env:XC3_ENV = "$PWD\tools\setup\xc3-env.ps1"
. $env:XC3_ENV
```

It adds LLVM (`clang-cl`), CMake, Ninja, the Vulkan SDK, .NET, MSVC/Windows SDK variables, Zig (`XC3_ZIG`) and
FFmpeg (`NXRT_FFMPEG_DIR`). It has hard-coded install locations; edit it if yours differ. Run
`pwsh -NoProfile -File tools\setup\check-env.ps1` to see what is missing.

The release link also needs **libvpx** and **libvorbis** (vcpkg, `x64-windows-static`, found through `VCPKG_ROOT`).
Without libvorbis the film player's audio track never ends and cutscenes can hang; set `NXRT_ALLOW_NO_VORBIS=1` only
for a deliberately silent test build.

## 2. Sources that are not checked in

| what | how |
|---|---|
| `third_party/nxrecomp` (the lifter) | pinned in `tools/setup/deps.lock.json`; `python tools\setup\xc3_setup.py` fetches it in checkout mode. Do not `git clone` upstream: the pinned commit is gone from it. |
| lifter patches | `pwsh -File tools\lifter\apply-patches.ps1` applies `tools/lifter/patches/` (Switch 2 instructions, the `xc3ns2` game profile) |
| `third_party/deps` (SDL3, Vulkan-Headers, volk, VMA, ImGui, zstd, dav1d) | fetched by CMake on first configure |
| ASTC / BC7 encoders | `pwsh -File third_party\fefw-recomp\tools\textures\scripts\fetch_third_party.ps1` |
| Ryujinx shader translator | `pwsh -File third_party\fefw-recomp\tools\shaders\scripts\setup_ryujinx.ps1`, then `dotnet build third_party\fefw-recomp\tools\shaders\harness\SpirvHarness.csproj -c Release` |

## 3. Your game files

Unpack the packages of your `.nup` (the program, and the add-ons: index 9 is the game's data, 1 to 4 the DLC packs). Nothing is downloaded by this repository.

```powershell
python tools\analysis\nup_extract.py --nup D:\dump\xc3.nup --list      # packages in the file
python tools\analysis\nup_extract.py --nup D:\dump\xc3.nup --verify    # check every extent and SHA-256

# ExeFS: main, sdk, subsdk0..3, rtld, main.npdm (the program package keeps it under program/1/exefs, the tool finds it)
python tools\analysis\nup_extract.py --nup D:\dump\xc3.nup --tid 040074F013262001 --part exefs `
    --out xc3\game\xc3\040074F013262001\exefs
# Program RomFS: only a placeholder (dummy.bin) in this game
python tools\analysis\nup_extract.py --nup D:\dump\xc3.nup --tid 040074F013262001 --part romfs --out D:\xc3-romfs
# Add-on 9: the game's data (about 27 GB, required)
python tools\analysis\nup_extract.py --nup D:\dump\xc3.nup --tid 010074F013263009 --part romfs `
    --out xc3\build\xc3\game\dlc-xc3\010074f013263009\romfs
# Add-ons 1 to 4 (DLC, about 5 GB): the same, with ids 010074F013263001 to 010074F013263004
```

The add-on root (`dlc-xc3`) also needs an `indices.txt` listing the indices present (`1 2 3 4 9`, one per line) beside the id
folders (the game mounts the add-ons by index); `xc3_setup.py` writes it in `write_dlc_index`. `zstandard`
(`pip install zstandard`) is needed only for compressed packages.

## 4. Build

### 4.1 Lift the modules

The lifter profile is `xc3/recomp/xc3/config.py` (title `010074F013262000`, seven modules). Hook tables are in
`xc3/sites/`.

```powershell
.\tools\build\build.ps1 -Exefs xc3\game\xc3\040074F013262001\exefs -Run:$false -LiftOnly `
    -Modules 'main,sdk,subsdk0,subsdk1,subsdk2,subsdk3,rtld' `
    -LiftDir xc3\build\xc3\lift -ObjDir xc3\build\xc3\obj -LibDir xc3\build\xc3\lib
```

`-LiftOnly` stops after the lift and the guest-name sidecar; the next step compiles the lifted code itself.

### 4.2 Link the runtime DLL and boot executable

```powershell
.\tools\build\build-release.ps1 -LiftDir xc3\build\xc3\lift
```

Writes `xc3\build\release`: `xc3_rt.dll` (the runtime), `xc3_rt.map` (its linker map, used to name frames in a
crash report), `xc3_boot.exe` (a stub linked by Zig against the lifted code), `xc3_boot.names`, and the five FFmpeg
DLLs the runtime imports. Zig must be on `PATH` or in `XC3_ZIG`. `xc3_boot.exe` imports `xc3_rt.dll`; both
must sit together.

If the build only has to run on this PC, add `-Cpu native`. Both files then use every instruction set of its
processor and may not start on another one.

`tools\build\build-boot.ps1` links a single monolithic exe instead. It is for diagnostics only; nothing ships it.

### 4.3 Shaders

Shaders are extracted from the game's own files and translated offline into `<cache>\spirv`, keyed by the shader
hash. Three steps:

```powershell
# 1. pull every shader block out of the add-on RomFS folders (add-on 9 and the DLC packs; about 20k blocks)
python tools\shader\cache\extract_xc3.py --romfs <add-on 9 romfs> --romfs <dlc romfs> --out work\blocks

# 2. translate them (Ryujinx translator + spirv-val) and install the cache
python tools\shader\cache\build_cache.py --blocks work\blocks `
    --cache xc3\build\xc3\shader_cache\spirv `
    --harness third_party\fefw-recomp\tools\shaders\build\bin\Release\net10.0\spirv_harness.exe --jobs 10

# 3. optional: retype the stencil samplers a run reported (NVIDIA validation fix)
python tools\shader\patch_ds_samplers.py --cache xc3\build\xc3\shader_cache\spirv --log work\logs\<play log>
```

This covers about 89% of the shaders the game uses. The others exist in no file; setup collects them from a short run and the game fills in any left while you play.
They are collected by a headless run (`NXRT_NVN_DUMP_MISSING`, or `tools\run\prefill.ps1`, or
`tools\run\play.ps1 -Dump`) and translated with `tools\run\fill-cache.ps1`. Blocks the translator rejects are
skipped. New areas can still ask for unseen shaders; the launcher records them while you play (`<install>/work/missing`) and the next
Set up translates them into the cache, so the launch after that has them.

Do not delete the cache to "rebuild" it: translation is slow and the cache is keyed by hash. Re-run the steps above;
they translate only what is missing.

## 5. Run

```powershell
.\tools\run\play.ps1 -Profile xc3
```

`config/profiles/xc3.ini` holds the paths and switches (exe, working directory, ExeFS, placeholder RomFS, add-on folder, save
folder, shader cache). Edit its `dlc` line to point at your own add-on folder. `play.ps1` also takes `-Fps`,
`-Headless`, `-Dump` and `-Seconds`. Game switches come from `tools/setup/xc3_setup.py --emit-env`, the same list a
package writes into `launch.env`. Logs go to `work\logs\play-<time>.log`.

## 6. Package

```powershell
pwsh tools\build\make-package.ps1 -Out D:\dist\xc3-package
pwsh tools\build\verify-package.ps1 -Path D:\dist\xc3-package
```

`make-package.ps1` assembles the portable folder: launcher, runtime DLL, embeddable Python with the lifter, the shader
harness, `spirv-val`, Zig, licences. It contains no game data.

## 7. Notes

- Never commit `xc3/game/**`, `xc3/build/**` or `work/**`: they hold game data and multi-GB build products
  (`.gitignore` covers them).
- The game is single-instance. After it exits, wait about 25 s before starting it again, and close it before linking.
