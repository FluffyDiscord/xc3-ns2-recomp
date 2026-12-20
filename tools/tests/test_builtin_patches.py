"""Tests for the built-in 3.0.0 main patches (tools/mods/xc3_builtin_patches.py) and how exefs_patch.py applies them."""
from __future__ import annotations

import hashlib
import struct
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "mods"))

import exefs_patch  # noqa: E402
import xc3_builtin_patches as bp  # noqa: E402

BID_300 = bp.MAIN_BUILD_ID + "0" * 24


def _make_nso(text: bytes, rodata: bytes = b"\x22" * 0x100, data: bytes = b"\x33" * 0x100, bid: str = BID_300,
              ro_moff: int = 0x2000, data_moff: int = 0x3000) -> bytes:
    hdr = bytearray(exefs_patch.NSO_HDR_SIZE)
    hdr[:4] = exefs_patch.NSO_MAGIC
    struct.pack_into("<I", hdr, 0x0C, 0x38)  # uncompressed, hash checks on
    hdr[0x40:0x60] = bytes.fromhex(bid)
    out = bytearray(hdr)
    cursor = exefs_patch.NSO_HDR_SIZE
    for i, ((ho, cso), (moff, seg)) in enumerate(
        zip(((0x10, 0x60), (0x20, 0x64), (0x30, 0x68)), ((0x0, text), (ro_moff, rodata), (data_moff, data)))
    ):
        struct.pack_into("<III", out, ho, cursor, moff, len(seg))
        struct.pack_into("<I", out, cso, len(seg))
        out[0xA0 + i * 0x20 : 0xC0 + i * 0x20] = hashlib.sha256(seg).digest()
        out.extend(seg)
        cursor += len(seg)
    return bytes(out)


def _vanilla_image() -> bytearray:
    """A main image just long enough for the ultrawide sites, holding their original words."""
    hunks = bp.ultrawide_hunks()
    img = bytearray(max(off + len(orig) for off, _new, orig in hunks))
    for off, _new, orig in hunks:
        img[off : off + len(orig)] = orig
    return img


class EncodingTests(unittest.TestCase):
    def test_marker_sites_call_the_host_hook_on_the_patch_page(self) -> None:
        # The runtime (xc3_boot.cpp ns2_builtin_patches_present) looks for exactly this word at main+0x649274.
        self.assertEqual(bp.enc_bl(0x649274, bp.UIFIT_HOOK), 0x94000000 | ((0x7F00F30 - 0x649274) // 4))
        new = {off: n for off, n, _o in bp.ultrawide_hunks()}
        for site in (0x649274, 0x7BE244, 0x8C2544):
            self.assertEqual(struct.unpack("<I", new[site])[0], bp.enc_bl(site, bp.UIFIT_HOOK))

    def test_leaf_projection_reads_inv_fit_from_the_page(self) -> None:
        new = dict((off, n) for off, n, _o in bp.ultrawide_hunks())
        adrp, ldr_s5, ldr_s3 = struct.unpack("<III", new[0x1467970])
        self.assertEqual(adrp, bp.enc_adrp(0x1467970, bp.PATCH_PAGE, 9))
        self.assertEqual(ldr_s5, 0xBD406925)  # ldr s5, [x9, #0x68]
        self.assertEqual(ldr_s3, 0xBD420143)  # ldr s3, [x10, #0x200]

    def test_adrp_reaches_the_page(self) -> None:
        w = bp.enc_adrp(0x1467970, bp.PATCH_PAGE, 9)
        immlo, immhi = (w >> 29) & 3, (w >> 5) & 0x7FFFF
        delta = (immhi << 2) | immlo
        self.assertEqual(((0x1467970 >> 12) + delta) << 12, bp.PATCH_PAGE)


class BuiltinPatchTests(unittest.TestCase):
    def test_another_build_gets_nothing(self) -> None:
        patches, note = bp.builtin_patches("ab" * 32, bytes(_vanilla_image()))
        self.assertEqual(patches, [])
        self.assertIn("not 3.0.0", note)

    def test_changed_original_words_get_nothing(self) -> None:
        img = _vanilla_image()
        img[0x7BE244:0x7BE248] = b"\0\0\0\0"
        patches, note = bp.builtin_patches(BID_300, bytes(img))
        self.assertEqual(patches, [])
        self.assertIn("0x7be244", note)

    def test_vanilla_300_gets_the_ultrawide_set(self) -> None:
        patches, _note = bp.builtin_patches(BID_300, bytes(_vanilla_image()))
        self.assertEqual(len(patches), 1)
        p = patches[0]
        self.assertTrue(exefs_patch.build_id_matches(p["build_id"], BID_300))
        self.assertEqual(sorted(off - 0x100 for off, _b in p["records"]), sorted(off for off, _n, _o in bp.ultrawide_hunks()))

    def test_ips_round_trips_through_the_mod_parser(self) -> None:
        records = [(off + 0x100, new) for off, new, _o in bp.ultrawide_hunks()]
        parsed = exefs_patch.parse_ips(bp.make_ips32(records), build_id_hint=bp.MAIN_BUILD_ID)
        self.assertEqual(sorted(parsed["records"]), sorted(records))


class ApplyBuiltinTests(unittest.TestCase):
    def _exefs(self, root: Path) -> Path:
        ex = root / "exefs"
        ex.mkdir()
        (ex / "main").write_bytes(_make_nso(b"\x11" * 0x1000))
        return ex

    def _builtin(self, payload: bytes) -> dict:
        return {"build_id": bp.MAIN_BUILD_ID, "records": [(0x100 + 0x10, payload)], "source": "built-in:test", "mod": "(built-in)",
                "file": "x", "sha256": hashlib.sha256(payload).hexdigest()}

    def test_nso_image_places_segments_at_their_memory_offsets(self) -> None:
        img = exefs_patch.nso_image(_make_nso(b"\x11" * 0x1000))
        self.assertEqual(img[0x0FFF], 0x11)
        self.assertEqual(img[0x1000:0x2000], b"\0" * 0x1000)
        self.assertEqual(img[0x2000], 0x22)
        self.assertEqual(img[0x3000], 0x33)

    def test_builtin_applies_without_a_mods_folder(self) -> None:
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            ex = self._exefs(root)
            out = root / "patched"
            state = exefs_patch.apply_exefs_patches(ex, out, root / "no-mods", builtin=[self._builtin(b"\xAA\xBB\xCC\xDD")])
            self.assertTrue(state["active"])
            self.assertEqual(exefs_patch.nso_image((out / "main").read_bytes())[0x10:0x14], b"\xAA\xBB\xCC\xDD")
            self.assertEqual(state["applied"][0]["source"], "built-in:test")

    def test_a_mod_overrides_the_builtin(self) -> None:
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            ex = self._exefs(root)
            mod = root / "mods" / "SomeMod" / "exefs"
            mod.mkdir(parents=True)
            (mod / (bp.MAIN_BUILD_ID + ".ips")).write_bytes(bp.make_ips32([(0x100 + 0x10, b"\x01\x02\x03\x04")]))
            out = root / "patched"
            exefs_patch.apply_exefs_patches(ex, out, root / "mods", builtin=[self._builtin(b"\xAA\xBB\xCC\xDD")])
            self.assertEqual(exefs_patch.nso_image((out / "main").read_bytes())[0x10:0x14], b"\x01\x02\x03\x04")

    def test_a_changed_builtin_changes_the_module_hash(self) -> None:
        # The setup re-lifts a module whose hash changed (prepare_patched_exefs), so a new built-in set reaches the build.
        with tempfile.TemporaryDirectory() as t:
            root = Path(t)
            ex = self._exefs(root)
            a = exefs_patch.apply_exefs_patches(ex, root / "o", root / "m", dry_run=True, builtin=[self._builtin(b"\xAA\xBB\xCC\xDD")])
            b = exefs_patch.apply_exefs_patches(ex, root / "o", root / "m", dry_run=True, builtin=[self._builtin(b"\xAA\xBB\xCC\xDE")])
            c = exefs_patch.apply_exefs_patches(ex, root / "o", root / "m", dry_run=True)
            self.assertNotEqual(a["modules"]["main"], b["modules"]["main"])
            self.assertEqual(c["modules"]["main"], "")


if __name__ == "__main__":
    unittest.main()
