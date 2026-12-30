#pragma once

#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
namespace dcs_bridge {
inline constexpr std::size_t kMaxCsvScanCols = 64u;
inline std::size_t splitCsvStack(std::string_view csv,
                                 std::array<std::string_view, kMaxCsvScanCols>& out) noexcept {
    std::size_t count = 0u, pos = 0u;
    while (!csv.empty() && pos <= csv.size() && count < kMaxCsvScanCols) {
        const std::size_t comma = csv.find(',', pos);
        out[count++] = (comma == std::string_view::npos) ? csv.substr(pos)
                                                         : csv.substr(pos, comma - pos);
        if (comma == std::string_view::npos) break;
        pos = comma + 1u;
    }
    return count;
}
template <std::size_t N>
inline bool splitExactColumns(std::string_view csv, std::array<std::string_view, N>& out) noexcept {
    if (csv.empty()) return false;
    std::size_t pos = 0u;
    for (std::size_t i = 0u; i + 1u < N; ++i) {
        const std::size_t comma = csv.find(',', pos);
        if (comma == std::string_view::npos) return false;
        out[i] = csv.substr(pos, comma - pos);
        pos = comma + 1u;
    }
    if (csv.find(',', pos) != std::string_view::npos) return false;
    out[N - 1u] = csv.substr(pos);
    return true;
}
inline std::string_view getCsvCol(std::span<const std::string_view> cols, int idx) noexcept {
    if (idx < 0 || static_cast<std::size_t>(idx) >= cols.size()) return {};
    return cols[static_cast<std::size_t>(idx)];
}
template <typename IntT>
inline bool parseStrictIntegral(std::string_view token, IntT& out_value) noexcept {
    if (token.empty()) return false;
    IntT parsed{};
    const auto res = std::from_chars(token.data(), token.data() + token.size(), parsed);
    if (res.ec != std::errc{} || res.ptr != token.data() + token.size()) return false;
    out_value = parsed;
    return true;
}
inline bool parseStrictFiniteDouble(std::string_view token, double& out_value,
                                    bool allow_leading_plus = false) noexcept {
    if (token.empty()) return false;
    if (allow_leading_plus && token[0] == '+') {
        const bool ok = token.size() >= 2u && ((token[1] >= '0' && token[1] <= '9') || token[1] == '.');
        if (!ok) return false;
        token.remove_prefix(1u);
    }
    double parsed = 0.0;
    const auto res = std::from_chars(token.data(), token.data() + token.size(), parsed);
    if (res.ec != std::errc{} || res.ptr != token.data() + token.size() || !std::isfinite(parsed)) {
        return false;
    }
    out_value = parsed;
    return true;
}
inline bool isValidGeoCoord(double lat_deg, double lon_deg) noexcept {
    return std::isfinite(lat_deg) && std::isfinite(lon_deg) && std::abs(lat_deg) <= 90.0 &&
           std::abs(lon_deg) <= 180.0 && (lat_deg != 0.0 || lon_deg != 0.0);
}
inline bool nearValue(double actual, double expected, double tol) noexcept {
    return std::isfinite(actual) && std::abs(actual - expected) <= tol;
}
template <typename... Args>
inline std::string formatStr(const char* fmt, Args... args) {
    char stack_buf[512];
    const int needed = std::snprintf(stack_buf, sizeof(stack_buf), fmt, args...);
    if (needed < 0) return {};
    const auto len = static_cast<std::size_t>(needed);
    if (len < sizeof(stack_buf)) return std::string(stack_buf, len);
    std::string out(len, '\0');
    const int written = std::snprintf(out.data(), out.size() + 1u, fmt, args...);
    if (written < 0) return {};
    out.resize(static_cast<std::size_t>(written));
    return out;
}
template <typename EdStringT>
inline std::string edToStd(const EdStringT& s) {
    return (s.c_str() == nullptr || s.size() == 0u) ? std::string{} : std::string(s.c_str(), s.size());
}
inline bool validateJ91Ext0Csv(std::string_view csv, std::array<double, 11>& out_values) noexcept {
    std::array<std::string_view, 11> cols{};
    if (!splitExactColumns(csv, cols)) return false;
    std::array<double, 11> parsed{};
    for (std::size_t i = 0u; i < cols.size(); ++i)
        if (!parseStrictFiniteDouble(cols[i], parsed[i], true)) return false;
    out_values = parsed;
    return true;
}
}  // namespace dcs_bridge
