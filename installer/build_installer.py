#!/usr/bin/env python3
"""Standalone release packager for DCS Datalink Bridge (OvGME ZIP + Windows .msi)."""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import zipfile

REPO_ROOT = Path(__file__).resolve().parents[1]
if str(REPO_ROOT / "installer") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "installer"))

import msi_builder  # noqa: E402

VERSION_RE = re.compile(r"^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(?:-rc([1-9][0-9]*))?$")
_HOOK_VERSION_RE = re.compile(r'(local BRIDGE_VERSION = ")([^"]*)(")')
_FIXED_ZIP_DATE_TIME = (2026, 1, 1, 0, 0, 0)


def _read_version(repo_root: Path) -> str:
    version = (repo_root / "VERSION").read_text(encoding="utf-8").strip()
    if not VERSION_RE.fullmatch(version):
        raise ValueError(f"Invalid VERSION {version!r} (expected vMAJOR.MINOR.PATCH or vMAJOR.MINOR.PATCH-rcN)")
    return version


def _verify_hook_version(hook_path: Path, expected: str) -> None:
    match = _HOOK_VERSION_RE.search(hook_path.read_text(encoding="utf-8"))
    if not match or match.group(2) != expected:
        found = match.group(2) if match else "<missing>"
        raise RuntimeError(f"Hook BRIDGE_VERSION ({found}) does not match VERSION ({expected})")


def _sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest().upper()


def _render_release_readme(version: str, package_name: str) -> str:
    return f"""# DCS Datalink Bridge ({version}) — Install Guide

Native C++20 Link-16 <-> SADL (**BACN**) RF gateway for **DCS World 2.9 (`bin-mt` Win64)** bridging F-16C / F/A-18C and A-10C / A-10C II aircraft with authentic `wRadio.dll` RF line-of-sight and terrain masking. **Host / Singleplayer / Dedicated Server only** — remote multiplayer clients do **not** need to install anything.

## Install

### Option A — Windows `.msi` Installer (Recommended)
Run **`{package_name}.msi`** (per-user, no admin required), or install silently:
```powershell
msiexec /i {package_name}.msi /qn
```

### Option B — OvGME (Mod Manager)
1. Point OvGME's **Root folder** at your DCS **Saved Games** folder (`DCS`, `DCS.openbeta`, or your server `-w` profile).
2. Drop **`{package_name}.zip`** (unextracted) into your OvGME **Mods folder**.
3. Refresh OvGME and enable **`{package_name}`**.

### Option C — Manual Drag & Drop
Extract `{package_name}.zip` and copy `Mods/` and `Scripts/` from `{package_name}/` into your DCS Saved Games folder.
"""


def _render_ovgme_readme(version: str) -> str:
    return (
        f"DCS Datalink Bridge ({version})\n"
        "Native C++20 Link-16 <-> SADL (BACN) RF gateway for DCS World 2.9 bin-mt.\n"
        "Host / Singleplayer / Dedicated Server only. Install into Saved Games\\DCS*.\n"
        "Do NOT install into the main DCS World installation directory.\n"
    )


def _write_ovgme_zip(src_dir: Path, zip_path: Path, package_name: str, version: str) -> None:
    tmp_zip = zip_path.with_suffix(zip_path.suffix + ".tmp")
    root_prefix = f"{package_name}/"
    payload_files = sorted(
        p for p in src_dir.rglob("*")
        if p.is_file() and p.relative_to(src_dir).as_posix() not in ("README.md", "VERSION.txt", "README.txt")
    )
    numeric_version = version.lstrip("v")
    try:
        with zipfile.ZipFile(tmp_zip, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            dir_info = zipfile.ZipInfo(filename=root_prefix, date_time=_FIXED_ZIP_DATE_TIME)
            dir_info.external_attr = (0o40755 << 16) | 0x10
            zf.writestr(dir_info, b"")
            for file_path in payload_files:
                arcname = root_prefix + file_path.relative_to(src_dir).as_posix()
                info = zipfile.ZipInfo(filename=arcname, date_time=_FIXED_ZIP_DATE_TIME)
                info.compress_type = zipfile.ZIP_DEFLATED
                info.external_attr = 0o100644 << 16
                zf.writestr(info, file_path.read_bytes())
            for meta_name, meta_body in (
                ("README.md", _render_release_readme(version, package_name)),
                ("VERSION.txt", f"{numeric_version}\n"),
                ("README.txt", _render_ovgme_readme(version)),
            ):
                info = zipfile.ZipInfo(filename=meta_name, date_time=_FIXED_ZIP_DATE_TIME)
                info.compress_type = zipfile.ZIP_DEFLATED
                info.external_attr = 0o100644 << 16
                zf.writestr(info, meta_body.encode("utf-8"))
        tmp_zip.replace(zip_path)
    finally:
        tmp_zip.unlink(missing_ok=True)


def _find_built_dll(build_dir: Path, name: str) -> Path:
    for candidate in (build_dir / name, build_dir / "Release" / name):
        if candidate.is_file():
            return candidate
    raise FileNotFoundError(f"Built DLL not found: {name} under {build_dir}")


def build_release(repo_root: Path, *, build_dir: Path, no_build: bool, overwrite: bool) -> dict[str, str]:
    version = _read_version(repo_root)
    hook_path = repo_root / "Scripts" / "Hooks" / "DatalinkBridge-hook.lua"
    _verify_hook_version(hook_path, version)

    if not no_build:
        subprocess.run(
            ["cmake", "-S", str(repo_root), "-B", str(build_dir), "-G", "Visual Studio 17 2022", "-A", "x64"],
            check=True,
        )
        subprocess.run(
            ["cmake", "--build", str(build_dir), "--config", "Release"],
            check=True,
        )

    dll_path = _find_built_dll(build_dir, "DatalinkBridge.dll")
    ca_dll_path = _find_built_dll(build_dir, "DatalinkBridgeMsiCA.dll")
    package_name = f"DCS_Datalink_Bridge_{version}"
    dist_dir = repo_root / "dist"
    pkg_dir = dist_dir / package_name
    zip_path = dist_dir / f"{package_name}.zip"
    msi_path = dist_dir / f"{package_name}.msi"

    if not overwrite and any(p.exists() for p in (pkg_dir, zip_path, msi_path)):
        raise FileExistsError(
            f"Release package '{package_name}' already exists in {dist_dir}. Bump VERSION or pass --overwrite."
        )

    if pkg_dir.exists():
        shutil.rmtree(pkg_dir)
    dist_dir.mkdir(parents=True, exist_ok=True)
    (pkg_dir / "Mods" / "tech" / "DCS_Datalink_Bridge" / "bin").mkdir(parents=True, exist_ok=True)
    (pkg_dir / "Scripts" / "Hooks").mkdir(parents=True, exist_ok=True)

    shutil.copy2(dll_path, pkg_dir / "Mods" / "tech" / "DCS_Datalink_Bridge" / "bin" / "DatalinkBridge.dll")
    shutil.copy2(hook_path, pkg_dir / "Scripts" / "Hooks" / "DatalinkBridge-hook.lua")
    readme_text = _render_release_readme(version, package_name)
    readme_path = pkg_dir / "README.md"
    version_txt_path = pkg_dir / "VERSION.txt"
    readme_path.write_text(readme_text, encoding="utf-8")
    version_txt_path.write_text(f"{version}\n", encoding="utf-8")

    _write_ovgme_zip(pkg_dir, zip_path, package_name, version)
    msi_builder.build_release_msi(
        version=version,
        dll_path=dll_path,
        hook_path=hook_path,
        readme_path=readme_path,
        version_txt_path=version_txt_path,
        ca_dll_path=ca_dll_path,
        out_msi_path=msi_path,
    )

    return {
        "version": version,
        "package_name": package_name,
        "zip_path": str(zip_path),
        "msi_path": str(msi_path),
        "dll_sha256": _sha256_file(dll_path),
        "hook_sha256": _sha256_file(hook_path),
        "zip_sha256": _sha256_file(zip_path),
        "msi_sha256": _sha256_file(msi_path),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Build DCS Datalink Bridge OvGME ZIP and Windows .msi installer.")
    parser.add_argument("--build-dir", default=str(REPO_ROOT / "build"))
    parser.add_argument("--no-build", action="store_true", help="Package already-built Release DLLs")
    parser.add_argument("--overwrite", action="store_true", help="Overwrite existing dist/ package for current VERSION")
    args = parser.parse_args()
    result = build_release(
        REPO_ROOT,
        build_dir=Path(args.build_dir),
        no_build=args.no_build,
        overwrite=args.overwrite,
    )
    print(json.dumps(result, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
