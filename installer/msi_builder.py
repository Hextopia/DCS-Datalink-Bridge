"""Zero-dependency 64-bit Windows Installer (.msi) builder via msi.dll + makecab.exe."""

from __future__ import annotations

import ctypes
from ctypes import wintypes
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
from typing import Any
import uuid

UPGRADE_CODE = "{8D47C9A1-5F2E-4B61-9C3D-7A1E2F4B8D90}"
_GUID_NAMESPACE = uuid.UUID("9f3f8b22-4d30-4c9a-9f6b-2c4e6b0c8a11")
_CMP_GUID_DLL = "{A21B8C40-3E51-4F7A-B102-9D4E5F6A7B01}"
_CMP_GUID_HOOK = "{A21B8C40-3E51-4F7A-B102-9D4E5F6A7B02}"
_CMP_GUID_DOCS = "{A21B8C40-3E51-4F7A-B102-9D4E5F6A7B03}"
_CMP_GUID_REG = "{A21B8C40-3E51-4F7A-B102-9D4E5F6A7B04}"

_REG_KEY_PATH = r"Software\Hextopia\DCS Datalink Bridge"
_CAB_STREAM_NAME = "bridge.cab"
_MAKECAB_EXE = Path(r"C:\Windows\System32\makecab.exe")
_MSI_DLL_PATH = Path(r"C:\Windows\System32\msi.dll")

# Exact Win64 MSI API constants: MSIHANDLE is 32-bit unsigned long.
_MSIHANDLE = ctypes.c_uint32
_MSIDBOPEN_READONLY = ctypes.c_void_p(0)
_MSIDBOPEN_CREATEDIRECT = ctypes.c_void_p(4)
_ERROR_SUCCESS = 0
_ERROR_NO_MORE_ITEMS = 259
_ERROR_MORE_DATA = 234
_VT_I4 = 3
_VT_LPSTR = 30

# Summary Info Property IDs
_PID_CODEPAGE = 1
_PID_TITLE = 2
_PID_SUBJECT = 3
_PID_AUTHOR = 4
_PID_KEYWORDS = 5
_PID_COMMENTS = 6
_PID_TEMPLATE = 7
_PID_REVNUMBER = 9
_PID_PAGECOUNT = 14
_PID_WORDCOUNT = 15
_PID_APPNAME = 18
_PID_SECURITY = 19


def _msi_guid(name: str) -> str:
    return "{" + str(uuid.uuid5(_GUID_NAMESPACE, name)).upper() + "}"


def _msi_numeric_version(tag: str) -> str:
    """Convert `vMAJOR.MINOR.PATCH[-rcN]` to Windows Installer numeric `MAJOR.MINOR.BUILD`."""
    clean = tag.strip().lstrip("v")
    core = clean.split("-", 1)[0]
    parts = core.split(".")
    if len(parts) != 3 or not all(p.isdigit() for p in parts):
        raise ValueError(f"Cannot convert version tag {tag!r} to numeric MSI ProductVersion")
    return f"{int(parts[0])}.{int(parts[1])}.{int(parts[2])}"


def _load_msi() -> ctypes.WinDLL:
    msi = ctypes.WinDLL(str(_MSI_DLL_PATH))
    sigs: tuple[tuple[str, list[Any], Any], ...] = (
        ("MsiCloseHandle", [_MSIHANDLE], wintypes.UINT),
        ("MsiOpenDatabaseW", [wintypes.LPCWSTR, ctypes.c_void_p, ctypes.POINTER(_MSIHANDLE)], wintypes.UINT),
        ("MsiDatabaseCommit", [_MSIHANDLE], wintypes.UINT),
        ("MsiDatabaseOpenViewW", [_MSIHANDLE, wintypes.LPCWSTR, ctypes.POINTER(_MSIHANDLE)], wintypes.UINT),
        ("MsiViewExecute", [_MSIHANDLE, _MSIHANDLE], wintypes.UINT),
        ("MsiViewFetch", [_MSIHANDLE, ctypes.POINTER(_MSIHANDLE)], wintypes.UINT),
        ("MsiViewClose", [_MSIHANDLE], wintypes.UINT),
        ("MsiCreateRecord", [wintypes.UINT], _MSIHANDLE),
        ("MsiRecordSetStringW", [_MSIHANDLE, wintypes.UINT, wintypes.LPCWSTR], wintypes.UINT),
        ("MsiRecordSetInteger", [_MSIHANDLE, wintypes.UINT, ctypes.c_int], wintypes.UINT),
        ("MsiRecordSetStreamW", [_MSIHANDLE, wintypes.UINT, wintypes.LPCWSTR], wintypes.UINT),
        ("MsiRecordGetStringW", [_MSIHANDLE, wintypes.UINT, wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD)], wintypes.UINT),
        ("MsiRecordReadStream", [_MSIHANDLE, wintypes.UINT, ctypes.c_char_p, ctypes.POINTER(wintypes.DWORD)], wintypes.UINT),
        ("MsiGetSummaryInformationW", [_MSIHANDLE, wintypes.LPCWSTR, wintypes.UINT, ctypes.POINTER(_MSIHANDLE)], wintypes.UINT),
        ("MsiSummaryInfoSetPropertyW", [_MSIHANDLE, wintypes.UINT, wintypes.UINT, ctypes.c_int, ctypes.c_void_p, wintypes.LPCWSTR], wintypes.UINT),
        ("MsiSummaryInfoGetPropertyW", [_MSIHANDLE, wintypes.UINT, ctypes.POINTER(wintypes.UINT), ctypes.POINTER(ctypes.c_int), ctypes.c_void_p, wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD)], wintypes.UINT),
        ("MsiSummaryInfoPersist", [_MSIHANDLE], wintypes.UINT),
    )
    for name, argtypes, restype in sigs:
        fn = getattr(msi, name)
        fn.argtypes = argtypes
        fn.restype = restype
    return msi


def _check_msi(rc: int, context: str) -> None:
    if rc != _ERROR_SUCCESS:
        raise RuntimeError(f"MSI API error {rc} during {context}")


def _exec_sql(msi: ctypes.WinDLL, db: _MSIHANDLE, sql: str) -> None:
    view = _MSIHANDLE(0)
    _check_msi(msi.MsiDatabaseOpenViewW(db, sql, ctypes.byref(view)), f"OpenView({sql})")
    try:
        _check_msi(msi.MsiViewExecute(view, _MSIHANDLE(0)), f"Execute({sql})")
    finally:
        msi.MsiViewClose(view)
        msi.MsiCloseHandle(view)


def _insert_rows(
    msi: ctypes.WinDLL,
    db: _MSIHANDLE,
    table: str,
    columns: tuple[str, ...],
    rows: list[tuple[Any, ...]],
) -> None:
    if not rows:
        return
    cols_sql = ", ".join(f"`{c}`" for c in columns)
    placeholders = ", ".join("?" for _ in columns)
    sql = f"INSERT INTO `{table}` ({cols_sql}) VALUES ({placeholders})"
    view = _MSIHANDLE(0)
    _check_msi(msi.MsiDatabaseOpenViewW(db, sql, ctypes.byref(view)), f"OpenView({table})")
    try:
        for row in rows:
            rec = msi.MsiCreateRecord(len(columns))
            if not rec:
                raise RuntimeError(f"MsiCreateRecord failed for table {table}")
            try:
                for idx, val in enumerate(row, start=1):
                    if val is None:
                        continue
                    if isinstance(val, tuple) and len(val) == 2 and val[0] == "stream":
                        _check_msi(msi.MsiRecordSetStreamW(rec, idx, str(val[1])), f"SetStream({table}.{columns[idx - 1]})")
                    elif isinstance(val, int):
                        _check_msi(msi.MsiRecordSetInteger(rec, idx, val), f"SetInt({table}.{columns[idx - 1]})")
                    else:
                        _check_msi(msi.MsiRecordSetStringW(rec, idx, str(val)), f"SetStr({table}.{columns[idx - 1]})")
                _check_msi(msi.MsiViewExecute(view, rec), f"Insert({table})")
            finally:
                msi.MsiCloseHandle(rec)
    finally:
        msi.MsiViewClose(view)
        msi.MsiCloseHandle(view)


def _build_cab(entries: list[tuple[str, Path]], out_cab: Path, work_dir: Path) -> None:
    ddf_lines = [
        ".OPTION EXPLICIT",
        f".Set CabinetNameTemplate={out_cab.name}",
        f".Set DiskDirectory1={out_cab.parent}",
        ".Set Cabinet=on",
        ".Set Compress=on",
        ".Set CompressionType=MSZIP",
        ".Set UniqueFiles=off",
        ".Set MaxDiskSize=0",
        ".Set FolderSizeThreshold=0",
    ]
    for file_key, src_path in entries:
        ddf_lines.append(f'"{src_path}" {file_key}')
    ddf_path = work_dir / "bridge.ddf"
    ddf_path.write_text("\n".join(ddf_lines) + "\n", encoding="ascii")
    proc = subprocess.run(
        [str(_MAKECAB_EXE), "/V1", "/F", str(ddf_path)],
        cwd=str(work_dir),
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0 or not out_cab.is_file():
        raise RuntimeError(f"makecab.exe failed (rc={proc.returncode}): {proc.stdout}\n{proc.stderr}")


def _record_str(msi: ctypes.WinDLL, rec: _MSIHANDLE, field: int) -> str:
    cch = wintypes.DWORD(0)
    empty = ctypes.create_unicode_buffer(1)
    rc = msi.MsiRecordGetStringW(rec, field, empty, ctypes.byref(cch))
    if rc == _ERROR_SUCCESS and cch.value == 0:
        return ""
    buf = ctypes.create_unicode_buffer(cch.value + 1)
    cch_out = wintypes.DWORD(cch.value + 1)
    _check_msi(msi.MsiRecordGetStringW(rec, field, buf, ctypes.byref(cch_out)), f"RecordGetString({field})")
    return buf.value


def _query_column_pairs(msi: ctypes.WinDLL, db: _MSIHANDLE, sql: str) -> list[tuple[str, ...]]:
    view = _MSIHANDLE(0)
    _check_msi(msi.MsiDatabaseOpenViewW(db, sql, ctypes.byref(view)), f"OpenView({sql})")
    out: list[tuple[str, ...]] = []
    try:
        _check_msi(msi.MsiViewExecute(view, _MSIHANDLE(0)), f"Execute({sql})")
        while True:
            rec = _MSIHANDLE(0)
            rc = msi.MsiViewFetch(view, ctypes.byref(rec))
            if rc == _ERROR_NO_MORE_ITEMS:
                break
            _check_msi(rc, f"Fetch({sql})")
            try:
                cols = sql.split("FROM", 1)[0].replace("SELECT", "", 1).split(",")
                out.append(tuple(_record_str(msi, rec, i) for i in range(1, len(cols) + 1)))
            finally:
                msi.MsiCloseHandle(rec)
    finally:
        msi.MsiViewClose(view)
        msi.MsiCloseHandle(view)
    return out


def _create_schema(msi: ctypes.WinDLL, db: _MSIHANDLE) -> None:
    statements = (
        "CREATE TABLE `Property` (`Property` CHAR(72) NOT NULL, `Value` LONGCHAR NOT NULL LOCALIZABLE PRIMARY KEY `Property`)",
        "CREATE TABLE `Directory` (`Directory` CHAR(72) NOT NULL, `Directory_Parent` CHAR(72), `DefaultDir` CHAR(255) NOT NULL LOCALIZABLE PRIMARY KEY `Directory`)",
        "CREATE TABLE `Component` (`Component` CHAR(72) NOT NULL, `ComponentId` CHAR(38), `Directory_` CHAR(72) NOT NULL, `Attributes` SHORT NOT NULL, `Condition` CHAR(255), `KeyPath` CHAR(72) PRIMARY KEY `Component`)",
        "CREATE TABLE `Feature` (`Feature` CHAR(38) NOT NULL, `Feature_Parent` CHAR(38), `Title` CHAR(64) LOCALIZABLE, `Description` CHAR(255) LOCALIZABLE, `Display` SHORT, `Level` SHORT NOT NULL, `Directory_` CHAR(72), `Attributes` SHORT NOT NULL PRIMARY KEY `Feature`)",
        "CREATE TABLE `FeatureComponents` (`Feature_` CHAR(38) NOT NULL, `Component_` CHAR(72) NOT NULL PRIMARY KEY `Feature_`, `Component_`)",
        "CREATE TABLE `File` (`File` CHAR(72) NOT NULL, `Component_` CHAR(72) NOT NULL, `FileName` CHAR(255) NOT NULL LOCALIZABLE, `FileSize` LONG NOT NULL, `Version` CHAR(72), `Language` CHAR(20), `Attributes` SHORT, `Sequence` LONG NOT NULL PRIMARY KEY `File`)",
        "CREATE TABLE `Media` (`DiskId` SHORT NOT NULL, `LastSequence` LONG NOT NULL, `DiskPrompt` CHAR(64) LOCALIZABLE, `Cabinet` CHAR(255), `VolumeLabel` CHAR(32), `Source` CHAR(72) PRIMARY KEY `DiskId`)",
        "CREATE TABLE `Registry` (`Registry` CHAR(72) NOT NULL, `Root` SHORT NOT NULL, `Key` CHAR(255) NOT NULL LOCALIZABLE, `Name` CHAR(255) LOCALIZABLE, `Value` LONGCHAR LOCALIZABLE, `Component_` CHAR(72) NOT NULL PRIMARY KEY `Registry`)",
        "CREATE TABLE `RemoveFile` (`FileKey` CHAR(72) NOT NULL, `Component_` CHAR(72) NOT NULL, `FileName` CHAR(255) LOCALIZABLE, `DirProperty` CHAR(72) NOT NULL, `InstallMode` SHORT NOT NULL PRIMARY KEY `FileKey`)",
        "CREATE TABLE `RegLocator` (`Signature_` CHAR(72) NOT NULL, `Root` SHORT NOT NULL, `Key` CHAR(255) NOT NULL, `Name` CHAR(255), `Type` SHORT PRIMARY KEY `Signature_`)",
        "CREATE TABLE `Signature` (`Signature` CHAR(72) NOT NULL, `FileName` CHAR(255) NOT NULL, `MinVersion` CHAR(20), `MaxVersion` CHAR(20), `MinSize` LONG, `MaxSize` LONG, `MinDate` LONG, `MaxDate` LONG, `Languages` CHAR(255) PRIMARY KEY `Signature`)",
        "CREATE TABLE `AppSearch` (`Property` CHAR(72) NOT NULL, `Signature_` CHAR(72) NOT NULL PRIMARY KEY `Property`, `Signature_`)",
        "CREATE TABLE `Upgrade` (`UpgradeCode` CHAR(38) NOT NULL, `VersionMin` CHAR(20), `VersionMax` CHAR(20), `Language` CHAR(255), `Attributes` LONG NOT NULL, `Remove` CHAR(255), `ActionProperty` CHAR(72) NOT NULL PRIMARY KEY `UpgradeCode`, `VersionMin`, `VersionMax`, `Language`, `Attributes`)",
        "CREATE TABLE `Binary` (`Name` CHAR(72) NOT NULL, `Data` OBJECT NOT NULL PRIMARY KEY `Name`)",
        "CREATE TABLE `CustomAction` (`Action` CHAR(72) NOT NULL, `Type` SHORT NOT NULL, `Source` CHAR(72), `Target` CHAR(255) PRIMARY KEY `Action`)",
        "CREATE TABLE `InstallExecuteSequence` (`Action` CHAR(72) NOT NULL, `Condition` CHAR(255), `Sequence` SHORT PRIMARY KEY `Action`)",
        "CREATE TABLE `InstallUISequence` (`Action` CHAR(72) NOT NULL, `Condition` CHAR(255), `Sequence` SHORT PRIMARY KEY `Action`)",
        "CREATE TABLE `AdminExecuteSequence` (`Action` CHAR(72) NOT NULL, `Condition` CHAR(255), `Sequence` SHORT PRIMARY KEY `Action`)",
        "CREATE TABLE `AdvtExecuteSequence` (`Action` CHAR(72) NOT NULL, `Condition` CHAR(255), `Sequence` SHORT PRIMARY KEY `Action`)",
        "CREATE TABLE `TextStyle` (`TextStyle` CHAR(72) NOT NULL, `FaceName` CHAR(32) NOT NULL, `Size` SHORT NOT NULL, `Color` LONG, `StyleBits` SHORT PRIMARY KEY `TextStyle`)",
        "CREATE TABLE `UIText` (`Key` CHAR(72) NOT NULL, `Text` CHAR(255) LOCALIZABLE PRIMARY KEY `Key`)",
        "CREATE TABLE `ActionText` (`Action` CHAR(72) NOT NULL, `Description` CHAR(255) LOCALIZABLE, `Template` CHAR(255) LOCALIZABLE PRIMARY KEY `Action`)",
        "CREATE TABLE `Error` (`Error` SHORT NOT NULL, `Message` LONGCHAR LOCALIZABLE PRIMARY KEY `Error`)",
        "CREATE TABLE `Dialog` (`Dialog` CHAR(72) NOT NULL, `HCentering` SHORT NOT NULL, `VCentering` SHORT NOT NULL, `Width` SHORT NOT NULL, `Height` SHORT NOT NULL, `Attributes` LONG, `Title` CHAR(128) LOCALIZABLE, `Control_First` CHAR(50) NOT NULL, `Control_Default` CHAR(50), `Control_Cancel` CHAR(50) PRIMARY KEY `Dialog`)",
        "CREATE TABLE `Control` (`Dialog_` CHAR(72) NOT NULL, `Control` CHAR(50) NOT NULL, `Type` CHAR(20) NOT NULL, `X` SHORT NOT NULL, `Y` SHORT NOT NULL, `Width` SHORT NOT NULL, `Height` SHORT NOT NULL, `Attributes` LONG, `Property` CHAR(50), `Text` LONGCHAR LOCALIZABLE, `Control_Next` CHAR(50), `Help` CHAR(50) PRIMARY KEY `Dialog_`, `Control`)",
        "CREATE TABLE `ControlEvent` (`Dialog_` CHAR(72) NOT NULL, `Control_` CHAR(50) NOT NULL, `Event` CHAR(50) NOT NULL, `Argument` CHAR(255) NOT NULL, `Condition` CHAR(255), `Ordering` SHORT PRIMARY KEY `Dialog_`, `Control_`, `Event`, `Argument`, `Condition`)",
    )
    for sql in statements:
        _exec_sql(msi, db, sql)


def _populate_ui(msi: ctypes.WinDLL, db: _MSIHANDLE, version: str) -> None:
    _insert_rows(msi, db, "TextStyle", ("TextStyle", "FaceName", "Size", "Color", "StyleBits"), [
        ("DlgFont8", "Segoe UI", 9, None, 0),
        ("DlgFontBold8", "Segoe UI", 9, None, 1),
        ("DlgTitleFont", "Segoe UI", 12, None, 1),
    ])
    _insert_rows(msi, db, "UIText", ("Key", "Text"), [
        ("bytes", "bytes"), ("GB", "GB"), ("KB", "KB"), ("MB", "MB"),
        ("AbsentPath", ""), ("TimeRemaining", "Time remaining: {[1] min }{[2] sec}"),
    ])
    _insert_rows(msi, db, "ActionText", ("Action", "Description", "Template"), [
        ("InstallFiles", "Copying DCS Datalink Bridge files", "File: [1], Folder: [9]"),
        ("RemoveFiles", "Removing DCS Datalink Bridge files", "File: [1]"),
        ("WriteRegistryValues", "Recording installation metadata", "Key: [1], Name: [2]"),
        ("RemoveRegistryValues", "Removing installation metadata", "Key: [1], Name: [2]"),
        ("CA_DetectSavedGames", "Detecting DCS Saved Games folder", ""),
        ("CA_ValidateInstallDirExec", "Validating selected DCS Saved Games folder", ""),
    ])
    _insert_rows(msi, db, "Error", ("Error", "Message"), [
        (0, "{{Fatal error: }}"),
        (1, "{{Error [1]. }}"),
        (2, "Warning [1]. "),
        (1603, "Installation stopped: [2]"),
        (25000, "[2]"),
    ])

    title = f"DCS Datalink Bridge {version} Setup"
    # Dialog.Attributes: 3 = Visible|Modal, 1 = Visible (modeless ProgressDlg), 65539 = Visible|Modal|Error
    _insert_rows(msi, db, "Dialog", (
        "Dialog", "HCentering", "VCentering", "Width", "Height",
        "Attributes", "Title", "Control_First", "Control_Default", "Control_Cancel",
    ), [
        ("WelcomeDlg", 50, 50, 370, 220, 3, title, "Next", "Next", "Cancel"),
        ("InstallDirDlg", 50, 50, 370, 220, 3, title, "PathEdit", "Next", "Cancel"),
        ("InvalidDirDlg", 50, 50, 320, 130, 3, f"{title} — Invalid Folder", "OK", "OK", "OK"),
        ("MaintenanceDlg", 50, 50, 370, 190, 3, title, "Remove", "Remove", "Cancel"),
        ("ProgressDlg", 50, 50, 370, 170, 1, title, "Cancel", None, "Cancel"),
        ("ExitDlg", 50, 50, 370, 190, 3, title, "Finish", "Finish", "Finish"),
        ("CancelDlg", 50, 50, 260, 95, 3, title, "No", "No", "No"),
        ("ErrorDlg", 50, 50, 290, 120, 65539, title, "ErrorText", "O", "C"),
        ("FatalError", 50, 50, 370, 170, 3, title, "Finish", "Finish", "Finish"),
        ("UserExit", 50, 50, 370, 170, 3, title, "Finish", "Finish", "Finish"),
    ])

    controls: list[tuple[Any, ...]] = [
        # WelcomeDlg
        ("WelcomeDlg", "Banner", "Text", 20, 16, 330, 24, 3, None, f"{{\\DlgTitleFont}}Welcome to DCS Datalink Bridge {version}", None, None),
        ("WelcomeDlg", "BannerLine", "Line", 0, 46, 370, 2, 1, None, None, None, None),
        ("WelcomeDlg", "Desc", "Text", 20, 60, 330, 95, 3, None,
         "{\\DlgFont8}Installs the native C++20 Link-16 <-> SADL (BACN) RF bridge into your DCS Saved Games folder.\r\n\r\n"
         "Host / Singleplayer / Dedicated Server only. Remote multiplayer clients do not need to install anything. "
         "DCS bin-mt\\ and stock aircraft scripts are never modified.", None, None),
        ("WelcomeDlg", "BottomLine", "Line", 0, 182, 370, 2, 1, None, None, None, None),
        ("WelcomeDlg", "Next", "PushButton", 232, 190, 60, 20, 3, None, "&Next >", "Cancel", None),
        ("WelcomeDlg", "Cancel", "PushButton", 300, 190, 60, 20, 3, None, "Cancel", "Next", None),
        # InstallDirDlg
        ("InstallDirDlg", "Banner", "Text", 20, 16, 330, 24, 3, None, "{\\DlgTitleFont}Select DCS Saved Games Folder", None, None),
        ("InstallDirDlg", "BannerLine", "Line", 0, 46, 370, 2, 1, None, None, None, None),
        ("InstallDirDlg", "Desc", "Text", 20, 58, 330, 40, 3, None,
         "{\\DlgFont8}Choose your DCS Saved Games profile folder (for example, DCS.openbeta, DCS, or a dedicated server -w folder). Do NOT select the main DCS World installation directory.", None, None),
        ("InstallDirDlg", "PathLabel", "Text", 20, 108, 250, 16, 3, None, "{\\DlgFontBold8}Destination Folder:", None, None),
        ("InstallDirDlg", "PathEdit", "Edit", 20, 126, 268, 20, 7, "INSTALLDIR", None, "Browse", None),
        ("InstallDirDlg", "Browse", "PushButton", 294, 126, 60, 20, 3, None, "&Browse...", "Back", None),
        ("InstallDirDlg", "Note", "Text", 20, 152, 330, 24, 3, None,
         "{\\DlgFont8}Files installed: Mods\\tech\\DCS_Datalink_Bridge\\bin\\DatalinkBridge.dll and Scripts\\Hooks\\DatalinkBridge-hook.lua", None, None),
        ("InstallDirDlg", "BottomLine", "Line", 0, 182, 370, 2, 1, None, None, None, None),
        ("InstallDirDlg", "Back", "PushButton", 168, 190, 60, 20, 3, None, "< &Back", "Next", None),
        ("InstallDirDlg", "Next", "PushButton", 232, 190, 60, 20, 3, None, "&Install", "Cancel", None),
        ("InstallDirDlg", "Cancel", "PushButton", 300, 190, 60, 20, 3, None, "Cancel", "PathEdit", None),
        # InvalidDirDlg
        ("InvalidDirDlg", "ErrText", "Text", 18, 18, 284, 68, 3, None, "{\\DlgFont8}[INSTALLDIR_ERR]", None, None),
        ("InvalidDirDlg", "OK", "PushButton", 130, 96, 60, 20, 3, None, "OK", "OK", None),
        # MaintenanceDlg
        ("MaintenanceDlg", "Banner", "Text", 20, 16, 330, 24, 3, None, "{\\DlgTitleFont}Modify or Remove DCS Datalink Bridge", None, None),
        ("MaintenanceDlg", "BannerLine", "Line", 0, 46, 370, 2, 1, None, None, None, None),
        ("MaintenanceDlg", "Desc", "Text", 20, 60, 330, 50, 3, None,
         f"{{\\DlgFont8}}DCS Datalink Bridge {version} is currently installed at:\r\n[INSTALLDIR]", None, None),
        ("MaintenanceDlg", "Repair", "PushButton", 110, 118, 72, 22, 3, None, "&Repair", "Remove", None),
        ("MaintenanceDlg", "Remove", "PushButton", 192, 118, 72, 22, 3, None, "Re&move", "Cancel", None),
        ("MaintenanceDlg", "BottomLine", "Line", 0, 152, 370, 2, 1, None, None, None, None),
        ("MaintenanceDlg", "Cancel", "PushButton", 300, 160, 60, 20, 3, None, "Cancel", "Repair", None),
        # ProgressDlg
        ("ProgressDlg", "Banner", "Text", 20, 16, 330, 24, 3, None, "{\\DlgTitleFont}Installing DCS Datalink Bridge...", None, None),
        ("ProgressDlg", "BannerLine", "Line", 0, 46, 370, 2, 1, None, None, None, None),
        ("ProgressDlg", "Status", "Text", 20, 68, 330, 20, 3, None, "{\\DlgFont8}Please wait while Setup updates your DCS Saved Games folder.", None, None),
        ("ProgressDlg", "ProgressBar", "ProgressBar", 20, 96, 330, 14, 65537, None, "Progress done", None, None),
        ("ProgressDlg", "BottomLine", "Line", 0, 132, 370, 2, 1, None, None, None, None),
        ("ProgressDlg", "Cancel", "PushButton", 300, 140, 60, 20, 3, None, "Cancel", "Cancel", None),
        # ExitDlg
        ("ExitDlg", "Banner", "Text", 20, 16, 330, 24, 3, None, "{\\DlgTitleFont}DCS Datalink Bridge Setup Complete", None, None),
        ("ExitDlg", "BannerLine", "Line", 0, 46, 370, 2, 1, None, None, None, None),
        ("ExitDlg", "Desc", "Text", 20, 60, 330, 82, 3, None,
         "{\\DlgFont8}Installed to: [INSTALLDIR]\r\n\r\n"
         "Restart DCS World if it is currently running. Tag any AI air or ground unit with BACN in the Mission Editor to activate bridging.\r\n"
         "Uninstall anytime from Windows Settings > Apps > Installed apps.", None, None),
        ("ExitDlg", "BottomLine", "Line", 0, 152, 370, 2, 1, None, None, None, None),
        ("ExitDlg", "Finish", "PushButton", 300, 160, 60, 20, 3, None, "&Finish", "Finish", None),
        # CancelDlg
        ("CancelDlg", "Text", "Text", 18, 18, 224, 34, 3, None, "{\\DlgFont8}Are you sure you want to cancel DCS Datalink Bridge Setup?", None, None),
        ("CancelDlg", "Yes", "PushButton", 64, 62, 60, 20, 3, None, "&Yes", "No", None),
        ("CancelDlg", "No", "PushButton", 136, 62, 60, 20, 3, None, "&No", "Yes", None),
        # ErrorDlg (standard button IDs required by Windows Installer)
        ("ErrorDlg", "ErrorText", "Text", 14, 14, 262, 68, 3, None, "Information text", None, None),
        ("ErrorDlg", "Y", "PushButton", 12, 90, 36, 18, 3, None, "&Yes", "N", None),
        ("ErrorDlg", "N", "PushButton", 52, 90, 36, 18, 3, None, "&No", "A", None),
        ("ErrorDlg", "A", "PushButton", 92, 90, 36, 18, 3, None, "&Abort", "C", None),
        ("ErrorDlg", "C", "PushButton", 132, 90, 36, 18, 3, None, "&Cancel", "I", None),
        ("ErrorDlg", "I", "PushButton", 172, 90, 36, 18, 3, None, "&Ignore", "O", None),
        ("ErrorDlg", "O", "PushButton", 212, 90, 36, 18, 3, None, "&OK", "R", None),
        ("ErrorDlg", "R", "PushButton", 252, 90, 36, 18, 3, None, "&Retry", "Y", None),
        # FatalError / UserExit
        ("FatalError", "Banner", "Text", 20, 16, 330, 24, 3, None, "{\\DlgTitleFont}Setup Ended Prematurely", None, None),
        ("FatalError", "BannerLine", "Line", 0, 46, 370, 2, 1, None, None, None, None),
        ("FatalError", "Desc", "Text", 20, 62, 330, 60, 3, None, "{\\DlgFont8}DCS Datalink Bridge Setup ended because of an error. No changes were made to your DCS installation.", None, None),
        ("FatalError", "BottomLine", "Line", 0, 132, 370, 2, 1, None, None, None, None),
        ("FatalError", "Finish", "PushButton", 300, 140, 60, 20, 3, None, "&Finish", "Finish", None),
        ("UserExit", "Banner", "Text", 20, 16, 330, 24, 3, None, "{\\DlgTitleFont}Setup Cancelled", None, None),
        ("UserExit", "BannerLine", "Line", 0, 46, 370, 2, 1, None, None, None, None),
        ("UserExit", "Desc", "Text", 20, 62, 330, 60, 3, None, "{\\DlgFont8}DCS Datalink Bridge Setup was interrupted before completion.", None, None),
        ("UserExit", "BottomLine", "Line", 0, 132, 370, 2, 1, None, None, None, None),
        ("UserExit", "Finish", "PushButton", 300, 140, 60, 20, 3, None, "&Finish", "Finish", None),
    ]
    _insert_rows(msi, db, "Control", (
        "Dialog_", "Control", "Type", "X", "Y", "Width", "Height",
        "Attributes", "Property", "Text", "Control_Next", "Help",
    ), controls)

    events: list[tuple[Any, ...]] = [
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
        ("ExitDlg", "Finish", "EndDialog", "Return", "1", 1),
        ("CancelDlg", "Yes", "EndDialog", "Exit", "1", 1),
        ("CancelDlg", "No", "EndDialog", "Return", "1", 1),
        ("FatalError", "Finish", "EndDialog", "Exit", "1", 1),
        ("UserExit", "Finish", "EndDialog", "Exit", "1", 1),
        ("ErrorDlg", "Y", "EndDialog", "ErrorYes", "1", 1),
        ("ErrorDlg", "N", "EndDialog", "ErrorNo", "1", 1),
        ("ErrorDlg", "A", "EndDialog", "ErrorAbort", "1", 1),
        ("ErrorDlg", "C", "EndDialog", "ErrorCancel", "1", 1),
        ("ErrorDlg", "I", "EndDialog", "ErrorIgnore", "1", 1),
        ("ErrorDlg", "O", "EndDialog", "ErrorOk", "1", 1),
        ("ErrorDlg", "R", "EndDialog", "ErrorRetry", "1", 1),
    ]
    _insert_rows(msi, db, "ControlEvent", (
        "Dialog_", "Control_", "Event", "Argument", "Condition", "Ordering",
    ), events)


def build_release_msi(
    *,
    version: str,
    dll_path: Path,
    hook_path: Path,
    readme_path: Path,
    version_txt_path: Path,
    ca_dll_path: Path,
    out_msi_path: Path,
) -> Path:
    """Build a self-contained 64-bit Windows Installer (.msi) atomically at `out_msi_path`."""
    for p in (dll_path, hook_path, readme_path, version_txt_path, ca_dll_path):
        if not Path(p).is_file():
            raise FileNotFoundError(f"Missing MSI input file: {p}")
    if not _MAKECAB_EXE.is_file():
        raise FileNotFoundError(f"makecab.exe not found at {_MAKECAB_EXE}")
    if not _MSI_DLL_PATH.is_file():
        raise FileNotFoundError(f"msi.dll not found at {_MSI_DLL_PATH}")

    numeric_version = _msi_numeric_version(version)
    product_code = _msi_guid(f"product:{version}")
    hasher = hashlib.sha256()
    for p in (dll_path, hook_path, readme_path, version_txt_path, ca_dll_path):
        hasher.update(Path(p).read_bytes())
    package_code = _msi_guid(f"package:{version}:{hasher.hexdigest()}")

    out_msi_path = Path(out_msi_path).resolve()
    out_msi_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_msi = out_msi_path.with_suffix(".msi.tmp")
    tmp_msi.unlink(missing_ok=True)

    file_entries = [
        ("FileBridgeDll", Path(dll_path).resolve()),
        ("FileBridgeHook", Path(hook_path).resolve()),
        ("FileBridgeReadme", Path(readme_path).resolve()),
        ("FileBridgeVersion", Path(version_txt_path).resolve()),
    ]

    msi = _load_msi()
    with tempfile.TemporaryDirectory(prefix="dcs_msi_") as tmp:
        work_dir = Path(tmp)
        cab_path = work_dir / _CAB_STREAM_NAME
        _build_cab(file_entries, cab_path, work_dir)

        db = _MSIHANDLE(0)
        _check_msi(msi.MsiOpenDatabaseW(str(tmp_msi), _MSIDBOPEN_CREATEDIRECT, ctypes.byref(db)), "OpenDatabase(CREATE)")
        try:
            _create_schema(msi, db)

            _insert_rows(msi, db, "Property", ("Property", "Value"), [
                ("ProductCode", product_code),
                ("ProductLanguage", "1033"),
                ("Manufacturer", "Hextopia"),
                ("ProductName", "DCS Datalink Bridge"),
                ("ProductVersion", numeric_version),
                ("UpgradeCode", UPGRADE_CODE),
                ("BRIDGE_DISPLAY_VERSION", version),
                ("ARPCOMMENTS", "Host/server-only Link-16 <-> SADL (BACN) RF datalink bridge for DCS World 2.9."),
                ("ARPURLINFOABOUT", "https://github.com/Hextopia/DCS-Datalink-Bridge"),
                ("ARPNOMODIFY", "1"),
                ("DefaultUIFont", "DlgFont8"),
                ("ErrorDialog", "ErrorDlg"),
                ("INSTALLDIR_VALID", "0"),
                ("MSIINSTALLPERUSER", "1"),
                ("REINSTALLMODE", "amus"),
                ("SecureCustomProperties", "INSTALLDIR;PREVINSTALLDIR;OLDVERSIONDETECTED;NEWERVERSIONDETECTED"),
            ])

            _insert_rows(msi, db, "Directory", ("Directory", "Directory_Parent", "DefaultDir"), [
                ("TARGETDIR", None, "SourceDir"),
                ("INSTALLDIR", "TARGETDIR", "."),
                ("DirMods", "INSTALLDIR", "Mods"),
                ("DirModsTech", "DirMods", "tech"),
                ("DirBridgeRoot", "DirModsTech", "DCS_DLB|DCS_Datalink_Bridge"),
                ("DirBridgeBin", "DirBridgeRoot", "bin"),
                ("DirScripts", "INSTALLDIR", "Scripts"),
                ("DirHooks", "DirScripts", "Hooks"),
            ])

            # 256 = msidbComponentAttributes64bit; 260 = 256 | RegistryKeyPath(4)
            _insert_rows(msi, db, "Component", ("Component", "ComponentId", "Directory_", "Attributes", "Condition", "KeyPath"), [
                ("CmpBridgeDll", _CMP_GUID_DLL, "DirBridgeBin", 256, None, "FileBridgeDll"),
                ("CmpBridgeHook", _CMP_GUID_HOOK, "DirHooks", 256, None, "FileBridgeHook"),
                ("CmpBridgeDocs", _CMP_GUID_DOCS, "DirBridgeRoot", 256, None, "FileBridgeReadme"),
                ("CmpBridgeRegistry", _CMP_GUID_REG, "INSTALLDIR", 260, None, "RegInstallDir"),
            ])

            _insert_rows(msi, db, "Feature", ("Feature", "Feature_Parent", "Title", "Description", "Display", "Level", "Directory_", "Attributes"), [
                ("MainFeature", None, "DCS Datalink Bridge", "Core native DLL, GameGUI hook, and docs.", 1, 1, "INSTALLDIR", 0),
            ])
            _insert_rows(msi, db, "FeatureComponents", ("Feature_", "Component_"), [
                ("MainFeature", "CmpBridgeDll"),
                ("MainFeature", "CmpBridgeHook"),
                ("MainFeature", "CmpBridgeDocs"),
                ("MainFeature", "CmpBridgeRegistry"),
            ])

            _insert_rows(msi, db, "File", ("File", "Component_", "FileName", "FileSize", "Version", "Language", "Attributes", "Sequence"), [
                ("FileBridgeDll", "CmpBridgeDll", "DLBRIDGE.DLL|DatalinkBridge.dll", Path(dll_path).stat().st_size, None, None, 512, 1),
                ("FileBridgeHook", "CmpBridgeHook", "DLBHOOK.LUA|DatalinkBridge-hook.lua", Path(hook_path).stat().st_size, None, None, 512, 2),
                ("FileBridgeReadme", "CmpBridgeDocs", "README.MD|README.md", Path(readme_path).stat().st_size, None, None, 512, 3),
                ("FileBridgeVersion", "CmpBridgeDocs", "VERSION.TXT|VERSION.txt", Path(version_txt_path).stat().st_size, None, None, 512, 4),
            ])
            _insert_rows(msi, db, "Media", ("DiskId", "LastSequence", "DiskPrompt", "Cabinet", "VolumeLabel", "Source"), [
                (1, 4, None, f"#{_CAB_STREAM_NAME}", None, None),
            ])

            _insert_rows(msi, db, "Registry", ("Registry", "Root", "Key", "Name", "Value", "Component_"), [
                ("RegInstallDir", 1, _REG_KEY_PATH, "InstallDir", "[INSTALLDIR]", "CmpBridgeRegistry"),
                ("RegVersion", 1, _REG_KEY_PATH, "Version", "[BRIDGE_DISPLAY_VERSION]", "CmpBridgeRegistry"),
            ])
            _insert_rows(msi, db, "RemoveFile", ("FileKey", "Component_", "FileName", "DirProperty", "InstallMode"), [
                ("RmBridgeBin", "CmpBridgeDll", None, "DirBridgeBin", 2),
                ("RmBridgeRoot", "CmpBridgeDocs", None, "DirBridgeRoot", 2),
            ])
            _insert_rows(msi, db, "RegLocator", ("Signature_", "Root", "Key", "Name", "Type"), [
                ("LocPrevInstallDir", 1, _REG_KEY_PATH, "InstallDir", 2),
            ])
            _insert_rows(msi, db, "AppSearch", ("Property", "Signature_"), [
                ("PREVINSTALLDIR", "LocPrevInstallDir"),
            ])
            _insert_rows(msi, db, "Upgrade", ("UpgradeCode", "VersionMin", "VersionMax", "Language", "Attributes", "Remove", "ActionProperty"), [
                (UPGRADE_CODE, "0.0.0", numeric_version, None, 768, None, "OLDVERSIONDETECTED"),
                (UPGRADE_CODE, numeric_version, None, None, 2, None, "NEWERVERSIONDETECTED"),
            ])

            _insert_rows(msi, db, "Binary", ("Name", "Data"), [
                ("MsiCaDll", ("stream", str(Path(ca_dll_path).resolve()))),
            ])
            _insert_rows(msi, db, "_Streams", ("Name", "Data"), [
                (_CAB_STREAM_NAME, ("stream", str(cab_path))),
            ])
            _insert_rows(msi, db, "CustomAction", ("Action", "Type", "Source", "Target"), [
                ("CA_BlockDowngrade", 19, None, "A newer version of DCS Datalink Bridge is already installed."),
                ("CA_DetectSavedGames", 1, "MsiCaDll", "DetectDcsSavedGames"),
                ("CA_BrowseSavedGames", 1, "MsiCaDll", "BrowseDcsSavedGames"),
                ("CA_ValidateInstallDirUI", 1, "MsiCaDll", "ValidateDcsInstallDirUI"),
                ("CA_ValidateInstallDirExec", 1, "MsiCaDll", "ValidateDcsInstallDirExec"),
            ])

            _insert_rows(msi, db, "InstallExecuteSequence", ("Action", "Condition", "Sequence"), [
                ("FindRelatedProducts", None, 200),
                ("CA_BlockDowngrade", "NEWERVERSIONDETECTED", 250),
                ("AppSearch", None, 400),
                ("LaunchConditions", None, 500),
                ("CostInitialize", None, 800),
                ("FileCost", None, 900),
                ("CostFinalize", None, 1000),
                ("CA_DetectSavedGames", "NOT Installed AND NOT REMOVE", 1025),
                ("CA_ValidateInstallDirExec", "NOT Installed AND NOT REMOVE", 1050),
                ("InstallValidate", None, 1400),
                ("InstallInitialize", None, 1500),
                ("RemoveExistingProducts", None, 1525),
                ("ProcessComponents", None, 1600),
                ("UnpublishFeatures", None, 1800),
                ("RemoveRegistryValues", None, 2600),
                ("RemoveFiles", None, 3500),
                ("RemoveFolders", None, 3600),
                ("CreateFolders", None, 3700),
                ("InstallFiles", None, 4000),
                ("WriteRegistryValues", None, 5000),
                ("RegisterUser", None, 6000),
                ("RegisterProduct", None, 6100),
                ("PublishFeatures", None, 6300),
                ("PublishProduct", None, 6400),
                ("InstallFinalize", None, 6600),
            ])
            _insert_rows(msi, db, "InstallUISequence", ("Action", "Condition", "Sequence"), [
                ("FindRelatedProducts", None, 200),
                ("CA_BlockDowngrade", "NEWERVERSIONDETECTED", 250),
                ("AppSearch", None, 400),
                ("LaunchConditions", None, 500),
                ("CostInitialize", None, 800),
                ("FileCost", None, 900),
                ("CostFinalize", None, 1000),
                ("CA_DetectSavedGames", "NOT Installed", 1025),
                ("WelcomeDlg", "NOT Installed", 1230),
                ("MaintenanceDlg", "Installed AND NOT PATCH", 1240),
                ("ProgressDlg", None, 1280),
                ("ExecuteAction", None, 1300),
                ("ExitDlg", None, -1),
                ("FatalError", None, -3),
                ("UserExit", None, -2),
            ])
            _insert_rows(msi, db, "AdminExecuteSequence", ("Action", "Condition", "Sequence"), [
                ("CostInitialize", None, 800),
                ("FileCost", None, 900),
                ("CostFinalize", None, 1000),
                ("InstallValidate", None, 1400),
                ("InstallInitialize", None, 1500),
                ("InstallAdminPackage", None, 3900),
                ("InstallFiles", None, 4000),
                ("InstallFinalize", None, 6600),
            ])
            _insert_rows(msi, db, "AdvtExecuteSequence", ("Action", "Condition", "Sequence"), [
                ("CostInitialize", None, 800),
                ("CostFinalize", None, 1000),
                ("InstallValidate", None, 1400),
                ("InstallInitialize", None, 1500),
                ("PublishFeatures", None, 6300),
                ("PublishProduct", None, 6400),
                ("InstallFinalize", None, 6600),
            ])

            _populate_ui(msi, db, version)

            sum_info = _MSIHANDLE(0)
            _check_msi(msi.MsiGetSummaryInformationW(db, None, 16, ctypes.byref(sum_info)), "GetSummaryInfo")
            try:
                _check_msi(msi.MsiSummaryInfoSetPropertyW(sum_info, _PID_CODEPAGE, 2, 1252, None, None), "PID_CODEPAGE")
                _check_msi(msi.MsiSummaryInfoSetPropertyW(sum_info, _PID_TITLE, _VT_LPSTR, 0, None, "Installation Database"), "PID_TITLE")
                _check_msi(msi.MsiSummaryInfoSetPropertyW(sum_info, _PID_SUBJECT, _VT_LPSTR, 0, None, f"DCS Datalink Bridge {version}"), "PID_SUBJECT")
                _check_msi(msi.MsiSummaryInfoSetPropertyW(sum_info, _PID_AUTHOR, _VT_LPSTR, 0, None, "Hextopia"), "PID_AUTHOR")
                _check_msi(msi.MsiSummaryInfoSetPropertyW(sum_info, _PID_KEYWORDS, _VT_LPSTR, 0, None, "DCS,Link-16,SADL,BACN,Installer"), "PID_KEYWORDS")
                _check_msi(msi.MsiSummaryInfoSetPropertyW(sum_info, _PID_COMMENTS, _VT_LPSTR, 0, None, "Host/server-only Link-16 <-> SADL RF bridge for DCS World 2.9."), "PID_COMMENTS")
                _check_msi(msi.MsiSummaryInfoSetPropertyW(sum_info, _PID_TEMPLATE, _VT_LPSTR, 0, None, "x64;1033"), "PID_TEMPLATE")
                _check_msi(msi.MsiSummaryInfoSetPropertyW(sum_info, _PID_REVNUMBER, _VT_LPSTR, 0, None, package_code), "PID_REVNUMBER")
                _check_msi(msi.MsiSummaryInfoSetPropertyW(sum_info, _PID_PAGECOUNT, _VT_I4, 500, None, None), "PID_PAGECOUNT")
                _check_msi(msi.MsiSummaryInfoSetPropertyW(sum_info, _PID_WORDCOUNT, _VT_I4, 10, None, None), "PID_WORDCOUNT")
                _check_msi(msi.MsiSummaryInfoSetPropertyW(sum_info, _PID_APPNAME, _VT_LPSTR, 0, None, "DCS Datalink Bridge Installer"), "PID_APPNAME")
                _check_msi(msi.MsiSummaryInfoSetPropertyW(sum_info, _PID_SECURITY, _VT_I4, 2, None, None), "PID_SECURITY")
                _check_msi(msi.MsiSummaryInfoPersist(sum_info), "SummaryInfoPersist")
            finally:
                msi.MsiCloseHandle(sum_info)

            _check_msi(msi.MsiDatabaseCommit(db), "DatabaseCommit")
        finally:
            msi.MsiCloseHandle(db)

    os.replace(tmp_msi, out_msi_path)
    return out_msi_path


def _summary_str(msi: ctypes.WinDLL, sum_info: _MSIHANDLE, pid: int) -> str:
    dt = wintypes.UINT(0)
    ival = ctypes.c_int(0)
    cch = wintypes.DWORD(256)
    buf = ctypes.create_unicode_buffer(cch.value)
    rc = msi.MsiSummaryInfoGetPropertyW(sum_info, pid, ctypes.byref(dt), ctypes.byref(ival), None, buf, ctypes.byref(cch))
    if rc == _ERROR_MORE_DATA:
        buf = ctypes.create_unicode_buffer(cch.value + 1)
        cch_out = wintypes.DWORD(cch.value + 1)
        _check_msi(msi.MsiSummaryInfoGetPropertyW(sum_info, pid, ctypes.byref(dt), ctypes.byref(ival), None, buf, ctypes.byref(cch_out)), f"SummaryStr({pid})")
    else:
        _check_msi(rc, f"SummaryStr({pid})")
    return buf.value


def _summary_int(msi: ctypes.WinDLL, sum_info: _MSIHANDLE, pid: int) -> int:
    dt = wintypes.UINT(0)
    ival = ctypes.c_int(0)
    cch = wintypes.DWORD(0)
    _check_msi(msi.MsiSummaryInfoGetPropertyW(sum_info, pid, ctypes.byref(dt), ctypes.byref(ival), None, None, ctypes.byref(cch)), f"SummaryInt({pid})")
    return int(ival.value)


def inspect_msi(msi_path: Path, *, extract_cab_to: Path | None = None) -> dict[str, Any]:
    """Read-only inspection helper returning Summary Info, tables, and optional CAB extraction."""
    msi = _load_msi()
    db = _MSIHANDLE(0)
    _check_msi(msi.MsiOpenDatabaseW(str(Path(msi_path).resolve()), _MSIDBOPEN_READONLY, ctypes.byref(db)), "OpenDatabase(RO)")
    try:
        sum_info = _MSIHANDLE(0)
        _check_msi(msi.MsiGetSummaryInformationW(db, None, 0, ctypes.byref(sum_info)), "GetSummaryInfo(RO)")
        try:
            template = _summary_str(msi, sum_info, _PID_TEMPLATE)
            page_count = _summary_int(msi, sum_info, _PID_PAGECOUNT)
            word_count = _summary_int(msi, sum_info, _PID_WORDCOUNT)
        finally:
            msi.MsiCloseHandle(sum_info)

        properties = {k: v for k, v in _query_column_pairs(msi, db, "SELECT `Property`, `Value` FROM `Property`")}
        dialogs = [row[0] for row in _query_column_pairs(msi, db, "SELECT `Dialog` FROM `Dialog`")]
        custom_actions = [row[0] for row in _query_column_pairs(msi, db, "SELECT `Action` FROM `CustomAction`")]

        if extract_cab_to is not None:
            view = _MSIHANDLE(0)
            _check_msi(msi.MsiDatabaseOpenViewW(db, f"SELECT `Data` FROM `_Streams` WHERE `Name`='{_CAB_STREAM_NAME}'", ctypes.byref(view)), "OpenView(_Streams)")
            try:
                _check_msi(msi.MsiViewExecute(view, _MSIHANDLE(0)), "Execute(_Streams)")
                rec = _MSIHANDLE(0)
                _check_msi(msi.MsiViewFetch(view, ctypes.byref(rec)), "Fetch(_Streams)")
                try:
                    chunks: list[bytes] = []
                    buf = ctypes.create_string_buffer(65536)
                    while True:
                        size = wintypes.DWORD(len(buf))
                        _check_msi(msi.MsiRecordReadStream(rec, 1, buf, ctypes.byref(size)), "ReadStream(_Streams)")
                        if size.value == 0:
                            break
                        chunks.append(buf.raw[: size.value])
                    extract_cab_to.parent.mkdir(parents=True, exist_ok=True)
                    extract_cab_to.write_bytes(b"".join(chunks))
                finally:
                    msi.MsiCloseHandle(rec)
            finally:
                msi.MsiViewClose(view)
                msi.MsiCloseHandle(view)

        return {
            "template": template,
            "page_count": page_count,
            "word_count": word_count,
            "properties": properties,
            "dialogs": dialogs,
            "custom_actions": custom_actions,
        }
    finally:
        msi.MsiCloseHandle(db)
