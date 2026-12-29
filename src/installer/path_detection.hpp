#pragma once

#include <array>
#include <cwctype>
#include <string>
#include <string_view>

namespace dcs_bridge::installer {

struct ValidatedInstallDir {
    bool ok = false;
    std::wstring normalized_path;
    std::wstring error_message;
};

inline std::wstring trimWhitespaceAndQuotes(std::wstring_view raw) {
    while (!raw.empty() && std::iswspace(raw.front())) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && std::iswspace(raw.back())) {
        raw.remove_suffix(1);
    }
    if (raw.size() >= 2 && raw.front() == L'"' && raw.back() == L'"') {
        raw.remove_prefix(1);
        raw.remove_suffix(1);
    }
    while (!raw.empty() && std::iswspace(raw.front())) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && std::iswspace(raw.back())) {
        raw.remove_suffix(1);
    }
    return std::wstring(raw);
}

inline std::wstring normalizeDirPath(std::wstring_view raw) {
    std::wstring out = trimWhitespaceAndQuotes(raw);
    for (wchar_t& ch : out) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    // Strip trailing backslashes except for a bare drive root like "C:\".
    while (out.size() > 3 && out.back() == L'\\') {
        out.pop_back();
    }
    if (out.size() == 2 && std::iswalpha(out[0]) && out[1] == L':') {
        out.push_back(L'\\');
    }
    return out;
}

template <typename FileExistsFn>
inline ValidatedInstallDir validateDcsSavedGamesDir(std::wstring_view candidate, FileExistsFn&& file_exists) {
    const std::wstring path = normalizeDirPath(candidate);
    if (path.empty()) {
        return {false, {}, L"Please select your DCS Saved Games folder (for example, C:\\Users\\You\\Saved Games\\DCS.openbeta)."};
    }

    const bool is_drive_abs = path.size() >= 3 && std::iswalpha(path[0]) && path[1] == L':' && path[2] == L'\\';
    const bool is_unc = path.size() >= 5 && path[0] == L'\\' && path[1] == L'\\';
    if (!is_drive_abs && !is_unc) {
        return {false, {}, L"The selected folder must be a full path (for example, C:\\Users\\You\\Saved Games\\DCS.openbeta)."};
    }
    if (is_drive_abs && path.size() <= 3) {
        return {false, {}, L"Do not install directly to a drive root. Choose a Saved Games\\DCS folder."};
    }

    const std::wstring_view tail = is_drive_abs ? std::wstring_view(path).substr(2) : std::wstring_view(path);
    if (tail.find_first_of(L"*?\"<>|:") != std::wstring_view::npos) {
        return {false, {}, L"The selected folder path contains invalid characters (* ? \" < > | :)."};
    }

    constexpr std::array<std::wstring_view, 3> kDcsExeMarkers = {
        L"\\bin-mt\\DCS.exe",
        L"\\bin\\DCS.exe",
        L"\\DCS.exe",
    };
    for (const std::wstring_view marker : kDcsExeMarkers) {
        if (file_exists(path + std::wstring(marker))) {
            return {
                false,
                {},
                L"That folder appears to be the main DCS World installation (contains DCS.exe). "
                L"Never install DatalinkBridge.dll into the main game directory. "
                L"Select your Saved Games\\DCS folder instead.",
            };
        }
    }

    return {true, path, {}};
}

template <typename DirExistsFn, typename FileExistsFn>
inline std::wstring resolveDefaultDcsSavedGamesDir(
    std::wstring_view prev_install_dir,
    std::wstring_view saved_games_root,
    DirExistsFn&& dir_exists,
    FileExistsFn&& file_exists) {
    const std::wstring prev = normalizeDirPath(prev_install_dir);
    if (!prev.empty() && dir_exists(prev) && validateDcsSavedGamesDir(prev, file_exists).ok) {
        return prev;
    }

    const std::wstring root = normalizeDirPath(saved_games_root);
    if (!root.empty()) {
        const std::wstring sep = root.back() == L'\\' ? L"" : L"\\";
        constexpr std::array<std::wstring_view, 3> kCandidates = {
            L"DCS.openbeta",
            L"DCS",
            L"DCS.dcs_serverrelease",
        };
        for (const std::wstring_view name : kCandidates) {
            const std::wstring candidate = root + sep + std::wstring(name);
            if (dir_exists(candidate) && validateDcsSavedGamesDir(candidate, file_exists).ok) {
                return candidate;
            }
        }
        return root + sep + L"DCS";
    }
    return L"C:\\Users\\Public\\Saved Games\\DCS";
}

}  // namespace dcs_bridge::installer
