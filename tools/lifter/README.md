# The recompiler patches

`third_party/nxrecomp` is a **git-ignored checkout** of the upstream recompiler, pinned in
`tools/setup/deps.lock.json`. Do not `git clone` upstream: the pinned commit is no longer fetchable there. This
project changes that tree, and those changes live here as patch files so they are reviewable and reproducible.

```powershell
pwsh -File tools/lifter/apply-patches.ps1          # apply what is missing (idempotent)
pwsh -File tools/lifter/apply-patches.ps1 -Check   # report only; exit 1 if something is missing
```

| patch | what |
|---|---|
| `0001-ns2-instructions.patch` | the Switch 2 program uses instruction families the Switch 1 build does not: ARMv8.3 pointer authentication and MTE (as no-ops, pointers stay plain pointers), ARMv8.1 `LDAPR` acquire loads, and half-precision SIMD lanes. Also wraps two CFI values to the widths of `NxCfiRow`, which the parser hands over out of range. |
| `0002-xc3ns2-game-profile.patch` | the game profile the lifter needs for this title. The profile the build actually reads is `xc3/recomp/xc3/config.py` (program `0400FF500E34A001`, seven modules, load bases, build ids). |
| `0003-a64-pointer-authentication-dp1src.patch` | the tier-1 decoder of the data-processing 1-source group ignored opcode2, so pointer authentication (`pacib x30, sp`, `autib`, `xpaci` ...) was lowered as REV16/CLZ and similar. The sdk `setjmp` then hit a guest trap. Opcode2 = 1 now keeps the register as it is (pointers stay plain pointers). |
| `0004-code-entries-for-pointer-only-functions.patch` | new profile field `code_entries` (module-relative addresses): functions that are only reached through a code pointer and that no FDE, symbol or `bl` shows, each running to the next function start. The sdk image decoder's SIMD kernels need it. |
| `0005-adr-x30-branch-call.patch` | `adr x30, #8` followed by `b helper` (what hand-written code caves in exefs patches use to call a helper) lifts as a call that returns, not as a tail call: the Unburger re-translation mod booted into a crash without it. The same change is in `third_party/fefw-recomp/recomp` (PR #18), which the package does not use. |
| `0006-vector-floating-point.patch` | the headers the lifted code includes: single-precision vector operations run on all lanes at once, the rules for NaN results are out of line, and the reciprocal square root estimate uses a square root instead of a search. Every result keeps its bits. |
| `0007-local-temporaries.patch` | `x9` to `x15` and the flags, which hold nothing across a call, are local variables of a lifted function, so the compiler keeps them in host registers. The lifter follows every path first: a function that reads one before writing it, or after a call, keeps them in `Ctx`, and so do its callers or callees and every function with a hook site inside. In all other functions `Ctx` doesn't hold their current values. |
| `0008-vector-nan-lanes.patch` | a lane that isn't a number no longer sends a vector operation through the element by element path: all lanes are put right at once, with the same bits. XC3 keeps such values in the unused fourth component of many vectors. Division, difference, comparisons and the reciprocal square root step run on all lanes too. |

## What is NOT a patch

The recompiler's own build also needs `recomp/scripts/nx_env.cmd` and a `clang-cl.cmake` that finds LLVM. Those name
local tool paths and are machine setup, not project changes, so this repository does not carry them. The install path
here does not need them: it lifts with `tools/build/build.ps1` and links with Zig.

## Adding one

Change the checkout, then `git -C third_party/nxrecomp diff -- <paths> > tools/lifter/patches/000N-<name>.patch`
(for new files, `git add -N` them first so the diff carries them, then `git reset` to leave the index alone).
