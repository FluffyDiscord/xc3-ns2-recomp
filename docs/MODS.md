# Mods

A mod is a folder under `<install>/mods/`. The folder name is the mod's name. The game cannot tell a modded file from a
vanilla one: the runtime folds the mod's files into the RomFS it hands the game, and Set up applies code patches to a copy
of the executable. Nothing in your dump is changed.

The mod itself is not part of this project: it comes from its own authors, and it has to match the game version (3.0.0).
The launcher has no mods page yet (#41), so you copy folders by hand.

## Game files (RomFS)

Put the mod's files under `romfs`, with the same paths as in the game. A file in the mod replaces the game's file of the
same path; a file the game does not have is added. These layouts are accepted, in this order:

```
<install>/mods/<mod>/romfs/...
<install>/mods/<mod>/atmosphere/contents/<16-hex id>/romfs/...
<install>/mods/<mod>/contents/<16-hex id>/romfs/...
<install>/mods/<mod>/<16-hex id>/romfs/...
```

An id folder has to be this game's title id, `010074F013262000`; as fallbacks, an id starting with `0100ff500e34` or the
only id folder of the mod is accepted. A mod with no `romfs` folder logs `has no romfs folder: skipped` (a mod that only has
code patches logs it too; its patches still apply). Symbolic links inside a mod are ignored. A path that is a folder in the
game and a file in the mod (or the reverse) is skipped, and the log names it.

Archive-based mods (`bf2.arh` in the romfs, `.ard/*.rec` records and an optional `.ard/append.bin`) are merged on top of the
game's archive; each one reports its records in the log.

The files are read when the game starts, so there is no Set up step for a mod that only has romfs files: copy it, start the
game.

### Order and switching off

In `<install>/nxrt.ini`:

```
[mods]
order = ModA,ModB
disabled = ModC
```

- `order`: folder names from highest priority to lowest. Mods not named follow alphabetically. When two mods provide the same
  file, the higher one wins it whole. The match is on the folder name: renaming a folder resets its place.
- `disabled`: folders that are not loaded.
- `pending_rebuild`: folders held off (romfs and code) until Set up has rebuilt their code patches; Set up clears it.

## Code patches (ExeFS)

Patches go in the mod folder, in one of these places:

```
<install>/mods/<mod>/exefs/*.pchtxt        (or *.ips)
<install>/mods/<mod>/atmosphere/exefs_patches/<name>/*.pchtxt
<install>/mods/<mod>/atmosphere/contents/<16-hex id>/exefs/*.pchtxt
<install>/mods/<mod>/contents/<16-hex id>/exefs/*.pchtxt
<install>/mods/<mod>/<16-hex id>/exefs/*.pchtxt
```

- `.pchtxt` (IPSwitch) carries its target in an `@nsobid-<hex>` line. An `.ips` / IPS32 file has no such line, so its **file
  name must be the build id** in hex (16 digits or more), for example `<build id>.ips`.
- The `<16-hex id>` folders above are named by that same title id, `010074F013262000`, for the RomFS layers and for the code patches.
- A patch is used only when its build id matches the game's `main` (3.0.0). Another build's patch is skipped, and Set up
  logs `m3: skipped <file> (build_id ... does not match this dump)`.
- A patch may place code in the padding that follows a segment (up to the end of its 4 KiB page, not into the next segment),
  which code caves often need.
- Patches follow the same `order` and `disabled` as the files; where two patches write the same bytes the higher one wins.

Code is compiled into the executable, so **run Set up again** after you add, remove or change a patch. It applies the patches
to a copy (`build/exefs-patched`), re-lifts only the modules whose bytes changed and re-links. The log of the step lists each
module and file: `m3: main <- <mod>:<file> (N record(s))`.

A wrong patch (a Switch 1 cheat whose addresses were never ported is the usual case) gives an executable that stops at
start-up. Set up then names the mods whose code is compiled in; remove or disable them and run Set up again.

## Language

A mod that replaces the files of one language needs the game to run in that language. The Xenoblade 3 Unburger
re-translation, for example, replaces the Japanese text (`bdat/jp`, read as `bdat/ub`), so the game has to be set to
Japanese. Set `[system] language = Japanese` in `nxrt.ini`, or pick it in the launcher. Set up keeps the value you wrote.
The play log says which language was used and where it came from.

## Checking that a mod is used

The play log (`work/logs/play-<time>.log`) has one line per mod:

```
mods: <name>: N file(s), M replaced, K added
mods: X enabled, Y disabled, Z named in [mods] order
```

A mod that does nothing shows `0 replaced, 0 added`, `has no romfs folder: skipped` or `disabled`. If you report a problem,
attach the play log and `<install>/setup/setup.log`, with your Windows user name replaced by `<user>`.

## Not covered here

Runtime cheat files (`<build id>.txt`) exist in the code, but they are used only for mods listed in `mods/.cheats_enabled.tsv`,
which this launcher does not write yet. They are not covered here.
