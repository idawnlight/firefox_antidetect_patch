"""Every release gate on a staged tree, all of them, before one verdict.

    python3 scripts/release_gates.py <staged tree>

The legs of release.yml used to call the gates in one line, so the first that
refused hid what the others would have said: with the page-surface gate red on
the branding, the runtime gate never ran. Each gate here runs, says what it
found, and the exit code is 1 if any refused.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
from pathlib import Path

import stock_parity
import toolchain_parity
import validate_release as v

_RE_VERNEED_NAME = re.compile(r"\bName:\s*(\S+)")
_RE_GLIBC_VER = re.compile(r"^GLIBC_(\d+(?:\.\d+)+)$")
_RE_GLIBCXX_VER = re.compile(r"^GLIBCXX_(\d+(?:\.\d+)+)$")
_RE_TEXTREL_TAG = re.compile(r"^\s*0x[0-9a-fA-F]+\s+\(TEXTREL\)(?:\s|$)")
_RE_FLAGS_TEXTREL = re.compile(r"^\s*0x[0-9a-fA-F]+\s+\(FLAGS\)\s+.*\bTEXTREL\b")

RHEL9_MAX_GLIBC = (2, 34)
RHEL9_MAX_GLIBCXX = (3, 4, 29)
STDCXX_TARGET_GLIBC = (2, 17)
STDCXX_TARGET_GLIBCXX = (3, 4, 19)


def _version_tuple(text: str) -> tuple[int, ...]:
    return tuple(int(part) for part in text.split("."))


def _version_str(ver: tuple[int, ...]) -> str:
    return ".".join(str(part) for part in ver)


def _is_elf_file(path: Path) -> bool:
    try:
        with path.open("rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def _run_readelf(path: Path) -> str:
    env = dict(os.environ)
    env["LC_ALL"] = "C"
    return subprocess.check_output(
        ["readelf", "-W", "-d", "-l", "-V", str(path)],
        env=env,
        text=True,
        stderr=subprocess.STDOUT,
    )


def _inspect_elf_compat(
    rel_path: str,
    readelf_text: str,
    *,
    max_glibc: tuple[int, ...] = RHEL9_MAX_GLIBC,
    max_glibcxx: tuple[int, ...] = RHEL9_MAX_GLIBCXX,
    target_glibc: tuple[int, ...] = STDCXX_TARGET_GLIBC,
    target_glibcxx: tuple[int, ...] = STDCXX_TARGET_GLIBCXX,
) -> tuple[list[str], list[str]]:
    """Inspect combined `readelf -W -d -l -V` output for RHEL 9 ELF compat.

    Returns (errors, warnings).
    """
    errors: list[str] = []
    warnings: list[str] = []
    in_verneed = False
    seen_glibc: set[tuple[int, ...]] = set()
    seen_glibcxx: set[tuple[int, ...]] = set()
    saw_dt_relr = False
    saw_textrel = False
    saw_rwe_stack = False

    for line in readelf_text.splitlines():
        if line.startswith("Version needs section"):
            in_verneed = True
            continue
        if in_verneed and (
            line.startswith("Version ")
            or line.startswith("Dynamic section")
            or line.startswith("Program Headers:")
            or line.startswith("Symbol table")
        ):
            in_verneed = False

        if _RE_TEXTREL_TAG.search(line) or _RE_FLAGS_TEXTREL.search(line):
            saw_textrel = True

        stripped = line.lstrip()
        if stripped.startswith("GNU_STACK"):
            # readelf -W -l columns: Type Offset VirtAddr PhysAddr FileSiz MemSiz Flg Align
            # Flags can be "RW", "RWE", "R E", etc. right before Align (last token).
            parts = stripped.split()
            if len(parts) >= 8:
                flags = "".join(parts[6:-1])
                if "E" in flags:
                    saw_rwe_stack = True

        if in_verneed:
            m = _RE_VERNEED_NAME.search(line)
            if m:
                ver_name = m.group(1)
                if ver_name == "GLIBC_ABI_DT_RELR":
                    saw_dt_relr = True
                    continue
                gm = _RE_GLIBC_VER.match(ver_name)
                if gm:
                    seen_glibc.add(_version_tuple(gm.group(1)))
                    continue
                xm = _RE_GLIBCXX_VER.match(ver_name)
                if xm:
                    seen_glibcxx.add(_version_tuple(xm.group(1)))
                    continue

    if saw_dt_relr:
        errors.append(f"{rel_path}: requires GLIBC_ABI_DT_RELR (unsupported on RHEL 9 glibc 2.34)")
    if saw_textrel:
        errors.append(f"{rel_path}: contains TEXTREL (blocked by SELinux execmod on RHEL 9)")
    if saw_rwe_stack:
        errors.append(f"{rel_path}: executable GNU_STACK (RWE; blocked by SELinux execstack on RHEL 9)")

    for gv in sorted(seen_glibc):
        if gv > max_glibc:
            errors.append(f"{rel_path}: requires GLIBC_{_version_str(gv)} > max GLIBC_{_version_str(max_glibc)}")
        elif gv > target_glibc:
            warnings.append(f"{rel_path}: requires GLIBC_{_version_str(gv)} > target GLIBC_{_version_str(target_glibc)}")

    for xv in sorted(seen_glibcxx):
        if xv > max_glibcxx:
            errors.append(f"{rel_path}: requires GLIBCXX_{_version_str(xv)} > max GLIBCXX_{_version_str(max_glibcxx)}")
        elif xv > target_glibcxx:
            warnings.append(f"{rel_path}: requires GLIBCXX_{_version_str(xv)} > target GLIBCXX_{_version_str(target_glibcxx)}")

    return errors, warnings


def assert_linux_elf_compat(
    tree: Path,
    *,
    max_glibc: tuple[int, ...] = RHEL9_MAX_GLIBC,
    max_glibcxx: tuple[int, ...] = RHEL9_MAX_GLIBCXX,
    target_glibc: tuple[int, ...] = STDCXX_TARGET_GLIBC,
    target_glibcxx: tuple[int, ...] = STDCXX_TARGET_GLIBCXX,
    require_swrast: bool = True,
    readelf_runner=_run_readelf,
) -> None:
    """Assert every ELF binary/.so in a staged Linux tree satisfies the RHEL 9
    ABI/security floor (GLIBC <= 2.34, GLIBCXX <= 3.4.29, no GLIBC_ABI_DT_RELR,
    no TEXTREL, no RWE GNU_STACK) and that bundled lavapipe/ + llvmpipe/ exist."""
    root = v._juggler_root(tree) if (tree / "firefox" / "firefox").is_file() else tree
    elf_files = sorted(
        p for p in root.rglob("*")
        if p.is_file() and not p.is_symlink() and _is_elf_file(p)
    )
    if not elf_files:
        raise v.ValidationError(f"no ELF binaries found in {root}")

    errors: list[str] = []
    warnings: list[str] = []

    for elf_path in elf_files:
        rel = elf_path.relative_to(root).as_posix()
        try:
            output = readelf_runner(elf_path)
        except (OSError, subprocess.CalledProcessError) as exc:
            errors.append(f"{rel}: readelf failed: {exc}")
            continue
        file_errors, file_warnings = _inspect_elf_compat(
            rel,
            output,
            max_glibc=max_glibc,
            max_glibcxx=max_glibcxx,
            target_glibc=target_glibc,
            target_glibcxx=target_glibcxx,
        )
        errors.extend(file_errors)
        warnings.extend(file_warnings)

    if require_swrast:
        lavapipe_dir = root / "lavapipe"
        if not (lavapipe_dir / "libvulkan_lvp.so").is_file():
            errors.append("missing bundled lavapipe/libvulkan_lvp.so")
        llvmpipe_dir = root / "llvmpipe"
        for lib in ("libEGL.so.1", "libGLESv2.so.2"):
            if not (llvmpipe_dir / lib).is_file():
                errors.append(f"missing bundled llvmpipe/{lib}")
        if not llvmpipe_dir.is_dir() or not any(llvmpipe_dir.glob("libgallium-*.so")):
            errors.append("missing bundled llvmpipe/libgallium-*.so")

    for warn in warnings:
        print(f"    WARNING: {warn}")
    if errors:
        raise v.ValidationError("Linux ELF compatibility failed: " + "; ".join(errors))
    print(
        f"    checked {len(elf_files)} ELF files: GLIBC <= {_version_str(max_glibc)}, "
        f"GLIBCXX <= {_version_str(max_glibcxx)}, no DT_RELR/TEXTREL/RWE stack"
        + (", lavapipe + llvmpipe present" if require_swrast else "")
    )

def assert_toolchain_is_retail(tree: Path) -> None:
    """toolchain_parity.py: compiler versions and code-generation options of
    the retail of the same version, or a declared reason."""
    platform, version, undeclared, stale = toolchain_parity.judge(tree)
    problems = ["%s: %s" % kv for kv in undeclared.items()]
    problems += ["declared but no longer different: %s" % k for k in stale]
    if problems:
        raise v.ValidationError("compiled unlike the retail %s %s: %s"
                                % (version, platform, "; ".join(problems)))
    print("    compiled like the retail %s %s, declared exceptions aside" % (version, platform))


def gates_for(tree: Path) -> list:
    out = [v.assert_juggler_provenance, v.assert_page_surface_is_stock,
           assert_toolchain_is_retail, v.assert_updater_is_retails, v.check_no_leaks_tree]
    platform = stock_parity.platform_of(v._juggler_root(tree))
    if platform.startswith("win"):
        out.append(v.assert_windows_runtime_is_shipped)
    elif platform.startswith("linux"):
        out.append(assert_linux_elf_compat)
    return out


def main(argv) -> int:
    if len(argv) != 2:
        print("usage: release_gates.py <staged tree>")
        return 2
    tree = Path(argv[1])
    refused = []
    for gate in gates_for(tree):
        print(f"== {gate.__name__}")
        try:
            gate(tree)
        except v.ValidationError as exc:
            refused.append(gate.__name__)
            print(f"   REFUSED: {exc}")
    print(f"release gates: {len(refused)} refused" + (f": {refused}" if refused else ""))
    return 1 if refused else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
