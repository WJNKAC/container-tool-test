#!/usr/bin/env python3
"""Curated upstream LTP differential conformance harness for janux.

Clean-room implementation using only the Python 3 standard library:
  - Downloads and SHA-256-verifies a pinned upstream LTP release tarball (or reuses LTP_SRC).
  - Performs a minimal partial build: lib/ (libltp.a), required libs/*, and only the
    exact testcase directories referenced in ltp.manifest, caching binaries under
    build/ltp-cache/<tag>-<arch>/.
  - Runs each unmodified LTP ELF natively on the host and inside janux (auto-mounting
    host dynamic libraries on both NixOS and Ubuntu/Debian merged-/usr layouts).
  - Classifies LTP exit-code bitmaps strictly and renders a 5-state differential verdict
    (SKIP_ENV, PASS, EXPECTED_XFAIL, NEW_PASS, REGRESSION) to stdout and $GITHUB_STEP_SUMMARY.
"""

from __future__ import annotations

import argparse
import dataclasses
import hashlib
import json
import os
import platform
import pwd
import grp
import re
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request
from pathlib import Path
from typing import Iterable

LTP_TAG = "20260930"
LTP_TARBALL_NAME = f"ltp-full-{LTP_TAG}.tar.xz"
LTP_TARBALL_URL = (
    f"https://github.com/linux-test-project/ltp/releases/download/{LTP_TAG}/{LTP_TARBALL_NAME}"
)
LTP_TARBALL_SHA256 = (
    "b9837481134fa6eabce91c2fba57d96695f81360468f83e11e6982584ad4d29d"
)

VALID_MODES = frozenset({"nofakeroot", "fakeroot", "overlay", "robind", "ro-root"})
VALID_XFAIL_KINDS = frozenset(
    {"tfail", "tbrok", "tconf", "sigsegv", "signal", "timeout"}
)

# LTP exit-code bitmask (include/tst_res_flags.h)
LTP_TPASS = 0
LTP_TFAIL = 1
LTP_TBROK = 2
LTP_TWARN = 4
LTP_TINFO = 16
LTP_TCONF = 32
LTP_VALID_MASK = LTP_TFAIL | LTP_TBROK | LTP_TWARN | LTP_TINFO | LTP_TCONF

EXIT_TIMEOUT = 124
EXIT_SIGSEGV = 139  # 128 + 11
EXIT_SIGSYS = 159   # 128 + 31

EROFS_PATTERNS = ("EROFS", "Read-only file system")


@dataclasses.dataclass(frozen=True)
class ManifestEntry:
    case: str
    mode: str
    expect: str
    reason: str
    lineno: int = 0


@dataclasses.dataclass(frozen=True)
class RunOutput:
    exit_code: int
    classification: str
    stdout: str
    stderr: str
    duration_ms: int
    timed_out: bool = False


@dataclasses.dataclass(frozen=True)
class CaseResult:
    entry: ManifestEntry
    native: RunOutput | None
    janux: RunOutput
    verdict: str
    detail: str
    ro_mutated: bool = False


def normalize_exit_code(returncode: int) -> int:
    """Convert subprocess returncode (negative signal -> 128+sig) to shell-style code."""
    if returncode < 0:
        return 128 + (-returncode)
    return returncode


def classify_exit_code(returncode: int, timed_out: bool = False) -> str:
    """Classify an LTP/process exit code into a strict outcome category.

    Categories:
      - 'timeout': timed_out or exit code 124
      - 'sigsys':  SIGSYS (159 / -31) — NEVER allowed to downgrade an xfail
      - 'sigsegv': SIGSEGV (139 / -11)
      - 'signal':  any other fatal signal (>= 128)
      - 'tpass':   TPASS (0) or warning/info-only bitmap without failure/break/conf
      - 'tfail':   LTP bitmap with TFAIL (bit 0) set
      - 'tbrok':   LTP bitmap with TBROK (bit 1) set, or non-LTP harness error (64..127)
      - 'tconf':   LTP bitmap with TCONF (bit 5) set and neither TFAIL nor TBROK
    """
    if timed_out:
        return "timeout"
    rc = normalize_exit_code(returncode)
    if rc == EXIT_TIMEOUT:
        return "timeout"
    if rc == EXIT_SIGSYS:
        return "sigsys"
    if rc == EXIT_SIGSEGV:
        return "sigsegv"
    if rc >= 128:
        return "signal"
    if rc == LTP_TPASS:
        return "tpass"
    if 1 <= rc <= 63 and (rc & ~LTP_VALID_MASK) == 0:
        if rc & LTP_TFAIL:
            return "tfail"
        if rc & LTP_TBROK:
            return "tbrok"
        if rc & LTP_TCONF:
            return "tconf"
        return "tpass"
    return "tbrok"


def parse_manifest(text: str, source: str = "ltp.manifest") -> list[ManifestEntry]:
    """Parse pipe-delimited manifest lines: `case | mode | expect | reason`."""
    entries: list[ManifestEntry] = []
    seen: set[tuple[str, str]] = set()
    for lineno, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = [p.strip() for p in line.split("|")]
        if len(parts) != 4:
            raise ValueError(
                f"{source}:{lineno}: expected 4 pipe-separated fields "
                f"(case | mode | expect | reason), got {len(parts)}: {raw!r}"
            )
        case, mode, expect, reason = parts
        if not case or not re.match(r"^[A-Za-z0-9_.-]+$", case):
            raise ValueError(f"{source}:{lineno}: invalid case name {case!r}")
        if mode not in VALID_MODES:
            raise ValueError(
                f"{source}:{lineno}: invalid mode {mode!r} "
                f"(expected one of {sorted(VALID_MODES)})"
            )
        if expect == "pass":
            pass
        elif expect.startswith("xfail:"):
            raw_kinds = expect.split(":", 1)[1]
            kinds = [k.strip() for k in raw_kinds.split(",")]
            if not kinds or any(not k for k in kinds):
                raise ValueError(
                    f"{source}:{lineno}: empty xfail kind in {expect!r}"
                )
            if "sigsys" in kinds:
                raise ValueError(
                    f"{source}:{lineno}: xfail:sigsys is forbidden "
                    "(SIGSYS is always a REGRESSION)"
                )
            invalid = [k for k in kinds if k not in VALID_XFAIL_KINDS]
            if invalid:
                raise ValueError(
                    f"{source}:{lineno}: invalid xfail kind {invalid[0]!r} "
                    f"(expected one of {sorted(VALID_XFAIL_KINDS)})"
                )
            if len(set(kinds)) != len(kinds):
                raise ValueError(
                    f"{source}:{lineno}: duplicate xfail kind in {expect!r}"
                )
            if not reason:
                raise ValueError(
                    f"{source}:{lineno}: {expect} requires a non-empty 1-line root-cause reason"
                )
        else:
            raise ValueError(
                f"{source}:{lineno}: invalid expect {expect!r} "
                "(expected 'pass' or 'xfail:<kind>')"
            )
        key = (case, mode)
        if key in seen:
            raise ValueError(f"{source}:{lineno}: duplicate (case, mode) entry {key}")
        seen.add(key)
        entries.append(
            ManifestEntry(
                case=case, mode=mode, expect=expect, reason=reason, lineno=lineno
            )
        )
    return entries


def has_erofs_message(stdout: str, stderr: str) -> bool:
    combined = f"{stdout}\n{stderr}"
    return any(tok in combined for tok in EROFS_PATTERNS)


def evaluate_verdict(
    mode: str,
    expect: str,
    native_cls: str | None,
    janux_cls: str,
    *,
    ro_mutated: bool = False,
    ro_erofs: bool = False,
) -> tuple[str, str]:
    """Compute 5-state differential verdict: SKIP_ENV, PASS, EXPECTED_XFAIL, NEW_PASS, REGRESSION."""
    # Hard safety invariants that can NEVER be masked by xfail or SKIP_ENV:
    if janux_cls == "sigsys":
        return (
            "REGRESSION",
            f"janux died with SIGSYS (159) — seccomp trap leak (expect={expect})",
        )
    if ro_mutated:
        return (
            "REGRESSION",
            f"host read-only tree mutated during mode={mode}",
        )

    is_xfail = expect.startswith("xfail:")
    xfail_kinds = (
        frozenset(k.strip() for k in expect.split(":", 1)[1].split(",") if k.strip())
        if is_xfail
        else frozenset()
    )

    # Read-only containment negative modes: expect mutating case to be denied with EROFS
    # without crashing and with zero mutation to the host read-only tree.
    if mode in ("robind", "ro-root"):
        if native_cls == "tconf" and janux_cls == "tconf":
            return ("SKIP_ENV", "both native and janux returned TCONF")
        ro_blocked = janux_cls in ("tbrok", "tfail") and ro_erofs
        if not is_xfail:
            if ro_blocked:
                return ("PASS", f"write blocked with EROFS ({janux_cls}), RO tree untouched")
            if janux_cls == "tpass":
                return ("REGRESSION", "mutating case returned TPASS on read-only mount")
            return (
                "REGRESSION",
                f"expected EROFS denial on RO mount, got janux={janux_cls} (erofs={ro_erofs})",
            )
        if ro_blocked:
            return ("NEW_PASS", f"expected {expect} but RO write was cleanly blocked")
        if janux_cls in xfail_kinds:
            return ("EXPECTED_XFAIL", f"matched {expect}")
        return (
            "REGRESSION",
            f"expected {expect}, got janux={janux_cls}",
        )

    # Standard differential modes: nofakeroot, fakeroot, overlay
    if mode in ("nofakeroot", "overlay"):
        if native_cls == "tconf":
            return ("SKIP_ENV", f"native returned TCONF (janux={janux_cls})")
    elif mode == "fakeroot":
        if native_cls == "tconf" and janux_cls == "tconf":
            return ("SKIP_ENV", "both native and janux(fakeroot) returned TCONF")

    if not is_xfail:
        if janux_cls == "tpass":
            if native_cls in (None, "tpass", "tconf"):
                return ("PASS", "janux=tpass")
            return ("PASS", f"janux=tpass (native={native_cls})")
        return (
            "REGRESSION",
            f"expected pass, got janux={janux_cls} (native={native_cls})",
        )

    # expect == xfail:<kind>[,<kind>...]
    if janux_cls == "tpass":
        return ("NEW_PASS", f"expected {expect}, but janux now passes (tpass)")
    if janux_cls in xfail_kinds:
        return ("EXPECTED_XFAIL", f"matched {expect}")
    return (
        "REGRESSION",
        f"expected {expect}, degraded/changed to janux={janux_cls} (native={native_cls})",
    )


def tail_lines(text: str, max_lines: int = 20) -> str:
    """Return the last `max_lines` lines of text, trimmed cleanly."""
    lines = text.splitlines()
    if len(lines) <= max_lines:
        return "\n".join(lines)
    omitted = len(lines) - max_lines
    return f"... ({omitted} earlier line(s) omitted)\n" + "\n".join(lines[-max_lines:])


def format_markdown_summary(
    results: list[CaseResult],
    *,
    ltp_tag: str,
    arch: str,
    elapsed_sec: float,
    build_sec: float = 0.0,
    max_log_lines: int = 20,
) -> str:
    """Render a compact 1-screen Markdown summary, expanding logs ONLY for REGRESSION."""
    counts = {
        "PASS": 0,
        "EXPECTED_XFAIL": 0,
        "SKIP_ENV": 0,
        "NEW_PASS": 0,
        "REGRESSION": 0,
    }
    by_mode: dict[str, dict[str, int]] = {}
    for r in results:
        counts[r.verdict] = counts.get(r.verdict, 0) + 1
        m = by_mode.setdefault(
            r.entry.mode,
            {k: 0 for k in counts},
        )
        m[r.verdict] += 1

    status_badge = "PASS" if counts["REGRESSION"] == 0 else "FAIL"
    lines: list[str] = [
        f"## Janux Upstream LTP Conformance ({status_badge})",
        "",
        (
            f"- **LTP**: `{ltp_tag}` | **Arch**: `{arch}` | **Total**: `{len(results)}` | "
            f"**Build**: `{build_sec:.1f}s` | **Run**: `{elapsed_sec:.1f}s`"
        ),
        (
            f"- **Verdicts**: PASS=`{counts['PASS']}` | "
            f"EXPECTED_XFAIL=`{counts['EXPECTED_XFAIL']}` | "
            f"SKIP_ENV=`{counts['SKIP_ENV']}` | "
            f"NEW_PASS=`{counts['NEW_PASS']}` | "
            f"REGRESSION=`{counts['REGRESSION']}`"
        ),
        "",
        "| Mode | Total | PASS | EXPECTED_XFAIL | SKIP_ENV | NEW_PASS | REGRESSION |",
        "| :--- | ---: | ---: | ---: | ---: | ---: | ---: |",
    ]
    for mode in ("nofakeroot", "fakeroot", "overlay", "robind", "ro-root"):
        if mode not in by_mode:
            continue
        m = by_mode[mode]
        tot = sum(m.values())
        lines.append(
            f"| `{mode}` | {tot} | {m['PASS']} | {m['EXPECTED_XFAIL']} | "
            f"{m['SKIP_ENV']} | {m['NEW_PASS']} | {m['REGRESSION']} |"
        )

    new_passes = [r for r in results if r.verdict == "NEW_PASS"]
    if new_passes:
        lines.extend(["", "### NEW_PASS (promote to `pass` in `ltp.manifest`)", ""])
        for r in new_passes:
            lines.append(
                f"- `{r.entry.case}` (`{r.entry.mode}`): was `{r.entry.expect}` -> now `tpass`"
            )

    regressions = [r for r in results if r.verdict == "REGRESSION"]
    if regressions:
        lines.extend(["", "### REGRESSION Details (last 20 lines)", ""])
        for r in regressions:
            nat_desc = (
                f"rc={r.native.exit_code} ({r.native.classification})"
                if r.native is not None
                else "n/a"
            )
            jx_desc = f"rc={r.janux.exit_code} ({r.janux.classification})"
            lines.append(
                f"#### `{r.entry.case}` (`{r.entry.mode}`) — {r.detail}"
            )
            lines.append(
                f"- Expect: `{r.entry.expect}` | Native: `{nat_desc}` | Janux: `{jx_desc}`"
            )
            if r.native is not None:
                nat_log = (r.native.stdout + "\n" + r.native.stderr).strip()
                lines.append("")
                lines.append("Native tail:")
                lines.append("```text")
                lines.append(tail_lines(nat_log, max_log_lines) or "(empty)")
                lines.append("```")
            jx_log = (r.janux.stdout + "\n" + r.janux.stderr).strip()
            lines.append("")
            lines.append("Janux tail:")
            lines.append("```text")
            lines.append(tail_lines(jx_log, max_log_lines) or "(empty)")
            lines.append("```")
            lines.append("")

    return "\n".join(lines).rstrip() + "\n"


# ---------------------------------------------------------------------------
# Filesystem snapshot (for :ro bind, --ro-root, and overlay lowerdir checks)
# ---------------------------------------------------------------------------

def snapshot_tree(root: Path) -> list[tuple[str, str, int, int, int, str]]:
    """Capture deterministic metadata+content snapshot of every entry under `root`."""
    entries: list[tuple[str, str, int, int, int, str]] = []
    root = root.resolve()
    for dirpath, dirnames, filenames in os.walk(root, followlinks=False):
        dirnames.sort()
        filenames.sort()
        base = Path(dirpath)
        for name in dirnames + filenames:
            p = base / name
            rel = str(p.relative_to(root))
            st = os.lstat(p)
            mode = stat.S_IMODE(st.st_mode)
            if stat.S_ISLNK(st.st_mode):
                kind = "lnk"
                digest = os.readlink(p)
                size = 0
            elif stat.S_ISDIR(st.st_mode):
                kind = "dir"
                digest = ""
                size = 0
            elif stat.S_ISREG(st.st_mode):
                kind = "reg"
                digest = hashlib.sha256(p.read_bytes()).hexdigest()
                size = st.st_size
            else:
                kind = "other"
                digest = ""
                size = st.st_size
            # Directory mtime can reflect sub-entry checks only on mutation; record all mtimes.
            entries.append((rel, kind, mode, size, st.st_mtime_ns, digest))
    entries.sort()
    return entries


# ---------------------------------------------------------------------------
# Upstream LTP download, SHA-256 verification, and partial build cache
# ---------------------------------------------------------------------------

def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def ensure_ltp_tarball(cache_root: Path) -> Path:
    cache_root.mkdir(parents=True, exist_ok=True)
    tarball = cache_root / LTP_TARBALL_NAME
    if tarball.is_file():
        got = sha256_file(tarball)
        if got == LTP_TARBALL_SHA256:
            return tarball
        print(
            f"[ltp] cached tarball SHA-256 mismatch ({got}), re-downloading...",
            file=sys.stderr,
        )
        tarball.unlink()

    tmp_tar = tarball.with_suffix(".xz.part")
    print(f"[ltp] downloading {LTP_TARBALL_URL} ...", flush=True)
    try:
        with urllib.request.urlopen(LTP_TARBALL_URL, timeout=120) as resp:
            with tmp_tar.open("wb") as out:
                shutil.copyfileobj(resp, out)
    except Exception as exc:
        if tmp_tar.exists():
            tmp_tar.unlink()
        raise RuntimeError(f"Failed to download {LTP_TARBALL_URL}: {exc}") from exc

    got = sha256_file(tmp_tar)
    if got != LTP_TARBALL_SHA256:
        tmp_tar.unlink()
        raise RuntimeError(
            f"SHA-256 mismatch for {LTP_TARBALL_NAME}: "
            f"expected {LTP_TARBALL_SHA256}, got {got}"
        )
    tmp_tar.replace(tarball)
    print(f"[ltp] verified SHA-256 {got}", flush=True)
    return tarball


def discover_case_dirs(ltp_src: Path, cases: Iterable[str]) -> dict[str, Path]:
    """Map each requested case name to its exact syscall source directory."""
    syscalls_root = ltp_src / "testcases" / "kernel" / "syscalls"
    index: dict[str, Path] = {}
    for cfile in syscalls_root.glob("*/*.c"):
        index.setdefault(cfile.stem, cfile.parent)
    result: dict[str, Path] = {}
    missing: list[str] = []
    for case in sorted(set(cases)):
        d = index.get(case)
        if d is None:
            missing.append(case)
        else:
            result[case] = d
    if missing:
        raise RuntimeError(
            f"LTP cases not found under {syscalls_root}: {', '.join(missing)}"
        )
    return result


def discover_required_ltplibs(case_dirs: Iterable[Path]) -> list[str]:
    """Parse LTPLIBS = ... from selected syscall Makefiles."""
    libs: set[str] = set()
    for d in case_dirs:
        mf = d / "Makefile"
        if not mf.is_file():
            continue
        for line in mf.read_text(encoding="utf-8", errors="ignore").splitlines():
            m = re.match(r"^\s*LTPLIBS\s*[:+?]?=\s*(.+)$", line)
            if m:
                for tok in m.group(1).split():
                    if tok and not tok.startswith("$"):
                        libs.add(tok)
    return sorted(libs)


def is_elf_executable(path: Path) -> bool:
    if not path.is_file() or path.is_symlink():
        return False
    if not os.access(path, os.X_OK):
        return False
    try:
        with path.open("rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def compile_ovl_shim(shim_src: Path, shim_out: Path, cc: str) -> None:
    shim_out.parent.mkdir(parents=True, exist_ok=True)
    if (
        shim_out.is_file()
        and os.access(shim_out, os.X_OK)
        and shim_out.stat().st_mtime >= shim_src.stat().st_mtime
    ):
        return
    cmd = [
        cc,
        "-O2",
        "-U_FORTIFY_SOURCE",
        "-D_FORTIFY_SOURCE=3",
        "-Wall",
        "-Wextra",
        "-Werror",
        str(shim_src),
        "-o",
        str(shim_out),
    ]
    subprocess.run(cmd, check=True)


def ensure_ltp_binaries(
    *,
    repo_root: Path,
    cases: list[str],
    ovl_shim_src: Path,
    cc: str,
    ltp_src_override: Path | None,
) -> tuple[Path, float]:
    """Ensure all requested LTP binaries + helpers + ovl_shim exist in build/ltp-cache/<tag>-<arch>/bin."""
    t0 = time.monotonic()
    arch = platform.machine()
    cache_root = repo_root / "build" / "ltp-cache"
    arch_cache = cache_root / f"{LTP_TAG}-{arch}"
    bin_dir = arch_cache / "bin"
    bin_dir.mkdir(parents=True, exist_ok=True)
    meta_path = arch_cache / ".cache-meta.json"

    compile_ovl_shim(ovl_shim_src, bin_dir / "ovl_shim", cc)

    unique_cases = sorted(set(cases))
    cached_meta: dict[str, object] = {}
    if meta_path.is_file():
        try:
            cached_meta = json.loads(meta_path.read_text(encoding="utf-8"))
        except Exception:
            cached_meta = {}

    cached_dirs: dict[str, list[str]] = (
        cached_meta.get("dir_bins", {})
        if isinstance(cached_meta.get("dir_bins"), dict)
        else {}
    )
    missing_cases = [c for c in unique_cases if not is_elf_executable(bin_dir / c)]
    # Also ensure previously recorded helper binaries are still present
    for helper_list in cached_dirs.values():
        if isinstance(helper_list, list):
            for hb in helper_list:
                if not is_elf_executable(bin_dir / hb):
                    missing_cases = unique_cases
                    break

    if not missing_cases and cached_meta.get("tag") == LTP_TAG:
        return bin_dir, time.monotonic() - t0

    jobs = str(max(1, os.cpu_count() or 2))
    tmp_work: Path | None = None
    try:
        if ltp_src_override is not None:
            ltp_src = ltp_src_override.resolve()
            if not (ltp_src / "testcases" / "kernel" / "syscalls").is_dir():
                raise RuntimeError(
                    f"LTP_SRC '{ltp_src}' does not look like an LTP source tree"
                )
        else:
            tarball = ensure_ltp_tarball(cache_root)
            tmp_work = Path(tempfile.mkdtemp(prefix=f"ltp-build-{LTP_TAG}-", dir=repo_root / "build"))
            print(f"[ltp] extracting {tarball.name} ...", flush=True)
            with tarfile.open(tarball, "r:xz") as tf:
                try:
                    tf.extractall(tmp_work, filter="data")
                except TypeError:
                    tf.extractall(tmp_work)
            subdirs = [p for p in tmp_work.iterdir() if p.is_dir()]
            if len(subdirs) != 1:
                raise RuntimeError(f"Unexpected archive layout in {tarball}")
            ltp_src = subdirs[0]

        case_dirs_map = discover_case_dirs(ltp_src, missing_cases)
        cases_by_dir: dict[Path, list[str]] = {}
        for case_name, cdir in case_dirs_map.items():
            cases_by_dir.setdefault(cdir, []).append(case_name)
        target_dirs = sorted(cases_by_dir.keys())
        req_libs = discover_required_ltplibs(target_dirs)

        env = os.environ.copy()
        env["CC"] = cc

        if not (ltp_src / "configure").is_file():
            print("[ltp] generating configure (make autotools) ...", flush=True)
            subprocess.run(["make", "autotools"], cwd=ltp_src, env=env, check=True)

        if not (ltp_src / "include" / "config.h").is_file():
            print("[ltp] configuring minimal build ...", flush=True)
            res = subprocess.run(
                [
                    "./configure",
                    "CFLAGS=-O2",
                    "--without-numa",
                    "--without-tirpc",
                    "--without-python",
                    "--disable-metadata",
                ],
                cwd=ltp_src,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            if res.returncode != 0:
                print(tail_lines(res.stdout, 40), file=sys.stderr)
                raise RuntimeError("LTP ./configure failed")

        print(
            f"[ltp] building lib/ + libs/{req_libs} + {len(missing_cases)} case(s) in {len(target_dirs)} dir(s) (-j{jobs}) ...",
            flush=True,
        )
        make_targets = [ltp_src / "lib"] + [ltp_src / "libs" / lb for lb in req_libs]
        for td in make_targets:
            res = subprocess.run(
                ["make", f"-j{jobs}", "-C", str(td)],
                cwd=ltp_src,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            if res.returncode != 0:
                print(tail_lines(res.stdout, 40), file=sys.stderr)
                raise RuntimeError(f"Failed to build {td}")

        # Build ONLY the requested case binaries + *_child / *_errno helpers in each directory
        strip_bin = shutil.which("strip")
        for td in target_dirs:
            helpers = sorted(
                p.stem
                for p in td.glob("*.c")
                if p.stem.endswith("_child") or p.stem.endswith("_errno")
            )
            dir_targets = sorted(set(cases_by_dir[td]) | set(helpers))
            res = subprocess.run(
                ["make", f"-j{jobs}", "-C", str(td), *dir_targets],
                cwd=ltp_src,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            if res.returncode != 0:
                print(tail_lines(res.stdout, 40), file=sys.stderr)
                raise RuntimeError(f"Failed to build LTP targets {dir_targets} in {td.name}")
            copied: list[str] = []
            for tname in dir_targets:
                cand = td / tname
                if is_elf_executable(cand):
                    dst = bin_dir / cand.name
                    shutil.copy2(cand, dst)
                    if strip_bin:
                        subprocess.run(
                            [strip_bin, "--strip-unneeded", str(dst)],
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL,
                            check=False,
                        )
                    copied.append(cand.name)
            prev = cached_dirs.get(td.name, [])
            cached_dirs[td.name] = sorted(set(prev) | set(copied))

        still_missing = [c for c in unique_cases if not is_elf_executable(bin_dir / c)]
        if still_missing:
            raise RuntimeError(
                f"Expected LTP binaries missing after build: {', '.join(still_missing)}"
            )

        meta_path.write_text(
            json.dumps(
                {
                    "tag": LTP_TAG,
                    "arch": arch,
                    "sha256": LTP_TARBALL_SHA256,
                    "cc": cc,
                    "dir_bins": cached_dirs,
                },
                indent=2,
                sort_keys=True,
            )
            + "\n",
            encoding="utf-8",
        )
    finally:
        if tmp_work is not None and tmp_work.exists():
            shutil.rmtree(tmp_work, ignore_errors=True)

    return bin_dir, time.monotonic() - t0


# ---------------------------------------------------------------------------
# Host dynamic library auto-detection & synthetic guest rootfs construction
# ---------------------------------------------------------------------------

def detect_host_ro_mounts() -> tuple[list[tuple[str, str]], list[tuple[str, str]]]:
    """Auto-detect host library/runtime binds and merged-/usr symlinks.

    Works seamlessly on:
      - NixOS (`/nix/store` + `/bin` + `/usr` + `/lib` + `/lib64`)
      - Ubuntu / Debian merged-`/usr` (x86_64 and arm64: `/usr`, `/lib -> usr/lib`,
        `/lib64 -> usr/lib64` or real `/lib64`, `/bin -> usr/bin`)
      - Traditional FHS Linux (`/usr`, `/lib`, `/lib64`, `/bin`)

    Returns `(binds, symlinks)` where:
      - `binds` is a list of `(host_path, guest_path)` to mount `:ro`
      - `symlinks` is a list of `(guest_link_path, link_target)` to create in rootfs
    """
    binds: list[tuple[str, str]] = []
    symlinks: list[tuple[str, str]] = []

    if os.path.isdir("/nix/store"):
        binds.append(("/nix/store", "/nix/store"))

    if os.path.isdir("/usr"):
        binds.append(("/usr", "/usr"))

    for entry in ("/lib", "/lib64", "/bin", "/sbin"):
        if os.path.islink(entry):
            symlinks.append((entry, os.readlink(entry)))
        elif os.path.isdir(entry):
            binds.append((entry, entry))

    if os.path.isfile("/etc/ld.so.cache"):
        binds.append(("/etc/ld.so.cache", "/etc/ld.so.cache"))

    return binds, symlinks


def populate_minimal_etc(rootfs: Path) -> None:
    etc = rootfs / "etc"
    etc.mkdir(parents=True, exist_ok=True)
    uid = os.getuid()
    gid = os.getgid()
    try:
        uname = pwd.getpwuid(uid).pw_name
    except KeyError:
        uname = "user"
    try:
        gname = grp.getgrgid(gid).gr_name
    except KeyError:
        gname = "users"

    passwd_lines = [
        "root:x:0:0:root:/root:/bin/sh",
        "daemon:x:1:1:daemon:/usr/sbin:/bin/sh",
        "bin:x:2:2:bin:/bin:/bin/sh",
        "nobody:x:65534:65534:nobody:/nonexistent:/bin/sh",
    ]
    if uid not in (0, 1, 2, 65534):
        passwd_lines.append(f"{uname}:x:{uid}:{gid}:{uname}:/tmp:/bin/sh")
    (etc / "passwd").write_text("\n".join(passwd_lines) + "\n", encoding="utf-8")

    group_lines = [
        "root:x:0:",
        "daemon:x:1:",
        "bin:x:2:",
        "nogroup:x:65534:",
        "nobody:x:65534:",
    ]
    if gid not in (0, 1, 2, 65534):
        group_lines.append(f"{gname}:x:{gid}:")
    (etc / "group").write_text("\n".join(group_lines) + "\n", encoding="utf-8")

    (etc / "nsswitch.conf").write_text(
        "passwd: files\ngroup: files\nhosts: files\n", encoding="utf-8"
    )
    (etc / "hosts").write_text("127.0.0.1 localhost\n::1 localhost\n", encoding="utf-8")
    (etc / "os-release").write_text(
        'NAME="Oronix Janux LTP RootFS"\nID=oronix-ltp\n', encoding="utf-8"
    )


def seed_ro_fixture(ro_dir: Path) -> None:
    """Populate a deterministic read-only directory tree for RO/overlay invariants."""
    (ro_dir / "subdir").mkdir(parents=True, exist_ok=True)
    (ro_dir / "sentinel.txt").write_text("oronix-ro-sentinel\n", encoding="utf-8")
    (ro_dir / "subdir" / "nested.txt").write_text("nested-sentinel\n", encoding="utf-8")
    link = ro_dir / "link_sentinel"
    if not link.is_symlink():
        os.symlink("sentinel.txt", link)


def prepare_rootfs(
    rootfs: Path,
    bin_dir: Path,
    host_binds: list[tuple[str, str]],
    host_symlinks: list[tuple[str, str]],
) -> list[str]:
    """Create a fresh lightweight rootfs and return `-b` bind flags for janux."""
    for rel in (
        "tmp",
        "var/tmp",
        "dev/shm",
        "root",
        "etc",
        "mnt/ovl",
        "mnt/ro",
        "usr/local/bin",
        "opt/ltp/testcases",
    ):
        (rootfs / rel).mkdir(parents=True, exist_ok=True)
    os.chmod(rootfs / "tmp", 0o1777)
    os.chmod(rootfs / "var/tmp", 0o1777)
    os.chmod(rootfs / "dev/shm", 0o1777)

    populate_minimal_etc(rootfs)

    # Create host-matching mountpoint stubs and merged-/usr symlinks
    bind_args: list[str] = []
    for hpath, gpath in host_binds:
        target = rootfs / gpath.lstrip("/")
        if os.path.isdir(hpath):
            target.mkdir(parents=True, exist_ok=True)
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            if not target.exists():
                target.touch()
        bind_args.extend(["-b", f"{hpath}:{gpath}:ro"])

    for glink, ltarget in host_symlinks:
        link_path = rootfs / glink.lstrip("/")
        if not link_path.exists() and not link_path.is_symlink():
            os.symlink(ltarget, link_path)

    # Mount LTP binaries at /usr/local/bin:ro (already on janux default PATH) and link $LTPROOT/testcases/bin
    bind_args.extend(["-b", f"{bin_dir}:/usr/local/bin:ro"])
    tc_bin = rootfs / "opt/ltp/testcases/bin"
    if not tc_bin.exists() and not tc_bin.is_symlink():
        os.symlink("/usr/local/bin", tc_bin)

    # On NixOS, coreutils (cp, zcat) live in /nix/store rather than /usr/bin or /bin.
    # Expose them via /usr/local/sbin:ro (on janux's default PATH) so LTP tst_resource_copy works.
    bound_prefixes = tuple(
        gpath.rstrip("/") + "/" for _, gpath in host_binds if gpath != "/"
    )
    shim_sbin = rootfs.parent / "host_tools_sbin"
    added_tools = False
    for tool in ("cp", "zcat"):
        if os.path.isfile(f"/usr/bin/{tool}") or os.path.isfile(f"/bin/{tool}"):
            continue
        found = shutil.which(tool)
        if not found:
            continue
        real = os.path.realpath(found)
        if any(real.startswith(pref) for pref in bound_prefixes):
            shim_sbin.mkdir(parents=True, exist_ok=True)
            dst = shim_sbin / tool
            if not dst.exists() and not dst.is_symlink():
                os.symlink(real, dst)
            added_tools = True
    if added_tools:
        (rootfs / "usr/local/sbin").mkdir(parents=True, exist_ok=True)
        bind_args.extend(["-b", f"{shim_sbin}:/usr/local/sbin:ro"])

    return bind_args


def run_process(
    cmd: list[str],
    *,
    env: dict[str, str],
    cwd: Path | None,
    timeout: int,
) -> RunOutput:
    t0 = time.monotonic()
    try:
        cp = subprocess.run(
            cmd,
            env=env,
            cwd=str(cwd) if cwd is not None else None,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            errors="replace",
            timeout=timeout,
        )
        dt_ms = int((time.monotonic() - t0) * 1000)
        rc = normalize_exit_code(cp.returncode)
        return RunOutput(
            exit_code=rc,
            classification=classify_exit_code(rc, timed_out=False),
            stdout=cp.stdout,
            stderr=cp.stderr,
            duration_ms=dt_ms,
            timed_out=False,
        )
    except subprocess.TimeoutExpired as exc:
        dt_ms = int((time.monotonic() - t0) * 1000)
        out = exc.stdout.decode("utf-8", "replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err = exc.stderr.decode("utf-8", "replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        return RunOutput(
            exit_code=EXIT_TIMEOUT,
            classification="timeout",
            stdout=out,
            stderr=err + f"\n[ltp_diff] timed out after {timeout}s",
            duration_ms=dt_ms,
            timed_out=True,
        )


def execute_case(
    entry: ManifestEntry,
    *,
    janux_bin: Path,
    bin_dir: Path,
    host_binds: list[tuple[str, str]],
    host_symlinks: list[tuple[str, str]],
    work_parent: Path,
    timeout: int,
    native_cache: dict[str, RunOutput],
) -> CaseResult:
    """Execute one (case, mode) entry natively (cached per binary) and under janux."""
    case_bin = bin_dir / entry.case

    # 1. Native baseline execution (once per distinct binary across modes)
    if entry.case not in native_cache:
        nat_dir = Path(tempfile.mkdtemp(prefix=f"nat-{entry.case}-", dir=work_parent))
        nat_ltproot = nat_dir / "ltproot"
        (nat_ltproot / "testcases").mkdir(parents=True, exist_ok=True)
        os.symlink(bin_dir, nat_ltproot / "testcases" / "bin")
        nat_tmp = nat_dir / "tmp"
        nat_tmp.mkdir()
        nat_env = os.environ.copy()
        nat_env["TMPDIR"] = str(nat_tmp)
        nat_env["LTPROOT"] = str(nat_ltproot)
        nat_env["PATH"] = f"{bin_dir}:{nat_env.get('PATH', '/usr/bin:/bin')}"
        try:
            native_cache[entry.case] = run_process(
                [str(case_bin)], env=nat_env, cwd=nat_tmp, timeout=timeout
            )
        finally:
            shutil.rmtree(nat_dir, ignore_errors=True)
    native_res = native_cache[entry.case]

    # 2. Janux execution in isolated rootfs
    run_dir = Path(tempfile.mkdtemp(prefix=f"jx-{entry.case}-{entry.mode}-", dir=work_parent))
    rootfs = run_dir / "rootfs"
    rootfs.mkdir()
    ro_mutated = False
    try:
        bind_args = prepare_rootfs(rootfs, bin_dir, host_binds, host_symlinks)
        jx_cmd: list[str] = [str(janux_bin)]
        guest_cmd: list[str] = [f"/usr/local/bin/{entry.case}"]
        snap_target: Path | None = None
        snap_before: list[tuple[str, str, int, int, int, str]] | None = None

        if entry.mode == "nofakeroot":
            jx_cmd.append("--no-fake-root")
        elif entry.mode == "fakeroot":
            pass  # janux defaults to fakeroot
        elif entry.mode == "overlay":
            jx_cmd.append("--no-fake-root")
            ovl_lower = rootfs / "tmp" / "ovl_lower"
            ovl_upper = rootfs / "tmp" / "ovl_upper"
            ovl_work = rootfs / "tmp" / "ovl_work"
            ovl_lower.mkdir(parents=True, exist_ok=True)
            ovl_upper.mkdir(parents=True, exist_ok=True)
            ovl_work.mkdir(parents=True, exist_ok=True)
            seed_ro_fixture(ovl_lower)
            snap_target = ovl_lower
            snap_before = snapshot_tree(ovl_lower)
            guest_cmd = ["/usr/local/bin/ovl_shim", f"/usr/local/bin/{entry.case}"]
        elif entry.mode == "robind":
            ro_host = run_dir / "ro_host"
            ro_host.mkdir()
            seed_ro_fixture(ro_host)
            snap_target = ro_host
            snap_before = snapshot_tree(ro_host)
            # Keep default fakeroot so we prove :ro enforces EROFS even for virtual uid=0
            bind_args.extend(["-b", f"{ro_host}:/tmp:ro"])
        elif entry.mode == "ro-root":
            seed_ro_fixture(rootfs / "tmp")
            snap_target = rootfs / "tmp"
            snap_before = snapshot_tree(rootfs / "tmp")
            jx_cmd.append("--ro-root")
        else:
            raise ValueError(f"Unsupported mode: {entry.mode}")

        jx_cmd.extend(bind_args)
        jx_cmd.append(str(rootfs))
        jx_cmd.extend(guest_cmd)

        jx_env = os.environ.copy()
        jx_env["LTPROOT"] = "/opt/ltp"

        janux_res = run_process(jx_cmd, env=jx_env, cwd=None, timeout=timeout)

        if snap_target is not None and snap_before is not None:
            snap_after = snapshot_tree(snap_target)
            if snap_after != snap_before:
                ro_mutated = True
    finally:
        # Ensure chmod +w before cleanup in case a test created 0444/0555 files
        for dp, dns, fns in os.walk(run_dir, topdown=False, followlinks=False):
            pdp = Path(dp)
            for fn in fns:
                fp = pdp / fn
                if not fp.is_symlink():
                    try:
                        os.chmod(fp, 0o600)
                    except OSError:
                        pass
            for dn in dns:
                sub = pdp / dn
                if not sub.is_symlink():
                    try:
                        os.chmod(sub, 0o700)
                    except OSError:
                        pass
        shutil.rmtree(run_dir, ignore_errors=True)

    ro_erofs = has_erofs_message(janux_res.stdout, janux_res.stderr)
    verdict, detail = evaluate_verdict(
        entry.mode,
        entry.expect,
        native_res.classification,
        janux_res.classification,
        ro_mutated=ro_mutated,
        ro_erofs=ro_erofs,
    )
    return CaseResult(
        entry=entry,
        native=native_res,
        janux=janux_res,
        verdict=verdict,
        detail=detail,
        ro_mutated=ro_mutated,
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Run curated upstream LTP differential conformance tests against janux."
    )
    parser.add_argument("--repo-root", default=None, help="Repository root path.")
    parser.add_argument("--janux-bin", default=None, help="Path to host build/janux.")
    parser.add_argument("--manifest", default=None, help="Path to ltp.manifest.")
    parser.add_argument("--ovl-shim-src", default=None, help="Path to ovl_shim.c.")
    parser.add_argument("--case", default=None, help="Filter to a single LTP case name.")
    parser.add_argument("--mode", default=None, help="Filter to a single execution mode.")
    parser.add_argument("--ltp-src", default=None, help="Offline LTP source directory.")
    parser.add_argument("--cc", default=os.environ.get("CC", "gcc"), help="C compiler.")
    parser.add_argument(
        "--timeout",
        type=int,
        default=int(os.environ.get("LTP_CASE_TIMEOUT", "30")),
        help="Per-case timeout in seconds (default: 30).",
    )
    parser.add_argument(
        "--strict-new-pass",
        action="store_true",
        help="Exit non-zero if any NEW_PASS occurs.",
    )
    args = parser.parse_args(argv)

    script_dir = Path(__file__).resolve().parent
    repo_root = (
        Path(args.repo_root).resolve()
        if args.repo_root
        else script_dir.parent.parent.parent
    )
    janux_bin = (
        Path(args.janux_bin).resolve()
        if args.janux_bin
        else repo_root / "build" / "janux"
    )
    manifest_path = (
        Path(args.manifest).resolve()
        if args.manifest
        else script_dir / "ltp.manifest"
    )
    ovl_shim_src = (
        Path(args.ovl_shim_src).resolve()
        if args.ovl_shim_src
        else script_dir / "ovl_shim.c"
    )
    ltp_src_override = Path(args.ltp_src).resolve() if args.ltp_src else None

    if not janux_bin.is_file() or not os.access(janux_bin, os.X_OK):
        print(f"ERROR: janux binary not executable: {janux_bin}", file=sys.stderr)
        return 2

    entries = parse_manifest(
        manifest_path.read_text(encoding="utf-8"), source=str(manifest_path)
    )
    if args.case:
        entries = [e for e in entries if e.case == args.case]
    if args.mode:
        if args.mode not in VALID_MODES:
            print(
                f"ERROR: unknown MODE={args.mode!r} (valid: {sorted(VALID_MODES)})",
                file=sys.stderr,
            )
            return 2
        entries = [e for e in entries if e.mode == args.mode]
    if not entries:
        print(
            f"ERROR: no manifest entries match CASE={args.case!r} MODE={args.mode!r}",
            file=sys.stderr,
        )
        return 2

    bin_dir, build_sec = ensure_ltp_binaries(
        repo_root=repo_root,
        cases=[e.case for e in entries],
        ovl_shim_src=ovl_shim_src,
        cc=args.cc,
        ltp_src_override=ltp_src_override,
    )

    host_binds, host_symlinks = detect_host_ro_mounts()
    work_parent = Path(tempfile.mkdtemp(prefix="janux-ltp-run-"))
    results: list[CaseResult] = []
    native_cache: dict[str, RunOutput] = {}
    t_run = time.monotonic()

    try:
        for idx, entry in enumerate(entries, 1):
            res = execute_case(
                entry,
                janux_bin=janux_bin,
                bin_dir=bin_dir,
                host_binds=host_binds,
                host_symlinks=host_symlinks,
                work_parent=work_parent,
                timeout=args.timeout,
                native_cache=native_cache,
            )
            results.append(res)
            nat_s = (
                f"{res.native.classification}({res.native.exit_code})"
                if res.native is not None
                else "n/a"
            )
            jx_s = f"{res.janux.classification}({res.janux.exit_code})"
            print(
                f"[{idx:3d}/{len(entries):3d}] {res.verdict:<14s} "
                f"{entry.case:<16s} mode={entry.mode:<10s} "
                f"native={nat_s:<13s} janux={jx_s:<13s} ({res.janux.duration_ms}ms)",
                flush=True,
            )
    finally:
        shutil.rmtree(work_parent, ignore_errors=True)

    run_sec = time.monotonic() - t_run
    summary_md = format_markdown_summary(
        results,
        ltp_tag=LTP_TAG,
        arch=platform.machine(),
        elapsed_sec=run_sec,
        build_sec=build_sec,
    )
    print()
    print(summary_md)

    gh_summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if gh_summary:
        with open(gh_summary, "a", encoding="utf-8") as sf:
            sf.write(summary_md)

    regressions = sum(1 for r in results if r.verdict == "REGRESSION")
    new_passes = sum(1 for r in results if r.verdict == "NEW_PASS")
    if regressions > 0:
        return 1
    if args.strict_new_pass and new_passes > 0:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
