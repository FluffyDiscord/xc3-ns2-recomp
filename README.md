<div align="center">

# Xenoblade Chronicles 3 · Nintendo Switch 2 Edition

**Ahead-of-Time (Static) Recompilation for Windows x86-64 · Native Vulkan Renderer**

[![License: GPL-3.0-or-later](https://img.shields.io/badge/License-GPL--3.0--or--later-blue.svg?style=flat-square)](LICENSE)
[![Platform: Windows 10/11 x64](https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-0078D6?style=flat-square)](#build-from-source)
[![Graphics: Vulkan 1.3](https://img.shields.io/badge/Graphics-Vulkan%201.3-AC162C?style=flat-square)](docs/COMPATIBILITY.md)

[Releases](../../releases) · [Release notes](docs/RELEASE-NOTES.md) · [Compatibility](docs/COMPATIBILITY.md) · [Roadmap](TODO-XC3.md) · [Issues](../../issues)

</div>

---

An ahead-of-time ("static") recompilation of the **Nintendo Switch 2 program of *Xenoblade Chronicles 3 – Nintendo Switch 2 Edition*** (v3.0.0) running natively on Windows x86-64 via Vulkan. **No emulator:** the game's original ARM64 NSO modules are lifted to C++, compiled natively, and linked against a lightweight Switch OS and NVN-to-Vulkan runtime layer.

> [!IMPORTANT]
> **This repository contains no game code, game assets, or cryptographic keys, and nothing here decrypts anything.**
> Release packages ship only the open-source launcher, the generic runtime (`xc3_rt.dll`) and the build toolchain. Game-derived builds (`xc3_boot.exe`, lifted game code) and translated shader caches (`.spv`) are never distributed: they are built locally on your own PC from your own legally acquired copy of the game. A `.nup` is a plaintext container for an unencrypted dump; the launcher reads it as-is.
> **Official releases are published exclusively on this repository's [Releases](../../releases) page.** Any third-party videos, file-sharing links or repacks bundling game files are completely unaffiliated with this project.

## Target Program

| Field | Detail |
|---|---|
| **Game** | *Xenoblade Chronicles 3 – Nintendo Switch 2 Edition*, v3.0.0 |
| **Recompiled package** | ExeFS of the program package `040074F013262001` |
| **Other packages used** | add-on content `010074F013263009` (the game's data, about 27 GB, **required**) · the four DLC add-ons `010074F013263001`–`4` (about 5 GB) |
| **Status** | Boots, plays the opening and runs at a 60 fps target (Quality render mode on a laptop-class NVIDIA GPU, Native on stronger cards). This is a milestone, not a finished port |
| **Hardware** | Vulkan 1.3 GPU with a current driver. Testing so far is limited; no per-vendor results are recorded yet. See [COMPATIBILITY.md](docs/COMPATIBILITY.md) |
| **Small NVIDIA GPUs** | The game starts at native resolution. On a laptop-class NVIDIA GPU (about 52 fps in crowd scenes at native on an RTX 2000 Ada) pick **Quality** for the render quality in the F1 menu, or set `[upscale] render_quality = quality` in `nxrt.ini`: the 3D pass then renders at 1280x720 and holds 60 fps. Nothing in the launch environment forces it any more |

---

## Core Capabilities

| Subsystem | Implementation |
|---|---|
| **Recompilation & link** | `nxrecomp` lifts the game's Switch 2 NSO modules to C++, linked natively with the bundled Zig toolchain |
| **Graphics & upscaling** | NVN → Vulkan 1.3 replay; the game's shaders are translated offline to SPIR-V (about 89% extracted from the game files, the rest collected during setup and at run time); ASTC textures transcoded to BC7; built-in **TAAU**, optional **AMD FSR** and **NVIDIA DLSS** |
| **Movies** | The game's films are decoded on the host (see [MEDIA.md](docs/MEDIA.md)) |
| **Audio** | Software Opus + `nn::audio` routed to Windows XAudio2 |
| **Input & UI** | Keyboard/mouse and gamepad, remappable; `F1` in-game settings overlay (display, upscaling, audio, controls); **A/B confirm-button swap**; launcher handles setup and options |
| **Saves** | Written next to the launcher in `save/` |

---

## Quick Start (Release Package)

The release package is self-contained: no Visual Studio, Python, .NET or Zig installation is required.

1. **Download and extract** the latest release archive from [Releases](../../releases/latest) into a clean folder.
2. **Set up**: run `xc3-launcher.exe`, choose your own `.nup`, and press **Set up**. The launcher extracts the ExeFS and the add-on contents, lifts and compiles `xc3_boot.exe`, translates the game's shaders to SPIR-V and runs a short headless prefill. The first setup takes a long time; the step list and the log keep moving, it is not hung.
3. **Play**: press **Play**.

<details>
<summary><strong>What you must supply, save locations, hotkeys and bug reports</strong></summary>

| What | Where / Notes |
|---|---|
| **Your own `.nup`** (v3.0.0) | Chosen in the launcher; it must contain the add-on content `010074F013263009` (the game's data) |
| **Upscaler DLLs** *(optional)* | TAAU works out of the box; for FSR 3 use **Launcher → Settings → Upscaler** to download AMD's official packages into `upscalers/` |
| **Saves & config** | `save/`, `nxrt.ini` (runtime) and `controls.ini` (F1 overlay settings) next to the launcher |
| **Disk & memory** | About 60 GB of free disk (the `.nup` is read-only, extraction is about 33 GB) and about 16 GB of RAM |

* **In-game hotkeys**: `F1` settings overlay · `F10` FPS counter
* **Reporting a bug**: check you are on the [latest release](../../releases/latest) first, then open an [Issue](../../issues) with the relevant part of `work/logs/` and your GPU/driver. Never attach game files.

</details>

Full walkthrough: [docs/QUICKSTART.md](docs/QUICKSTART.md).

---

## Architecture

```
ExeFS (NSO) ──nxrecomp lift──▶ C++ ──Zig──▶ module libs ──┐
                                                           ├──▶ xc3_boot.exe + xc3_rt.dll
Runtime (fefw-recomp: NVN, hid, fs, audio, kernel, F1 UI) ─┘
        │
        └──▶ Vulkan 1.3 replay ──▶ SPIR-V cache (offline translation of the game's shaders)
```

The generic Switch/NVN layer lives in `third_party/fefw-recomp/`, while everything specific to this game (lift sites, boot glue, audio/Opus shims, the launcher, shader tooling) lives in `xc3/`, `launcher/` and `tools/`. More in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Build from Source

Requirements: **Windows 10/11 x64**, a **Vulkan 1.3 GPU**, **16 GB+ RAM**, **about 60 GB of free disk**, and the toolchain described in [docs/ENVIRONMENT.md](docs/ENVIRONMENT.md) (Visual Studio Build Tools, CMake + Ninja, Zig, Vulkan SDK, Python 3.12+, PowerShell 7, and Node.js + Rust for the launcher). Full steps: [docs/BUILD.md](docs/BUILD.md).

```powershell
# Check what this machine is missing
.\tools\setup\doctor.ps1

# Build the runtime DLL and the Zig-linked boot executable -> xc3\build\release
.\tools\build\build-release.ps1

# Assemble the portable package (launcher + runtime + tools) and zip it
.\tools\build\make-package.ps1 -Out dist\XC3-package
.\tools\build\zip-package.ps1 -Package dist\XC3-package -OutDir dist
```

The game's own data (ExeFS, add-on contents) always comes from your `.nup` through the launcher or `tools/setup/xc3_setup.py`; it is never part of the checkout.

---

## Repository Layout

| Path | Description |
|---|---|
| [`xc3/`](xc3/) | Game-specific code: hook/site tables (`sites/`), boot glue (`src/`), module config (`recomp/`), split-DLL build (`release/`) |
| [`launcher/`](launcher/README.md) | Windows Tauri + JS launcher (`.nup` unpacker, setup runner, settings UI, FSR downloader) |
| [`third_party/fefw-recomp/`](third_party/fefw-recomp/MODIFICATIONS.md) | Switch OS and NVN → Vulkan runtime fork (patch log in `MODIFICATIONS.md`) |
| [`tools/`](tools/README.md) | Build, setup, shader, run and analysis tooling |
| [`config/`](config/) | Runtime configuration schema, install ini template and dev run profiles |
| [`docs/`](docs/) | Guides, architecture, compatibility and release notes |
| [`licenses/`](licenses/) & [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) | Third-party licences |

## Documentation

| Category | Documents |
|---|---|
| **Getting started** | [QUICKSTART.md](docs/QUICKSTART.md) · [COMPATIBILITY.md](docs/COMPATIBILITY.md) · [TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md) · [SETTINGS.md](docs/SETTINGS.md) |
| **Building & internals** | [BUILD.md](docs/BUILD.md) · [ENVIRONMENT.md](docs/ENVIRONMENT.md) · [ARCHITECTURE.md](docs/ARCHITECTURE.md) · [MEDIA.md](docs/MEDIA.md) |
| **Governance & history** | [INVARIANTS.md](docs/INVARIANTS.md) · [RELEASE-NOTES.md](docs/RELEASE-NOTES.md) · [TODO-XC3.md](TODO-XC3.md) |

---

## Credits & Legal Notice

* **[nxrecomp](https://github.com/drakolordx7/nxrecomp)**: static ARM64 → C++ recompiler
* **[weile10000/xc2-ns2-recomp](https://github.com/weile10000/xc2-ns2-recomp)** (GPL-3.0-or-later): the *Xenoblade Chronicles 2 – Nintendo Switch 2 Edition* static recompilation this project descends from (through the *Xenoblade Chronicles: Definitive Edition – Nintendo Switch 2 Edition* port). The launcher, the setup and packaging flow, the runtime integration and most of the tooling come from it
* **[drakolordx7/nxrecomp](https://github.com/drakolordx7/nxrecomp)**: static ARM64 → C++ recompiler
* **`Goldoire/fefw-recomp`** *(upstream repository no longer available)*: base Switch runtime, NVN → Vulkan replay and shader pipeline; the vendored fork, with its patch log, is kept in [`third_party/fefw-recomp/`](third_party/fefw-recomp/MODIFICATIONS.md)
* **[capibawa/nxnative](https://github.com/capibawa/nxnative/tree/xc2-ns2-profile)** (`xc2-ns2-profile` branch): launch switches, host media patterns and the Opus HLE ported into `xc3/src/opus301.cpp` (MIT, see [LICENSE.nxnative.MIT](LICENSE.nxnative.MIT))
* **[jmars125/xc3-recomp](https://github.com/jmars125/xc3-recomp)**: the record-time ultrawide UI fit (`ui_fit` / `ui_rect` / `ui_shift`) ported into `xc3/src/xc3_boot.cpp` for the Switch 2 Edition (MIT, see [LICENSE.xc3-recomp.MIT](LICENSE.xc3-recomp.MIT))
* **[AksharDP/xc2-recomp](https://github.com/AksharDP/xc2-recomp)** and **[zortos293/Lichii](https://github.com/zortos293/Lichii)**: address and reference findings credited by the XC2 project
* **[KazimeirzOdnowiciel](https://github.com/KazimeirzOdnowiciel)**: contributor of the pull requests merged here (code-cave exefs patches, stream-out and particle fixes, paired `programs.bin`, native HDR, live shader translation, pipeline skipping, FSR/DLSS plumbing, the Frame Generation selector, setup and language fixes)
* **[FluffyDiscord](https://github.com/FluffyDiscord)**: contributor of pull request 89 (performance and frame pacing, a lighter and smoother field frame rate, HDR over the full range, generated frames presented by the runtime, lower camera latency, the groundwork for Reflex 2 Frame Warp, the ultrawide refinements (world markers, menus, stretched edges, loading symbol), the ambient occlusion stripe fix, and several picture, film and pipeline fixes)
* **[oakosb/xc3-ns2-recomp](https://github.com/oakosb/xc3-ns2-recomp)**: another XC3 recompilation on the same runtime family; its shader block extractor, the SM86 `SURED` translation, the live button-prompt patcher and the texture patch calls were taken with attribution in [`MODIFICATIONS.md`](third_party/fefw-recomp/MODIFICATIONS.md)
* **[deadbassoon/xc1de-ns2-recomp](https://github.com/deadbassoon/xc1de-ns2-recomp)** (GPL-3.0) and **[yogesh1239](https://github.com/yogesh1239)**, who brought it here in [pull request 91](https://github.com/MorpheusCode117/xc3-ns2-recomp/pull/91): leaving quiet game memory out of the check for changes, and frame pacing after a late frame
* **[metrist38/fefw-recomp](https://github.com/metrist38/fefw-recomp)**: the *Fire Emblem: Fortune's Weave* recompilation built on the same runtime base; its fixes are followed and compared
* **[Cybermoon14/xc3-ns2-recomp](https://github.com/Cybermoon14/xc3-ns2-recomp)** and **[Duck912/xcde-ns2-recomp](https://github.com/Duck912/xcde-ns2-recomp)**: independent Xenoblade recompilations, read for ideas and cross-checks
* **[Ivanprestef2/Monado-Reborn9](https://github.com/Ivanprestef2/Monado-Reborn9)**: related project
* **Ryujinx** (MIT): Maxwell shader translator behind the shader tooling
* **Vendored libraries**: SDL3, Vulkan-Headers, VMA, dav1d, FFmpeg, Dear ImGui and others, listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)

**Licence:** project code is licensed under **GPL-3.0-or-later** ([LICENSE](LICENSE)). Third-party dependencies keep their own licences. **No licence here grants any rights to Nintendo's copyrighted game code or assets; binaries lifted from your own dump remain the property of their respective rights holders.**

**Legal notice:** independent, non-commercial fan project. Not affiliated with, sponsored by, or endorsed by Nintendo or MONOLITH SOFT. *Xenoblade Chronicles*, *Xenoblade Chronicles 3*, *Nintendo Switch* and *Nintendo Switch 2* are trademarks of Nintendo. You must own the game and dump it yourself.
