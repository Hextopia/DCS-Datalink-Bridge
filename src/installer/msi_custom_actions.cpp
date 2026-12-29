#include "installer/path_detection.hpp"

#include <windows.h>
#include <knownfolders.h>
#include <msi.h>
#include <msiquery.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <string>

namespace {

bool winDirExists(const std::wstring& path) noexcept {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool winFileExists(const std::wstring& path) noexcept {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring msiGetProp(MSIHANDLE hInstall, const wchar_t* name) {
    DWORD cch = 0;
    wchar_t empty[1]{};
    const UINT probe = MsiGetPropertyW(hInstall, name, empty, &cch);
    if (probe != ERROR_MORE_DATA && probe != ERROR_SUCCESS) {
        return {};
    }
    if (cch == 0) {
        return {};
    }
    std::wstring buf(cch + 1, L'\0');
    DWORD out_cch = cch + 1;
    if (MsiGetPropertyW(hInstall, name, buf.data(), &out_cch) != ERROR_SUCCESS) {
        return {};
    }
    buf.resize(out_cch);
    return buf;
}

std::wstring getSavedGamesRoot() {
    PWSTR known = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_SavedGames, 0, nullptr, &known)) && known != nullptr) {
        std::wstring root(known);
        CoTaskMemFree(known);
        return root;
    }
    wchar_t env_buf[MAX_PATH * 2]{};
    const DWORD len = GetEnvironmentVariableW(L"USERPROFILE", env_buf, static_cast<DWORD>(std::size(env_buf)));
    if (len > 0 && len < std::size(env_buf)) {
        return std::wstring(env_buf, len) + L"\\Saved Games";
    }
    return {};
}

std::wstring parentDirectory(const std::wstring& path) {
    const std::size_t pos = path.find_last_of(L'\\');
    if (pos == std::wstring::npos || pos <= 2) {
        return {};
    }
    return path.substr(0, pos);
}

void logMsiError(MSIHANDLE hInstall, const std::wstring& msg) noexcept {
    const MSIHANDLE hRec = MsiCreateRecord(2);
    if (hRec != 0) {
        MsiRecordSetInteger(hRec, 1, 25000);
        MsiRecordSetStringW(hRec, 2, msg.c_str());
        MsiProcessMessage(hInstall, INSTALLMESSAGE_ERROR, hRec);
        MsiCloseHandle(hRec);
    }
}

}  // namespace

extern "C" __declspec(dllexport) UINT __stdcall DetectDcsSavedGames(MSIHANDLE hInstall) {
    const std::wstring current = dcs_bridge::installer::normalizeDirPath(msiGetProp(hInstall, L"INSTALLDIR"));
    if (!current.empty()) {
        MsiSetPropertyW(hInstall, L"INSTALLDIR", current.c_str());
        return ERROR_SUCCESS;
    }
    const std::wstring prev = msiGetProp(hInstall, L"PREVINSTALLDIR");
    const std::wstring root = getSavedGamesRoot();
    const std::wstring chosen =
        dcs_bridge::installer::resolveDefaultDcsSavedGamesDir(prev, root, winDirExists, winFileExists);
    MsiSetPropertyW(hInstall, L"INSTALLDIR", chosen.c_str());
    return ERROR_SUCCESS;
}

extern "C" __declspec(dllexport) UINT __stdcall BrowseDcsSavedGames(MSIHANDLE hInstall) {
    MsiSetPropertyW(hInstall, L"BROWSED_INSTALLDIR", L"");

    const HRESULT co_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool need_uninit = SUCCEEDED(co_hr);

    IFileOpenDialog* dialog = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
    if (SUCCEEDED(hr) && dialog != nullptr) {
        DWORD opts = 0;
        if (SUCCEEDED(dialog->GetOptions(&opts))) {
            dialog->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        }
        dialog->SetTitle(L"Select DCS Saved Games Folder (e.g. Saved Games\\DCS.openbeta)");

        std::wstring seed = dcs_bridge::installer::normalizeDirPath(msiGetProp(hInstall, L"INSTALLDIR"));
        if (!seed.empty() && !winDirExists(seed)) {
            seed = parentDirectory(seed);
        }
        if (seed.empty() || !winDirExists(seed)) {
            seed = getSavedGamesRoot();
        }
        if (!seed.empty() && winDirExists(seed)) {
            IShellItem* initial_item = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(seed.c_str(), nullptr, IID_PPV_ARGS(&initial_item))) &&
                initial_item != nullptr) {
                dialog->SetFolder(initial_item);
                initial_item->Release();
            }
        }

        hr = dialog->Show(GetForegroundWindow());
        if (SUCCEEDED(hr)) {
            IShellItem* picked_item = nullptr;
            if (SUCCEEDED(dialog->GetResult(&picked_item)) && picked_item != nullptr) {
                PWSTR fs_path = nullptr;
                if (SUCCEEDED(picked_item->GetDisplayName(SIGDN_FILESYSPATH, &fs_path)) && fs_path != nullptr) {
                    const std::wstring normalized = dcs_bridge::installer::normalizeDirPath(fs_path);
                    CoTaskMemFree(fs_path);
                    if (!normalized.empty()) {
                        MsiSetTargetPathW(hInstall, L"INSTALLDIR", normalized.c_str());
                        MsiSetPropertyW(hInstall, L"BROWSED_INSTALLDIR", normalized.c_str());
                    }
                }
                picked_item->Release();
            }
        }
        dialog->Release();
    }

    if (need_uninit) {
        CoUninitialize();
    }
    return ERROR_SUCCESS;
}

extern "C" __declspec(dllexport) UINT __stdcall ValidateDcsInstallDirUI(MSIHANDLE hInstall) {
    const auto res = dcs_bridge::installer::validateDcsSavedGamesDir(msiGetProp(hInstall, L"INSTALLDIR"), winFileExists);
    if (!res.ok) {
        MsiSetPropertyW(hInstall, L"INSTALLDIR_VALID", L"0");
        MsiSetPropertyW(hInstall, L"INSTALLDIR_ERR", res.error_message.c_str());
        return ERROR_SUCCESS;
    }
    const UINT set_rc = MsiSetTargetPathW(hInstall, L"INSTALLDIR", res.normalized_path.c_str());
    if (set_rc != ERROR_SUCCESS) {
        MsiSetPropertyW(hInstall, L"INSTALLDIR_VALID", L"0");
        MsiSetPropertyW(
            hInstall,
            L"INSTALLDIR_ERR",
            L"Windows Installer could not use the selected path. Check that the target drive exists.");
        return ERROR_SUCCESS;
    }
    MsiSetPropertyW(hInstall, L"INSTALLDIR", res.normalized_path.c_str());
    MsiSetPropertyW(hInstall, L"INSTALLDIR_VALID", L"1");
    MsiSetPropertyW(hInstall, L"INSTALLDIR_ERR", L"");
    return ERROR_SUCCESS;
}

extern "C" __declspec(dllexport) UINT __stdcall ValidateDcsInstallDirExec(MSIHANDLE hInstall) {
    const auto res = dcs_bridge::installer::validateDcsSavedGamesDir(msiGetProp(hInstall, L"INSTALLDIR"), winFileExists);
    if (!res.ok) {
        logMsiError(hInstall, res.error_message);
        return ERROR_INSTALL_FAILURE;
    }
    const UINT set_rc = MsiSetTargetPathW(hInstall, L"INSTALLDIR", res.normalized_path.c_str());
    if (set_rc != ERROR_SUCCESS) {
        logMsiError(hInstall, L"Windows Installer could not set INSTALLDIR to: " + res.normalized_path);
        return ERROR_INSTALL_FAILURE;
    }
    return ERROR_SUCCESS;
}
