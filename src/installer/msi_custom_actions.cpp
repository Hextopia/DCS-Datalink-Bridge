#include "installer/path_detection.hpp"
#include <windows.h>
#include <knownfolders.h>
#include <msi.h>
#include <msiquery.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <string>

namespace {
using Microsoft::WRL::ComPtr;
using dcs_bridge::installer::normalizeDirPath;
using dcs_bridge::installer::validateDcsSavedGamesDir;

bool winAttr(const std::wstring& p, bool dir) noexcept {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (((a & FILE_ATTRIBUTE_DIRECTORY) != 0) == dir);
}
bool winDirExists(const std::wstring& p) noexcept { return winAttr(p, true); }
bool winFileExists(const std::wstring& p) noexcept { return winAttr(p, false); }
std::wstring msiGetProp(MSIHANDLE h, const wchar_t* name) {
    DWORD cch = 0; wchar_t empty[1]{};
    const UINT rc = MsiGetPropertyW(h, name, empty, &cch);
    if ((rc != ERROR_MORE_DATA && rc != ERROR_SUCCESS) || cch == 0) return {};
    std::wstring buf(cch + 1, L'\0'); DWORD out = cch + 1;
    if (MsiGetPropertyW(h, name, buf.data(), &out) != ERROR_SUCCESS) return {};
    buf.resize(out); return buf;
}
std::wstring getSavedGamesRoot() {
    PWSTR known = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_SavedGames, 0, nullptr, &known)) && known) {
        std::wstring root(known); CoTaskMemFree(known); return root;
    }
    wchar_t env[MAX_PATH * 2]{};
    const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", env, static_cast<DWORD>(std::size(env)));
    return (n > 0 && n < std::size(env)) ? std::wstring(env, n) + L"\\Saved Games" : std::wstring{};
}
void logMsiError(MSIHANDLE h, const std::wstring& msg) noexcept {
    if (const MSIHANDLE rec = MsiCreateRecord(2)) {
        MsiRecordSetInteger(rec, 1, 25000); MsiRecordSetStringW(rec, 2, msg.c_str());
        MsiProcessMessage(h, INSTALLMESSAGE_ERROR, rec); MsiCloseHandle(rec);
    }
}
std::wstring canonicalizePath(const std::wstring& p) {
    const DWORD need = p.empty() ? 0 : GetFullPathNameW(p.c_str(), 0, nullptr, nullptr);
    if (need == 0) return p;
    std::wstring buf(need, L'\0');
    const DWORD got = GetFullPathNameW(p.c_str(), need, buf.data(), nullptr);
    if (got == 0 || got >= need) return p;
    buf.resize(got); return buf;
}
dcs_bridge::installer::ValidatedInstallDir validateAndApply(MSIHANDLE h) {
    auto res = validateDcsSavedGamesDir(msiGetProp(h, L"INSTALLDIR"), winFileExists);
    if (!res.ok) return res;
    const std::wstring canon = canonicalizePath(res.normalized_path);
    res = validateDcsSavedGamesDir(canon.empty() ? res.normalized_path : canon, winFileExists);
    if (!res.ok) return res;
    if (MsiSetTargetPathW(h, L"INSTALLDIR", res.normalized_path.c_str()) != ERROR_SUCCESS)
        return {false, res.normalized_path, L"Windows Installer could not use the selected path."};
    MsiSetPropertyW(h, L"INSTALLDIR", res.normalized_path.c_str()); return res;
}
}  // namespace

extern "C" __declspec(dllexport) UINT __stdcall DetectDcsSavedGames(MSIHANDLE h) {
    try {
        const std::wstring cur = normalizeDirPath(msiGetProp(h, L"INSTALLDIR"));
        const std::wstring out = cur.empty() ? dcs_bridge::installer::resolveDefaultDcsSavedGamesDir(
            msiGetProp(h, L"PREVINSTALLDIR"), getSavedGamesRoot(), winDirExists, winFileExists) : cur;
        MsiSetPropertyW(h, L"INSTALLDIR", out.c_str());
    } catch (...) {}
    return ERROR_SUCCESS;
}
extern "C" __declspec(dllexport) UINT __stdcall BrowseDcsSavedGames(MSIHANDLE h) {
    try {
        MsiSetPropertyW(h, L"BROWSED_INSTALLDIR", L"");
        if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)))
            return ERROR_SUCCESS;
        struct CoUninit { ~CoUninit() { CoUninitialize(); } } uninit;
        ComPtr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&dlg)))) return ERROR_SUCCESS;
        DWORD opts = 0;
        if (SUCCEEDED(dlg->GetOptions(&opts)))
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        dlg->SetTitle(L"Select DCS Saved Games Folder (e.g. Saved Games\\DCS.openbeta)");
        std::wstring seed = normalizeDirPath(msiGetProp(h, L"INSTALLDIR"));
        if (!seed.empty() && !winDirExists(seed)) {
            const std::size_t pos = seed.find_last_of(L'\\');
            seed = (pos == std::wstring::npos || pos <= 2) ? std::wstring{} : seed.substr(0, pos);
        }
        if (seed.empty() || !winDirExists(seed)) seed = getSavedGamesRoot();
        ComPtr<IShellItem> init, picked;
        if (!seed.empty() && winDirExists(seed) &&
            SUCCEEDED(SHCreateItemFromParsingName(seed.c_str(), nullptr, IID_PPV_ARGS(&init))))
            dlg->SetFolder(init.Get());
        HWND owner = GetActiveWindow();
        if (SUCCEEDED(dlg->Show(owner ? owner : GetForegroundWindow())) &&
            SUCCEEDED(dlg->GetResult(&picked))) {
            PWSTR fs = nullptr;
            if (SUCCEEDED(picked->GetDisplayName(SIGDN_FILESYSPATH, &fs)) && fs) {
                const std::wstring norm = normalizeDirPath(fs); CoTaskMemFree(fs);
                if (!norm.empty()) {
                    MsiSetTargetPathW(h, L"INSTALLDIR", norm.c_str());
                    MsiSetPropertyW(h, L"BROWSED_INSTALLDIR", norm.c_str());
                }
            }
        }
    } catch (...) {}
    return ERROR_SUCCESS;
}
extern "C" __declspec(dllexport) UINT __stdcall ValidateDcsInstallDirUI(MSIHANDLE h) {
    try {
        const auto res = validateAndApply(h);
        MsiSetPropertyW(h, L"INSTALLDIR_VALID", res.ok ? L"1" : L"0");
        MsiSetPropertyW(h, L"INSTALLDIR_ERR", res.ok ? L"" : res.error_message.c_str());
    } catch (...) {
        MsiSetPropertyW(h, L"INSTALLDIR_VALID", L"0");
        MsiSetPropertyW(h, L"INSTALLDIR_ERR", L"Unexpected error validating the selected folder.");
    }
    return ERROR_SUCCESS;
}
extern "C" __declspec(dllexport) UINT __stdcall ValidateDcsInstallDirExec(MSIHANDLE h) {
    try {
        const auto res = validateAndApply(h);
        if (!res.ok) { logMsiError(h, res.error_message); return ERROR_INSTALL_FAILURE; }
        return ERROR_SUCCESS;
    } catch (...) { logMsiError(h, L"Unexpected error validating INSTALLDIR."); return ERROR_INSTALL_FAILURE; }
}
