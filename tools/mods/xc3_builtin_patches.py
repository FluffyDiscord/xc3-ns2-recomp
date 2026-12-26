#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Built-in code patches for Xenoblade Chronicles 3 (Switch 2 Edition) 3.0.0 `main`.

Set up applies these before the lift, beside the player's mods (tools/mods/exefs_patch.py, lowest priority, so a mod writing
the same bytes wins). They change nothing at 16:9; the runtime (xc3/src/xc3_boot.cpp, arm_xc3_ns2_ultrawide) checks the canvas
patch to see that they are in, and only then widens the resolution table and fits the UI to a wider window.

Each patch names the instruction words it replaces. A dump whose words differ (another build of the game) gets none of them.

The ultrawide set (issue #7):
  - The UI layout manager keeps its 1920x1080 canvas (main+0x1174540): it read the canvas from pair 4 of the resolution table,
    which the runtime widens with the window; it now takes the base size the manager already holds at +0x804 / +0x808.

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

NOP = 0xD503201F


def _words(*w: int) -> bytes:
    return struct.pack("<%dI" % len(w), *w)


def ultrawide_hunks() -> list[tuple[int, bytes, bytes]]:
    """(main offset, new bytes, original bytes) of the ultrawide set."""
    # Canvas: `ldr s0, [x8]; ldr s1, [x9]` (pair 4 through the GOT) -> `fmov s0, s3; ldr s1, [x19, #0x808]` (s3 holds
    # [x19, #0x804]), and the two `ucvtf` that converted the integers -> nop.
    return [
        (0x1174540, _words(0x1E204060, 0xBD480A61), _words(0xBD400100, 0xBD400121)),
        (0x117454C, _words(NOP, NOP), _words(0x7E21D800, 0x7E21D821)),
    ]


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
