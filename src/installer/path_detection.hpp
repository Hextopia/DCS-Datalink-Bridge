#pragma once
#include <array>
#include <cwctype>
#include <string>
#include <string_view>

namespace dcs_bridge::installer {
struct ValidatedInstallDir { bool ok = false; std::wstring normalized_path; std::wstring error_message; };
inline std::wstring trimWhitespaceAndQuotes(std::wstring_view raw) {
    auto trim = [](std::wstring_view s) {
        while (!s.empty() && std::iswspace(s.front())) s.remove_prefix(1);
        while (!s.empty() && std::iswspace(s.back())) s.remove_suffix(1);
        return s;
    };
    raw = trim(raw);
    if (raw.size() >= 2 && raw.front() == L'"' && raw.back() == L'"')
        raw = trim(raw.substr(1, raw.size() - 2));
    return std::wstring(raw);
}

inline std::wstring normalizeDirPath(std::wstring_view raw) {
    std::wstring out = trimWhitespaceAndQuotes(raw);
    for (wchar_t& ch : out) if (ch == L'/') ch = L'\\';
    while (out.size() > 3 && out.back() == L'\\') out.pop_back();
    if (out.size() == 2 && std::iswalpha(out[0]) && out[1] == L':') out.push_back(L'\\');
    return out;
}

template <typename FileExistsFn>
inline ValidatedInstallDir validateDcsSavedGamesDir(std::wstring_view cand, FileExistsFn&& file_exists) {
    const std::wstring path = normalizeDirPath(cand);
    if (path.empty()) return {false, {}, L"Select your DCS Saved Games folder (e.g., DCS.openbeta)."};
    const bool is_drive = path.size() >= 3 && std::iswalpha(path[0]) && path[1] == L':' && path[2] == L'\\';
    const bool is_unc = path.size() >= 5 && path[0] == L'\\' && path[1] == L'\\'
        && path.find(L'\\', 2) != std::wstring::npos;
    if (!is_drive && !is_unc) return {false, {}, L"Selected folder must be a full local or UNC path."};
    if (is_drive && path.size() <= 3) return {false, {}, L"Do not install directly to a drive root."};
    const std::wstring_view tail = is_drive ? std::wstring_view(path).substr(2) : std::wstring_view(path);
    if (tail.find_first_of(L"*?\"<>|:") != std::wstring_view::npos)
        return {false, {}, L"Path contains invalid characters (* ? \" < > | :)."};
    for (std::size_t pos = 0; pos < tail.size();) {
        const std::size_t slash = tail.find(L'\\', pos);
        const std::size_t len = (slash == std::wstring_view::npos ? tail.size() : slash) - pos;
        if (tail.substr(pos, len) == L"..") return {false, {}, L"Path must not contain '..' segments."};
        if (slash == std::wstring_view::npos) break;
        pos = slash + 1;
    }
    constexpr std::array<std::wstring_view, 3> kMarks = {L"\\bin-mt\\DCS.exe", L"\\bin\\DCS.exe", L"\\DCS.exe"};
    const std::size_t min_len = is_drive ? 3 : (path.find(L'\\', 2) + 1);
    for (std::wstring probe = path; probe.size() >= min_len;) {
        for (const std::wstring_view m : kMarks) {
            if (file_exists(probe + std::wstring(m)))
                return {false, {}, L"Folder is inside the main DCS install (contains DCS.exe). "
                        L"Choose your Saved Games\\DCS folder instead."};
        }
        const std::size_t slash = probe.find_last_of(L'\\');
        if (slash == std::wstring::npos || slash < min_len) break;
        probe.resize(slash);
    }
    return {true, path, {}};
}

template <typename DirExistsFn, typename FileExistsFn>
inline std::wstring resolveDefaultDcsSavedGamesDir(
    std::wstring_view prev_dir, std::wstring_view sg_root, DirExistsFn&& dir_ok, FileExistsFn&& file_ok) {
    const std::wstring prev = normalizeDirPath(prev_dir);
    if (!prev.empty() && dir_ok(prev) && validateDcsSavedGamesDir(prev, file_ok).ok) return prev;
    const std::wstring root = normalizeDirPath(sg_root);
    if (root.empty()) return L"C:\\Users\\Public\\Saved Games\\DCS";
    const std::wstring sep = root.back() == L'\\' ? L"" : L"\\";
    for (const std::wstring_view n : {L"DCS.openbeta", L"DCS", L"DCS.openbeta_server", L"DCS.dcs_serverrelease"}) {
        const std::wstring c = root + sep + std::wstring(n);
        if (dir_ok(c) && validateDcsSavedGamesDir(c, file_ok).ok) return c;
    }
    return root + sep + L"DCS";
}

}  // namespace dcs_bridge::installer
