#!/usr/bin/env python3
"""Standalone release packager for DCS Datalink Bridge (OvGME ZIP + Windows .msi)."""
from __future__ import annotations
import argparse, ctypes, hashlib, json, os, re, shutil, subprocess, tempfile, uuid, zipfile
from ctypes import wintypes
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[1]
VERSION_RE = re.compile(r"^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(?:-rc([1-9][0-9]*))?$")
_HOOK_VERSION_RE = re.compile(r'(local BRIDGE_VERSION = ")([^"]*)(")')
_COL_RE = re.compile(r"`(\w+)`\s+(?:CHAR|LONGCHAR|SHORT|LONG|OBJECT)")
_FIXED_ZIP_DATE_TIME = (2026, 1, 1, 0, 0, 0)
_DLL_REL = "Mods/tech/DCS_Datalink_Bridge/bin/DatalinkBridge.dll"
_HOOK_REL = "Scripts/Hooks/DatalinkBridge-hook.lua"
UPGRADE_CODE = "{8D47C9A1-5F2E-4B61-9C3D-7A1E2F4B8D90}"
_GUID_NS = uuid.UUID("9f3f8b22-4d30-4c9a-9f6b-2c4e6b0c8a11")
_CMP_GUIDS = (
    "{A21B8C40-3E51-4F7A-B102-9D4E5F6A7B01}", "{A21B8C40-3E51-4F7A-B102-9D4E5F6A7B02}",
    "{A21B8C40-3E51-4F7A-B102-9D4E5F6A7B03}", "{A21B8C40-3E51-4F7A-B102-9D4E5F6A7B04}",
)
_REG_KEY_PATH, _CAB_STREAM_NAME = r"Software\Hextopia\DCS Datalink Bridge", "bridge.cab"
_MAKECAB_EXE, _MSI_DLL_PATH = Path(r"C:\Windows\System32\makecab.exe"), Path(r"C:\Windows\System32\msi.dll")
_MSIHANDLE, _MSIDBOPEN_CREATEDIRECT, _ERROR_SUCCESS = ctypes.c_uint32, ctypes.c_void_p(4), 0
_VT_I2, _VT_I4, _VT_LPSTR = 2, 3, 30
_T = {"C": "CHAR", "LC": "LONGCHAR", "S": "SHORT", "L": "LONG", "O": "OBJECT"}

def _ddl(spec: str, pk: str) -> str:
    cols = []
    for tok in spec.split(","):
        nm, ty, *flags = tok.split()
        ty_sql = _T[ty] if ty in _T else (f"{_T[ty[:2]]}({ty[2:]})" if ty[:2] in _T and ty[2:].isdigit() else f"{_T[ty[0]]}({ty[1:]})")
        fx = " ".join({"N": "NOT NULL", "Z": "LOCALIZABLE"}[f] for f in flags)
        cols.append(f"`{nm}` {ty_sql}" + (f" {fx}" if fx else ""))
    return ", ".join(cols) + " PRIMARY KEY " + ", ".join(f"`{k}`" for k in pk.split())

_TABLE_DDL: tuple[tuple[str, str], ...] = tuple((n, _ddl(s, p)) for n, s, p in (
    ("Property", "Property C72 N,Value LC N Z", "Property"),
    ("Directory", "Directory C72 N,Directory_Parent C72,DefaultDir C255 N Z", "Directory"),
    ("Component", "Component C72 N,ComponentId C38,Directory_ C72 N,Attributes S N,Condition C255,KeyPath C72", "Component"),
    ("Feature", "Feature C38 N,Feature_Parent C38,Title C64 Z,Description C255 Z,Display S,Level S N,Directory_ C72,Attributes S N", "Feature"),
    ("FeatureComponents", "Feature_ C38 N,Component_ C72 N", "Feature_ Component_"),
    ("File", "File C72 N,Component_ C72 N,FileName C255 N Z,FileSize L N,Version C72,Language C20,Attributes S,Sequence L N", "File"),
    ("Media", "DiskId S N,LastSequence L N,DiskPrompt C64 Z,Cabinet C255,VolumeLabel C32,Source C72", "DiskId"),
    ("Registry", "Registry C72 N,Root S N,Key C255 N Z,Name C255 Z,Value LC Z,Component_ C72 N", "Registry"),
    ("RemoveFile", "FileKey C72 N,Component_ C72 N,FileName C255 Z,DirProperty C72 N,InstallMode S N", "FileKey"),
    ("Signature", "Signature C72 N,FileName C255 N,MinVersion C20,MaxVersion C20,MinSize L,MaxSize L,MinDate L,MaxDate L,Languages C255", "Signature"),
    ("RegLocator", "Signature_ C72 N,Root S N,Key C255 N,Name C255,Type S", "Signature_"),
    ("AppSearch", "Property C72 N,Signature_ C72 N", "Property Signature_"),
    ("Upgrade", "UpgradeCode C38 N,VersionMin C20,VersionMax C20,Language C255,Attributes L N,Remove C255,ActionProperty C72 N",
     "UpgradeCode VersionMin VersionMax Language Attributes"),
    ("Binary", "Name C72 N,Data O N", "Name"),
    ("CustomAction", "Action C72 N,Type S N,Source C72,Target C255", "Action"),
    ("InstallExecuteSequence", "Action C72 N,Condition C255,Sequence S", "Action"),
    ("InstallUISequence", "Action C72 N,Condition C255,Sequence S", "Action"),
    ("TextStyle", "TextStyle C72 N,FaceName C32 N,Size S N,Color L,StyleBits S", "TextStyle"),
    ("UIText", "Key C72 N,Text C255 Z", "Key"),
    ("ActionText", "Action C72 N,Description C255 Z,Template C255 Z", "Action"),
    ("Error", "Error S N,Message LC Z", "Error"),
    ("Dialog", "Dialog C72 N,HCentering S N,VCentering S N,Width S N,Height S N,Attributes L,Title C128 Z,Control_First C50 N,Control_Default C50,Control_Cancel C50", "Dialog"),
    ("Control", "Dialog_ C72 N,Control C50 N,Type C20 N,X S N,Y S N,Width S N,Height S N,Attributes L,Property C50,Text LC Z,Control_Next C50,Help C50", "Dialog_ Control"),
    ("ControlEvent", "Dialog_ C72 N,Control_ C50 N,Event C50 N,Argument C255 N,Condition C255,Ordering S", "Dialog_ Control_ Event Argument Condition"),
))
_SCHEMA: dict[str, tuple[str, ...]] = {n: tuple(_COL_RE.findall(d)) for n, d in _TABLE_DDL}
_SCHEMA["_Streams"] = ("Name", "Data")

def _sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest().upper()

def _msi_guid(name: str) -> str:
    return "{" + str(uuid.uuid5(_GUID_NS, name)).upper() + "}"

def _msi_numeric_version(tag: str) -> str:
    parts = tag.strip().lstrip("v").split("-", 1)[0].split(".")
    if len(parts) != 3 or not all(p.isdigit() for p in parts):
        raise ValueError(f"Cannot convert version tag {tag!r} to numeric MSI ProductVersion")
    return ".".join(str(int(p)) for p in parts)

def _load_msi() -> ctypes.WinDLL:
    msi = ctypes.WinDLL(str(_MSI_DLL_PATH))
    h, u, i, s, p, ph = (_MSIHANDLE, wintypes.UINT, ctypes.c_int, wintypes.LPCWSTR,
                         ctypes.c_void_p, ctypes.POINTER(_MSIHANDLE))
    for name, args, ret in (
        ("MsiCloseHandle", [h], u), ("MsiOpenDatabaseW", [s, p, ph], u), ("MsiDatabaseCommit", [h], u),
        ("MsiDatabaseOpenViewW", [h, s, ph], u), ("MsiViewExecute", [h, h], u), ("MsiViewClose", [h], u),
        ("MsiCreateRecord", [u], h), ("MsiRecordSetStringW", [h, u, s], u),
        ("MsiRecordSetInteger", [h, u, i], u), ("MsiRecordSetStreamW", [h, u, s], u),
        ("MsiGetSummaryInformationW", [h, s, u, ph], u),
        ("MsiSummaryInfoSetPropertyW", [h, u, u, i, p, s], u), ("MsiSummaryInfoPersist", [h], u),
    ):
        fn = getattr(msi, name)
        fn.argtypes, fn.restype = args, ret
    return msi

def _check_msi(rc: int, ctx: str) -> None:
    if rc != _ERROR_SUCCESS:
        raise RuntimeError(f"MSI API error {rc} during {ctx}")

def _exec_sql(msi: ctypes.WinDLL, db: _MSIHANDLE, sql: str) -> None:
    view = _MSIHANDLE(0)
    _check_msi(msi.MsiDatabaseOpenViewW(db, sql, ctypes.byref(view)), f"OpenView({sql})")
    try:
        _check_msi(msi.MsiViewExecute(view, _MSIHANDLE(0)), f"Execute({sql})")
    finally:
        msi.MsiViewClose(view); msi.MsiCloseHandle(view)

def _insert_rows(msi: ctypes.WinDLL, db: _MSIHANDLE, table: str, rows: list[tuple[Any, ...]]) -> None:
    if not rows:
        return
    cols = _SCHEMA[table]
    sql = f"INSERT INTO `{table}` ({', '.join(f'`{c}`' for c in cols)}) VALUES ({', '.join('?' for _ in cols)})"
    view = _MSIHANDLE(0)
    _check_msi(msi.MsiDatabaseOpenViewW(db, sql, ctypes.byref(view)), f"OpenView({table})")
    try:
        for row in rows:
            rec = msi.MsiCreateRecord(len(cols))
            if not rec:
                raise RuntimeError(f"MsiCreateRecord failed for table {table}")
            try:
                for idx, val in enumerate(row, start=1):
                    if val is None:
                        continue
                    col = f"{table}.{cols[idx - 1]}"
                    if isinstance(val, tuple) and len(val) == 2 and val[0] == "stream":
                        _check_msi(msi.MsiRecordSetStreamW(rec, idx, str(val[1])), f"SetStream({col})")
                    elif isinstance(val, int):
                        _check_msi(msi.MsiRecordSetInteger(rec, idx, val), f"SetInt({col})")
                    else:
                        _check_msi(msi.MsiRecordSetStringW(rec, idx, str(val)), f"SetStr({col})")
                _check_msi(msi.MsiViewExecute(view, rec), f"Insert({table})")
            finally:
                msi.MsiCloseHandle(rec)
    finally:
        msi.MsiViewClose(view); msi.MsiCloseHandle(view)

def _build_cab(entries: list[tuple[str, Path]], out_cab: Path, work_dir: Path) -> None:
    ddf = "\n".join([
        ".OPTION EXPLICIT", f'.Set CabinetNameTemplate="{out_cab.name}"',
        f'.Set DiskDirectory1="{out_cab.parent}"',
        ".Set Cabinet=on", ".Set Compress=on", ".Set CompressionType=MSZIP",
        ".Set UniqueFiles=off", ".Set MaxDiskSize=0", ".Set FolderSizeThreshold=0",
        *[f'"{src}" "{key}"' for key, src in entries],
    ]) + "\n"
    ddf_path = work_dir / "bridge.ddf"
    ddf_path.write_text(ddf, encoding="ascii")
    proc = subprocess.run([str(_MAKECAB_EXE), "/V1", "/F", str(ddf_path)],
                          cwd=str(work_dir), capture_output=True, text=True, check=False)
    if proc.returncode != 0 or not out_cab.is_file():
        raise RuntimeError(f"makecab.exe failed (rc={proc.returncode}): {proc.stdout}\n{proc.stderr}")

def _populate_ui(msi: ctypes.WinDLL, db: _MSIHANDLE, version: str) -> None:
    title = f"DCS Datalink Bridge {version} Setup"
    dialogs, controls, events = [], [], []
    btn = lambda d, n, x, y, w, h, l, nx: (d, n, "PushButton", x, y, w, h, 3, None, l, nx, None)
    txt = lambda d, n, x, y, w, h, l: (d, n, "Text", x, y, w, h, 3, None, l, None, None)
    def wiz(n, h, ban, fst, df, cn, body, attrs=3):
        dialogs.append((n, 50, 50, 370, h, attrs, title, fst, df, cn))
        controls.extend([
            txt(n, "Banner", 20, 16, 330, 24, f"{{\\DlgTitleFont}}{ban}"),
            (n, "BannerLine", "Line", 0, 46, 370, 2, 1, None, None, None, None),
            (n, "BottomLine", "Line", 0, h - 38, 370, 2, 1, None, None, None, None), *body])
    wiz("WelcomeDlg", 220, f"Welcome to DCS Datalink Bridge {version}", "Next", "Next", "Cancel", [
        txt("WelcomeDlg", "Desc", 20, 60, 330, 95,
            "{\\DlgFont8}Installs the native C++20 Link-16 <-> SADL (BACN) RF bridge into DCS "
            "Saved Games.\r\n\r\nHost / Singleplayer / Dedicated Server only. Remote clients "
            "install nothing. DCS bin-mt\\ and stock scripts are never modified."),
        btn("WelcomeDlg", "Next", 232, 190, 60, 20, "&Next >", "Cancel"),
        btn("WelcomeDlg", "Cancel", 300, 190, 60, 20, "Cancel", "Next")])
    wiz("InstallDirDlg", 220, "Select DCS Saved Games Folder", "PathEdit", "Next", "Cancel", [
        txt("InstallDirDlg", "Desc", 20, 58, 330, 40,
            "{\\DlgFont8}Choose your DCS Saved Games folder (DCS.openbeta, DCS, or server -w). "
            "Do NOT select the main DCS World installation directory."),
        txt("InstallDirDlg", "PathLabel", 20, 108, 250, 16, "{\\DlgFontBold8}Destination Folder:"),
        ("InstallDirDlg", "PathEdit", "Edit", 20, 126, 268, 20, 7, "INSTALLDIR", None, "Browse", None),
        btn("InstallDirDlg", "Browse", 294, 126, 60, 20, "&Browse...", "Back"),
        txt("InstallDirDlg", "Note", 20, 152, 330, 24,
            "{\\DlgFont8}Installs Mods\\tech\\DCS_Datalink_Bridge\\bin\\DatalinkBridge.dll and "
            "Scripts\\Hooks\\DatalinkBridge-hook.lua"),
        btn("InstallDirDlg", "Back", 168, 190, 60, 20, "< &Back", "Next"),
        btn("InstallDirDlg", "Next", 232, 190, 60, 20, "&Install", "Cancel"),
        btn("InstallDirDlg", "Cancel", 300, 190, 60, 20, "Cancel", "PathEdit")])
    wiz("MaintenanceDlg", 190, "Modify or Remove DCS Datalink Bridge", "Remove", "Remove", "Cancel", [
        txt("MaintenanceDlg", "Desc", 20, 60, 330, 50,
            f"{{\\DlgFont8}}DCS Datalink Bridge {version} is installed at:\r\n[INSTALLDIR]"),
        btn("MaintenanceDlg", "Repair", 110, 118, 72, 22, "&Repair", "Remove"),
        btn("MaintenanceDlg", "Remove", 192, 118, 72, 22, "Re&move", "Cancel"),
        btn("MaintenanceDlg", "Cancel", 300, 160, 60, 20, "Cancel", "Repair")])
    wiz("ProgressDlg", 170, "Installing DCS Datalink Bridge...", "Cancel", None, "Cancel", [
        txt("ProgressDlg", "Status", 20, 68, 330, 20,
            "{\\DlgFont8}Please wait while Setup updates your DCS Saved Games folder."),
        ("ProgressDlg", "ProgressBar", "ProgressBar", 20, 96, 330, 14, 65537,
         None, "Progress done", None, None),
        btn("ProgressDlg", "Cancel", 300, 140, 60, 20, "Cancel", "Cancel")], attrs=1)
    for d, h, ban, desc, res in (
        ("ExitDlg", 190, "DCS Datalink Bridge Setup Complete",
         "Installed to: [INSTALLDIR]\r\n\r\nRestart DCS World if running. Tag any AI unit with BACN "
         "in the Mission Editor to activate bridging.\r\nUninstall via Windows Settings > Apps.", "Return"),
        ("FatalError", 170, "Setup Ended Prematurely",
         "Setup ended because of an error. No changes were made to DCS.", "Exit"),
        ("UserExit", 170, "Setup Cancelled", "Setup was interrupted before completion.", "Exit"),
    ):
        wiz(d, h, ban, "Finish", "Finish", "Finish", [
            txt(d, "Desc", 20, 60, 330, 82 if d == "ExitDlg" else 60, f"{{\\DlgFont8}}{desc}"),
            btn(d, "Finish", 300, h - 30, 60, 20, "&Finish", "Finish")])
        events.append((d, "Finish", "EndDialog", res, "1", 1))
    dialogs.extend([
        ("InvalidDirDlg", 50, 50, 320, 130, 3, f"{title} — Invalid Folder", "OK", "OK", "OK"),
        ("CancelDlg", 50, 50, 260, 95, 3, title, "No", "No", "No"),
        ("ErrorDlg", 50, 50, 290, 120, 65539, title, "ErrorText", "O", "C")])
    controls.extend([
        txt("InvalidDirDlg", "ErrText", 18, 18, 284, 68, "{\\DlgFont8}[INSTALLDIR_ERR]"),
        btn("InvalidDirDlg", "OK", 130, 96, 60, 20, "OK", "OK"),
        txt("CancelDlg", "Text", 18, 18, 224, 34, "{\\DlgFont8}Cancel DCS Datalink Bridge Setup?"),
        btn("CancelDlg", "Yes", 64, 62, 60, 20, "&Yes", "No"),
        btn("CancelDlg", "No", 136, 62, 60, 20, "&No", "Yes"),
        txt("ErrorDlg", "ErrorText", 14, 14, 262, 68, "Information text")])
    err_btns = (("Y", "&Yes", "ErrorYes", 12), ("N", "&No", "ErrorNo", 52),
                ("A", "&Abort", "ErrorAbort", 92), ("C", "&Cancel", "ErrorCancel", 132),
                ("I", "&Ignore", "ErrorIgnore", 172), ("O", "&OK", "ErrorOk", 212),
                ("R", "&Retry", "ErrorRetry", 252))
    for i, (bid, lbl, res, x) in enumerate(err_btns):
        controls.append(btn("ErrorDlg", bid, x, 90, 36, 18, lbl, err_btns[(i + 1) % 7][0]))
        events.append(("ErrorDlg", bid, "EndDialog", res, "1", 1))
    events.extend([
        ("WelcomeDlg", "Next", "NewDialog", "InstallDirDlg", "1", 1),
        ("WelcomeDlg", "Cancel", "SpawnDialog", "CancelDlg", "1", 1),
        ("InstallDirDlg", "Back", "NewDialog", "WelcomeDlg", "1", 1),
        ("InstallDirDlg", "Browse", "DoAction", "CA_BrowseSavedGames", "1", 1),
        ("InstallDirDlg", "Browse", "[INSTALLDIR]", "[BROWSED_INSTALLDIR]", 'BROWSED_INSTALLDIR<>""', 2),
        ("InstallDirDlg", "Next", "DoAction", "CA_ValidateInstallDirUI", "1", 1),
        ("InstallDirDlg", "Next", "SpawnDialog", "InvalidDirDlg", 'INSTALLDIR_VALID="0"', 2),
        ("InstallDirDlg", "Next", "EndDialog", "Return", 'INSTALLDIR_VALID="1"', 3),
        ("InstallDirDlg", "Cancel", "SpawnDialog", "CancelDlg", "1", 1),
        ("InvalidDirDlg", "OK", "EndDialog", "Return", "1", 1),
        ("MaintenanceDlg", "Repair", "[REINSTALL]", "ALL", "1", 1),
        ("MaintenanceDlg", "Repair", "EndDialog", "Return", "1", 2),
        ("MaintenanceDlg", "Remove", "[REMOVE]", "ALL", "1", 1),
        ("MaintenanceDlg", "Remove", "EndDialog", "Return", "1", 2),
        ("MaintenanceDlg", "Cancel", "SpawnDialog", "CancelDlg", "1", 1),
        ("ProgressDlg", "Cancel", "SpawnDialog", "CancelDlg", "1", 1),
        ("CancelDlg", "Yes", "EndDialog", "Exit", "1", 1),
        ("CancelDlg", "No", "EndDialog", "Return", "1", 1)])
    for tbl, rows in (
        ("TextStyle", [("DlgFont8", "Segoe UI", 9, None, 0), ("DlgFontBold8", "Segoe UI", 9, None, 1),
                       ("DlgTitleFont", "Segoe UI", 12, None, 1)]),
        ("UIText", [("bytes", "bytes"), ("GB", "GB"), ("KB", "KB"), ("MB", "MB"), ("AbsentPath", ""),
                    ("TimeRemaining", "Time remaining: {[1] min }{[2] sec}")]),
        ("ActionText", [("InstallFiles", "Copying files", "File: [1], Folder: [9]"),
                        ("RemoveFiles", "Removing files", "File: [1]"),
                        ("WriteRegistryValues", "Recording metadata", "Key: [1], Name: [2]"),
                        ("RemoveRegistryValues", "Removing metadata", "Key: [1], Name: [2]"),
                        ("CA_DetectSavedGames", "Detecting DCS Saved Games folder", ""),
                        ("CA_ValidateInstallDirExec", "Validating DCS Saved Games folder", "")]),
        ("Error", [(0, "{{Fatal error: }}"), (1, "{{Error [1]. }}"), (2, "Warning [1]. "),
                   (1603, "Installation stopped: [2]"), (25000, "[2]")]),
        ("Dialog", dialogs), ("Control", controls), ("ControlEvent", events),
    ):
        _insert_rows(msi, db, tbl, rows)

def build_release_msi(*, version: str, dll_path: Path, hook_path: Path, readme_path: Path,
                      version_txt_path: Path, ca_dll_path: Path, out_msi_path: Path) -> Path:
    inputs = (dll_path, hook_path, readme_path, version_txt_path, ca_dll_path)
    for p in inputs:
        if not Path(p).is_file(): raise FileNotFoundError(f"Missing MSI input file: {p}")
    for tool in (_MAKECAB_EXE, _MSI_DLL_PATH):
        if not tool.is_file(): raise FileNotFoundError(f"Required system tool not found: {tool}")
    num_ver, hsh = _msi_numeric_version(version), hashlib.sha256()
    for p in inputs: hsh.update(Path(p).read_bytes())
    prod_code, pkg_code = _msi_guid(f"product:{version}"), _msi_guid(f"package:{version}:{hsh.hexdigest()}")
    out_msi_path = Path(out_msi_path).resolve()
    out_msi_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_msi = out_msi_path.with_suffix(".msi.tmp")
    tmp_msi.unlink(missing_ok=True)
    cmps = [("CmpBridgeDll", _CMP_GUIDS[0], "DirBridgeBin", 256, None, "FileBridgeDll"),
            ("CmpBridgeHook", _CMP_GUIDS[1], "DirHooks", 256, None, "FileBridgeHook"),
            ("CmpBridgeDocs", _CMP_GUIDS[2], "DirBridgeRoot", 256, None, "FileBridgeReadme"),
            ("CmpBridgeRegistry", _CMP_GUIDS[3], "INSTALLDIR", 260, None, "RegInstallDir")]
    seq_pre = [("FindRelatedProducts", None, 200), ("CA_BlockDowngrade", "NEWERVERSIONDETECTED", 250),
               ("AppSearch", None, 400), ("LaunchConditions", None, 500),
               ("CA_DetectSavedGames", None, 700), ("CostInitialize", None, 800),
               ("FileCost", None, 900), ("CostFinalize", None, 1000)]
    msi = _load_msi()
    try:
        with tempfile.TemporaryDirectory(prefix="dcs_msi_") as tmp:
            work = Path(tmp); cab = work / _CAB_STREAM_NAME
            _build_cab([("FileBridgeDll", Path(dll_path).resolve()), ("FileBridgeHook", Path(hook_path).resolve()),
                        ("FileBridgeReadme", Path(readme_path).resolve()),
                        ("FileBridgeVersion", Path(version_txt_path).resolve())], cab, work)
            db = _MSIHANDLE(0)
            _check_msi(msi.MsiOpenDatabaseW(str(tmp_msi), _MSIDBOPEN_CREATEDIRECT, ctypes.byref(db)), "OpenDB")
            try:
                for name, ddl in _TABLE_DDL: _exec_sql(msi, db, f"CREATE TABLE `{name}` ({ddl})")
                for tbl, rows in (
                    ("Property", [
                        ("ProductCode", prod_code), ("ProductLanguage", "1033"), ("Manufacturer", "Hextopia"),
                        ("ProductName", "DCS Datalink Bridge"), ("ProductVersion", num_ver),
                        ("UpgradeCode", UPGRADE_CODE), ("BRIDGE_DISPLAY_VERSION", version), ("ARPNOMODIFY", "1"),
                        ("ARPCOMMENTS", "Host/server-only Link-16 <-> SADL RF bridge for DCS 2.9."),
                        ("ARPURLINFOABOUT", "https://github.com/Hextopia/DCS-Datalink-Bridge"),
                        ("DefaultUIFont", "DlgFont8"), ("ErrorDialog", "ErrorDlg"),
                        ("INSTALLDIR_VALID", "0"), ("MSIINSTALLPERUSER", "1"), ("REINSTALLMODE", "amus"),
                        ("SecureCustomProperties", "INSTALLDIR;PREVINSTALLDIR;OLDVERSIONDETECTED;NEWERVERSIONDETECTED")]),
                    ("Directory", [
                        ("TARGETDIR", None, "SourceDir"), ("INSTALLDIR", "TARGETDIR", "."),
                        ("DirMods", "INSTALLDIR", "Mods"), ("DirModsTech", "DirMods", "tech"),
                        ("DirBridgeRoot", "DirModsTech", "DCS_DLB|DCS_Datalink_Bridge"),
                        ("DirBridgeBin", "DirBridgeRoot", "bin"),
                        ("DirScripts", "INSTALLDIR", "Scripts"), ("DirHooks", "DirScripts", "Hooks")]),
                    ("Component", cmps),
                    ("Feature", [("MainFeature", None, "DCS Datalink Bridge", "Core DLL, hook, docs.", 1, 1, "INSTALLDIR", 0)]),
                    ("FeatureComponents", [("MainFeature", c[0]) for c in cmps]),
                    ("File", [
                        ("FileBridgeDll", "CmpBridgeDll", "DLBRIDGE.DLL|DatalinkBridge.dll", Path(dll_path).stat().st_size, None, None, 512, 1),
                        ("FileBridgeHook", "CmpBridgeHook", "DLBHOOK.LUA|DatalinkBridge-hook.lua", Path(hook_path).stat().st_size, None, None, 512, 2),
                        ("FileBridgeReadme", "CmpBridgeDocs", "README.MD|README.md", Path(readme_path).stat().st_size, None, None, 512, 3),
                        ("FileBridgeVersion", "CmpBridgeDocs", "VERSION.TXT|VERSION.txt", Path(version_txt_path).stat().st_size, None, None, 512, 4)]),
                    ("Media", [(1, 4, None, f"#{_CAB_STREAM_NAME}", None, None)]),
                    ("Registry", [
                        ("RegInstallDir", 1, _REG_KEY_PATH, "InstallDir", "[INSTALLDIR]", "CmpBridgeRegistry"),
                        ("RegVersion", 1, _REG_KEY_PATH, "Version", "[BRIDGE_DISPLAY_VERSION]", "CmpBridgeRegistry")]),
                    ("RemoveFile", [("RmBridgeBin", "CmpBridgeDll", None, "DirBridgeBin", 2),
                                    ("RmBridgeRoot", "CmpBridgeDocs", None, "DirBridgeRoot", 2)]),
                    ("RegLocator", [("LocPrevInstallDir", 1, _REG_KEY_PATH, "InstallDir", 18)]),
                    ("AppSearch", [("PREVINSTALLDIR", "LocPrevInstallDir")]),
                    ("Upgrade", [(UPGRADE_CODE, "0.0.0", num_ver, None, 768, None, "OLDVERSIONDETECTED"),
                                 (UPGRADE_CODE, num_ver, None, None, 2, None, "NEWERVERSIONDETECTED")]),
                    ("Binary", [("MsiCaDll", ("stream", str(Path(ca_dll_path).resolve())))]),
                    ("_Streams", [(_CAB_STREAM_NAME, ("stream", str(cab)))]),
                    ("CustomAction", [
                        ("CA_BlockDowngrade", 19, None, "Newer DCS Datalink Bridge already installed."),
                        ("CA_DetectSavedGames", 1, "MsiCaDll", "DetectDcsSavedGames"),
                        ("CA_BrowseSavedGames", 1, "MsiCaDll", "BrowseDcsSavedGames"),
                        ("CA_ValidateInstallDirUI", 1, "MsiCaDll", "ValidateDcsInstallDirUI"),
                        ("CA_ValidateInstallDirExec", 1, "MsiCaDll", "ValidateDcsInstallDirExec")]),
                    ("InstallExecuteSequence", [
                        *seq_pre, ("CA_ValidateInstallDirExec", "(NOT Installed AND NOT REMOVE) OR REINSTALL", 1050),
                        ("InstallValidate", None, 1400), ("InstallInitialize", None, 1500), ("RemoveExistingProducts", None, 1525),
                        ("ProcessComponents", None, 1600), ("UnpublishFeatures", None, 1800), ("RemoveRegistryValues", None, 2600),
                        ("RemoveFiles", None, 3500), ("RemoveFolders", None, 3600), ("CreateFolders", None, 3700),
                        ("InstallFiles", None, 4000), ("WriteRegistryValues", None, 5000), ("RegisterUser", None, 6000),
                        ("RegisterProduct", None, 6100), ("PublishFeatures", None, 6300), ("PublishProduct", None, 6400),
                        ("InstallFinalize", None, 6600)]),
                    ("InstallUISequence", [
                        *seq_pre, ("WelcomeDlg", "NOT Installed", 1230), ("MaintenanceDlg", "Installed AND NOT PATCH", 1240),
                        ("ProgressDlg", None, 1280), ("ExecuteAction", None, 1300),
                        ("ExitDlg", None, -1), ("FatalError", None, -3), ("UserExit", None, -2)]),
                ):
                    _insert_rows(msi, db, tbl, rows)
                _populate_ui(msi, db, version)
                si = _MSIHANDLE(0)
                _check_msi(msi.MsiGetSummaryInformationW(db, None, 16, ctypes.byref(si)), "GetSummaryInfo")
                try:
                    for pid, vt, iv, sv in (
                        (1, _VT_I2, 1252, None), (2, _VT_LPSTR, 0, "Installation Database"),
                        (3, _VT_LPSTR, 0, f"DCS Datalink Bridge {version}"), (4, _VT_LPSTR, 0, "Hextopia"),
                        (5, _VT_LPSTR, 0, "DCS,Link-16,SADL,BACN,Installer"),
                        (6, _VT_LPSTR, 0, "Host/server-only Link-16 <-> SADL RF bridge for DCS 2.9."),
                        (7, _VT_LPSTR, 0, "x64;1033"), (9, _VT_LPSTR, 0, pkg_code), (14, _VT_I4, 500, None),
                        (15, _VT_I4, 10, None), (18, _VT_LPSTR, 0, "DCS Datalink Bridge Installer"), (19, _VT_I4, 2, None),
                    ):
                        _check_msi(msi.MsiSummaryInfoSetPropertyW(si, pid, vt, iv, None, sv), f"Sum({pid})")
                    _check_msi(msi.MsiSummaryInfoPersist(si), "SummaryInfoPersist")
                finally: msi.MsiCloseHandle(si)
                _check_msi(msi.MsiDatabaseCommit(db), "DatabaseCommit")
            finally: msi.MsiCloseHandle(db)
        os.replace(tmp_msi, out_msi_path)
    finally: tmp_msi.unlink(missing_ok=True)
    return out_msi_path

def _render_release_readme(version: str, pkg: str) -> str:
    return (f"# DCS Datalink Bridge ({version}) — Install Guide\n\n"
            "Native C++20 Link-16 <-> SADL (**BACN**) RF gateway for **DCS World 2.9 (`bin-mt` Win64)**.\n"
            "**Host / Singleplayer / Dedicated Server only** — remote clients install nothing.\n\n"
            f"## Install\n\n### Option A — Windows `.msi`\nRun **`{pkg}.msi`** or: `msiexec /i {pkg}.msi /qn`\n\n"
            f"### Option B — OvGME\nPoint Root at Saved Games `DCS*`, drop **`{pkg}.zip`** in Mods, enable.\n\n"
            f"### Option C — Manual\nCopy `Mods/` and `Scripts/` from `{pkg}/` into Saved Games.\n")
def _render_ovgme_readme(version: str) -> str:
    return (f"DCS Datalink Bridge ({version})\nNative C++20 Link-16 <-> SADL (BACN) RF gateway.\n"
            "Host / SP / Dedicated Server only. Install into Saved Games\\DCS* only.\n")
def _write_ovgme_zip(payload: dict[str, Path], zip_path: Path, pkg: str, version: str) -> None:
    tmp_zip, root = zip_path.with_suffix(zip_path.suffix + ".tmp"), f"{pkg}/"
    try:
        with zipfile.ZipFile(tmp_zip, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            def put(arc: str, data: bytes, is_dir: bool = False) -> None:
                info = zipfile.ZipInfo(filename=arc, date_time=_FIXED_ZIP_DATE_TIME)
                info.compress_type = zipfile.ZIP_STORED if is_dir else zipfile.ZIP_DEFLATED
                info.external_attr = ((0o40755 << 16) | 0x10) if is_dir else (0o100644 << 16)
                zf.writestr(info, data)
            put(root, b"", True)
            for rel, src in sorted(payload.items()): put(root + rel, src.read_bytes())
            put("README.md", _render_release_readme(version, pkg).encode("utf-8"))
            put("VERSION.txt", f"{version.lstrip('v')}\n".encode("utf-8"))
            put("README.txt", _render_ovgme_readme(version).encode("utf-8"))
        tmp_zip.replace(zip_path)
    finally: tmp_zip.unlink(missing_ok=True)
def _find_built_dll(build_dir: Path, name: str) -> Path:
    for c in (build_dir / name, build_dir / "Release" / name):
        if c.is_file(): return c
    raise FileNotFoundError(f"Built DLL not found: {name} under {build_dir}")
def build_release(repo_root: Path, *, build_dir: Path, no_build: bool, overwrite: bool) -> dict[str, str]:
    version = (repo_root / "VERSION").read_text(encoding="utf-8").strip()
    if not VERSION_RE.fullmatch(version): raise ValueError(f"Invalid VERSION {version!r}")
    hook_path = repo_root / "Scripts" / "Hooks" / "DatalinkBridge-hook.lua"
    m = _HOOK_VERSION_RE.search(hook_path.read_text(encoding="utf-8"))
    if not m or m.group(2) != version:
        raise RuntimeError(f"Hook BRIDGE_VERSION ({m.group(2) if m else '<missing>'}) != VERSION ({version})")
    if not no_build:
        gen = os.environ.get("CMAKE_GENERATOR", "Visual Studio 17 2022")
        subprocess.run(["cmake", "-S", str(repo_root), "-B", str(build_dir), "-G", gen, "-A", "x64"], check=True)
        subprocess.run(["cmake", "--build", str(build_dir), "--config", "Release"], check=True)
    dll_path = _find_built_dll(build_dir, "DatalinkBridge.dll")
    ca_dll_path = _find_built_dll(build_dir, "DatalinkBridgeMsiCA.dll")
    pkg, dist = f"DCS_Datalink_Bridge_{version}", repo_root / "dist"
    pkg_dir, zip_path, msi_path = dist / pkg, dist / f"{pkg}.zip", dist / f"{pkg}.msi"
    if not overwrite and any(p.exists() for p in (pkg_dir, zip_path, msi_path)):
        raise FileExistsError(f"Release '{pkg}' exists in {dist}. Bump VERSION or pass --overwrite.")
    if pkg_dir.exists(): shutil.rmtree(pkg_dir)
    payload = {_DLL_REL: dll_path, _HOOK_REL: hook_path}
    for rel, src in payload.items():
        (pkg_dir / rel).parent.mkdir(parents=True, exist_ok=True); shutil.copy2(src, pkg_dir / rel)
    readme, ver_txt = pkg_dir / "README.md", pkg_dir / "VERSION.txt"
    readme.write_text(_render_release_readme(version, pkg), encoding="utf-8")
    ver_txt.write_text(f"{version}\n", encoding="utf-8")
    _write_ovgme_zip(payload, zip_path, pkg, version)
    build_release_msi(version=version, dll_path=dll_path, hook_path=hook_path, readme_path=readme,
                      version_txt_path=ver_txt, ca_dll_path=ca_dll_path, out_msi_path=msi_path)
    return {"version": version, "package_name": pkg, "zip_path": str(zip_path), "msi_path": str(msi_path),
            "dll_sha256": _sha256(dll_path), "hook_sha256": _sha256(hook_path),
            "zip_sha256": _sha256(zip_path), "msi_sha256": _sha256(msi_path)}
def main() -> int:
    p = argparse.ArgumentParser(description="Build DCS Datalink Bridge OvGME ZIP and Windows .msi.")
    p.add_argument("--build-dir", default=str(REPO_ROOT / "build"))
    p.add_argument("--no-build", action="store_true", help="Package already-built Release DLLs")
    p.add_argument("--overwrite", action="store_true", help="Overwrite existing dist/ package")
    a = p.parse_args()
    print(json.dumps(build_release(REPO_ROOT, build_dir=Path(a.build_dir),
                                   no_build=a.no_build, overwrite=a.overwrite), indent=2))
    return 0
if __name__ == "__main__": raise SystemExit(main())
