#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Built-in code patches for Xenoblade Chronicles 3 (Switch 2 Edition) 3.0.0 `main`.

Set up applies these before the lift, beside the player's mods (tools/mods/exefs_patch.py, lowest priority, so a mod writing
the same bytes wins). They change nothing at 16:9; the runtime (xc3/src/xc3_boot.cpp, arm_xc3_ns2_ultrawide) checks the first
call site to see that they are in, and only then widens the resolution table and fits the UI to a wider window.

Each patch names the instruction words it replaces. A dump whose words differ (another build of the game) gets none of them.

The ultrawide set (issue #7):
  - The UI layout manager keeps its 1920x1080 canvas (main+0x1174540): it read the canvas from pair 4 of the resolution table,
    which the runtime widens with the window; it now takes the base size the manager already holds at +0x804 / +0x808.
  - The screen x of world-placed UI (quest markers, enemy labels, name plates at main+0x649274 / +0x7be244 / +0x8c2544, talk
    bubbles and field icons in the leaf projection at main+0x146798c) is spread by 1/k, the runtime's UI narrowing, read from
    the patch page: the first three through a host call (no code cave), the leaf in place.

The patch page lives at main + PATCH_PAGE (mapped by the runtime); xc3_boot.cpp has the same offsets.

Usage: xc3_builtin_patches.py --ips <out.ips> [--verify <exefs main>]   (writes the set as IPS32, for inspection)
"""
from __future__ import annotations

import argparse
import hashlib
import struct
import sys
from pathlib import Path

# The 3.0.0 main (NSO build id; the remaining 12 bytes of the 32-byte field are zero).
MAIN_BUILD_ID = "d93b70bcb9347c11c815f29b6f18bda0c4acbef1"

PATCH_PAGE = 0x07F00000
UIFIT_HOOK = PATCH_PAGE + 0xF30  # host function ns2_uifit_hook
UI_INV_FIT = 0x68  # float 1/k in the patch page

NOP = 0xD503201F


def enc_bl(pc: int, target: int) -> int:
    imm = (target - pc) // 4
    if not -(1 << 25) <= imm < (1 << 25):
        raise ValueError(f"bl out of range: 0x{pc:x} -> 0x{target:x}")
    return 0x94000000 | (imm & 0x03FFFFFF)


def enc_adrp(pc: int, target_page: int, rd: int) -> int:
    if target_page & 0xFFF:
        raise ValueError(f"adrp target 0x{target_page:x} is not page aligned")
    delta = (target_page >> 12) - (pc >> 12)
    if not -(1 << 20) <= delta < (1 << 20):
        raise ValueError(f"adrp out of range: 0x{pc:x} -> 0x{target_page:x}")
    u = delta & 0x1FFFFF
    return 0x90000000 | ((u & 3) << 29) | (((u >> 2) & 0x7FFFF) << 5) | (rd & 31)


def _words(*w: int) -> bytes:
    return struct.pack("<%dI" % len(w), *w)


def ultrawide_hunks() -> list[tuple[int, bytes, bytes]]:
    """(main offset, new bytes, original bytes) of the ultrawide set."""
    hunks: list[tuple[int, bytes, bytes]] = []
    # Canvas: `ldr s0, [x8]; ldr s1, [x9]` (pair 4 through the GOT) -> `fmov s0, s3; ldr s1, [x19, #0x808]` (s3 holds
    # [x19, #0x804]), and the two `ucvtf` that converted the integers -> nop.
    hunks.append((0x1174540, _words(0x1E204060, 0xBD480A61), _words(0xBD400100, 0xBD400121)))
    hunks.append((0x117454C, _words(NOP, NOP), _words(0x7E21D800, 0x7E21D821)))
    # World-placed UI: `fsub s9, s8, s0` -> `bl UIFIT_HOOK` (s9 = s8 - s0 / k). x30 is dead here: a bl to the layout getter
    # follows before anything reads it.
    for site in (0x649274, 0x7BE244, 0x8C2544):
        hunks.append((site, _words(enc_bl(site, UIFIT_HOOK)), _words(0x1E203909)))
    # Leaf projection: `str s1, [x0]; ldr x9, [x1, x9]; ldr s3, [x9, #0x200]` -> `adrp x9, page; ldr s5, [x9, #0x68];
    # ldr s3, [x10, #0x200]`. The store is dead ([x0] is written again at +0x14679a0) and x10 already holds [x1, x9]
    # (loaded at +0x1467830); then `fsub s1, s0, s1` -> `fmsub s1, s1, s5, s0` (s1 = s0 - s1 / k).
    hunks.append(
        (
            0x1467970,
            _words(enc_adrp(0x1467970, PATCH_PAGE, 9), 0xBD400000 | ((UI_INV_FIT // 4) << 10) | (9 << 5) | 5, 0xBD420143),
            _words(0xBD000001, 0xF8696829, 0xBD420123),
        )
    )
    hunks.append((0x146798C, _words(0x1F058021), _words(0x1E213801)))
    return hunks


def _bid_matches(main_bid: str) -> bool:
    b = main_bid.strip().lower()
    return b.startswith(MAIN_BUILD_ID) and set(b[len(MAIN_BUILD_ID) :]) <= {"0"}


def check_originals(hunks: list[tuple[int, bytes, bytes]], main_image: bytes) -> list[str]:
    """The hunks whose original bytes are not in `main_image` (the memory image of main), as readable lines."""
    bad = []
    for off, _new, orig in hunks:
        got = main_image[off : off + len(orig)]
        if got != orig:
            bad.append(f"main+0x{off:x}: {got.hex() or 'outside the image'} (want {orig.hex()})")
    return bad


def builtin_patches(main_bid: str, main_image: bytes | None) -> tuple[list[dict], str]:
    """The built-in patches for this main, in the form tools/mods/exefs_patch.py applies, and a line for the setup log."""
    if not _bid_matches(main_bid):
        return [], "built-in patches: main %s is not 3.0.0 (%s...); none applied" % (main_bid[:16] or "?", MAIN_BUILD_ID[:16])
    hunks = ultrawide_hunks()
    if main_image is None:
        return [], "built-in patches: main could not be read; none applied"
    bad = check_originals(hunks, main_image)
    if bad:
        return [], "built-in patches: main differs at %d site(s), none applied: %s" % (len(bad), "; ".join(bad[:3]))
    records = [(off + 0x100, new) for off, new, _orig in hunks]  # NSO file offsets, as an IPS carries them
    digest = hashlib.sha256(b"".join(struct.pack("<I", o) + n for o, n in records)).hexdigest()
    patch = {
        "build_id": MAIN_BUILD_ID,
        "records": records,
        "source": "built-in:xc3-ultrawide",
        "mod": "(built-in)",
        "file": str(Path(__file__).resolve()),
        "sha256": digest,
    }
    return [patch], "built-in patches: ultrawide UI fit (%d record(s))" % len(records)


def make_ips32(records: list[tuple[int, bytes]]) -> bytes:
    parts = [b"IPS32"]
    for off, payload in sorted(records):
        parts.append(struct.pack(">IH", off, len(payload)))
        parts.append(payload)
    parts.append(b"EEOF")
    return b"".join(parts)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Write the built-in 3.0.0 main patches as IPS32 (for inspection).")
    ap.add_argument("--ips", required=True, help="output .ips")
    ap.add_argument("--verify", default="", help="exefs main to check the original words against")
    a = ap.parse_args(argv)
    hunks = ultrawide_hunks()
    if a.verify:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import exefs_patch

        bad = check_originals(hunks, exefs_patch.nso_image(Path(a.verify).read_bytes()))
        if bad:
            print("\n".join(bad))
            return 1
        print("verified the original words of %d hunk(s)" % len(hunks))
    ips = make_ips32([(off + 0x100, new) for off, new, _orig in hunks])
    Path(a.ips).write_bytes(ips)
    print("wrote %s (%d bytes, %d hunks)" % (a.ips, len(ips), len(hunks)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
