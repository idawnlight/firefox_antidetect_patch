import struct
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parents[2] / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import release_gates  # noqa: E402
import validate_release  # noqa: E402


CLEAN_READELF = """
Program Headers:
  Type           Offset   VirtAddr           PhysAddr           FileSiz  MemSiz   Flg Align
  LOAD           0x000000 0x0000000000000000 0x0000000000000000 0x001000 0x001000 R E 0x1000
  GNU_STACK      0x000000 0x0000000000000000 0x0000000000000000 0x000000 0x000000 RW  0

Dynamic section at offset 0x100 contains 3 entries:
  Tag        Type                         Name/Value
 0x0000000000000001 (NEEDED)             Shared library: [libc.so.6]
 0x000000000000001e (FLAGS)              BIND_NOW
 0x0000000000000000 (NULL)               0x0

Version needs section '.gnu.version_r' contains 2 entries:
 Addr: 0x0000000000000200  Offset: 0x000200  Link: 4 (.dynstr)
  000000: Version: 1  File: libc.so.6  Cnt: 2
  0x0010:   Name: GLIBC_2.2.5  Flags: none  Version: 2
  0x0020:   Name: GLIBC_2.17  Flags: none  Version: 3
  0x0030: Version: 1  File: libstdc++.so.6  Cnt: 1
  0x0040:   Name: GLIBCXX_3.4.19  Flags: none  Version: 4
"""


def _make_elf_bytes() -> bytes:
    buf = bytearray(64)
    buf[:6] = b"\x7fELF\x02\x01"
    struct.pack_into("<H", buf, 18, 0x3E)  # x86_64
    return bytes(buf)


class LinuxElfCompatGateTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.tree = Path(self.tmp.name)
        elf = _make_elf_bytes()
        (self.tree / "firefox").write_bytes(elf)
        (self.tree / "libxul.so").write_bytes(elf)
        (self.tree / "lavapipe").mkdir()
        (self.tree / "lavapipe" / "libvulkan_lvp.so").write_bytes(elf)
        (self.tree / "llvmpipe").mkdir()
        (self.tree / "llvmpipe" / "libEGL.so.1").write_bytes(elf)
        (self.tree / "llvmpipe" / "libGLESv2.so.2").write_bytes(elf)
        (self.tree / "llvmpipe" / "libgallium-25.0.0.so").write_bytes(elf)

    def test_clean_tree_passes(self):
        release_gates.assert_linux_elf_compat(
            self.tree, readelf_runner=lambda _p: CLEAN_READELF
        )

    def test_glibc_above_234_fails(self):
        bad = CLEAN_READELF.replace("GLIBC_2.17", "GLIBC_2.35")
        with self.assertRaisesRegex(validate_release.ValidationError, "GLIBC_2.35"):
            release_gates.assert_linux_elf_compat(
                self.tree, readelf_runner=lambda _p: bad
            )

    def test_glibc_between_target_and_max_warns_but_passes(self):
        mid = CLEAN_READELF.replace("GLIBC_2.17", "GLIBC_2.18")
        errors, warnings = release_gates._inspect_elf_compat("libxul.so", mid)
        self.assertEqual(errors, [])
        self.assertTrue(any("GLIBC_2.18" in w for w in warnings), warnings)
        release_gates.assert_linux_elf_compat(
            self.tree, readelf_runner=lambda _p: mid
        )

    def test_glibcxx_above_3429_fails(self):
        bad = CLEAN_READELF.replace("GLIBCXX_3.4.19", "GLIBCXX_3.4.30")
        with self.assertRaisesRegex(validate_release.ValidationError, "GLIBCXX_3.4.30"):
            release_gates.assert_linux_elf_compat(
                self.tree, readelf_runner=lambda _p: bad
            )

    def test_dt_relr_fails(self):
        bad = CLEAN_READELF.replace("GLIBC_2.17", "GLIBC_ABI_DT_RELR")
        with self.assertRaisesRegex(validate_release.ValidationError, "GLIBC_ABI_DT_RELR"):
            release_gates.assert_linux_elf_compat(
                self.tree, readelf_runner=lambda _p: bad
            )

    def test_textrel_tag_and_flag_fail(self):
        bad_tag = CLEAN_READELF.replace(
            "0x000000000000001e (FLAGS)              BIND_NOW",
            "0x0000000000000016 (TEXTREL)            0x0",
        )
        with self.assertRaisesRegex(validate_release.ValidationError, "TEXTREL"):
            release_gates.assert_linux_elf_compat(
                self.tree, readelf_runner=lambda _p: bad_tag
            )
        bad_flag = CLEAN_READELF.replace("BIND_NOW", "TEXTREL BIND_NOW")
        with self.assertRaisesRegex(validate_release.ValidationError, "TEXTREL"):
            release_gates.assert_linux_elf_compat(
                self.tree, readelf_runner=lambda _p: bad_flag
            )

    def test_rwe_gnu_stack_fails(self):
        bad = CLEAN_READELF.replace("GNU_STACK      0x000000 0x0000000000000000 0x0000000000000000 0x000000 0x000000 RW  0",
                                    "GNU_STACK      0x000000 0x0000000000000000 0x0000000000000000 0x000000 0x000000 RWE 0")
        with self.assertRaisesRegex(validate_release.ValidationError, "GNU_STACK"):
            release_gates.assert_linux_elf_compat(
                self.tree, readelf_runner=lambda _p: bad
            )

    def test_missing_lavapipe_or_llvmpipe_fails(self):
        (self.tree / "lavapipe" / "libvulkan_lvp.so").unlink()
        with self.assertRaisesRegex(validate_release.ValidationError, "lavapipe/libvulkan_lvp.so"):
            release_gates.assert_linux_elf_compat(
                self.tree, readelf_runner=lambda _p: CLEAN_READELF
            )
        (self.tree / "lavapipe" / "libvulkan_lvp.so").write_bytes(_make_elf_bytes())
        (self.tree / "llvmpipe" / "libgallium-25.0.0.so").unlink()
        with self.assertRaisesRegex(validate_release.ValidationError, "llvmpipe/libgallium"):
            release_gates.assert_linux_elf_compat(
                self.tree, readelf_runner=lambda _p: CLEAN_READELF
            )

    def test_gates_for_includes_linux_elf_compat(self):
        gates = release_gates.gates_for(self.tree)
        self.assertIn(release_gates.assert_linux_elf_compat, gates)


if __name__ == "__main__":
    unittest.main()
