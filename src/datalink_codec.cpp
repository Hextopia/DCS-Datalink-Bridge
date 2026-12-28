#include "datalink_codec.hpp"

#include "octal_mapper.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <limits>
#include <system_error>

namespace dcs_bridge {
namespace {

constexpr std::size_t kMaxCallsignLen = 8u;
constexpr std::size_t kJ23ColumnCount = 13u;
constexpr std::size_t kJ54ColumnCount = 18u;
constexpr std::size_t kJ60ColumnCount = 23u;
constexpr std::size_t kTrackTnDigits = 5u;
constexpr std::uint32_t kMaxOctal5 = 077777u;

constexpr int kAirSpecificMg29 = 73;
constexpr int kAirSpecificJf17 = 2200;

double normalizeSignedZero(double value, double scale) noexcept {
    if (std::isfinite(value) && std::nearbyint(value * scale) == 0.0) {
        return 0.0;
    }
    return value;
}

template <std::size_t N>
bool splitExactColumns(std::string_view csv, std::array<std::string_view, N>& out_cols) noexcept {
    if (csv.empty()) {
        return false;
    }

    std::size_t pos = 0u;
    for (std::size_t i = 0u; i < N; ++i) {
        const std::size_t comma = csv.find(',', pos);
        if (i + 1u < N) {
            if (comma == std::string_view::npos) {
                return false;
            }
            out_cols[i] = csv.substr(pos, comma - pos);
            pos = comma + 1u;
        } else {
            if (comma != std::string_view::npos) {
                return false;
            }
            out_cols[i] = csv.substr(pos);
        }
    }
    return true;
}

bool parseStrictInt(std::string_view token, int& out_value) noexcept {
    if (token.empty()) {
        return false;
    }
    int parsed = 0;
    const char* const begin = token.data();
    const char* const end = begin + token.size();
    const auto res = std::from_chars(begin, end, parsed);
    if (res.ec != std::errc{} || res.ptr != end) {
        return false;
    }
    out_value = parsed;
    return true;
}

bool parseStrictUint32(std::string_view token, std::uint32_t& out_value) noexcept {
    if (token.empty()) {
        return false;
    }
    std::uint32_t parsed = 0u;
    const char* const begin = token.data();
    const char* const end = begin + token.size();
    const auto res = std::from_chars(begin, end, parsed);
    if (res.ec != std::errc{} || res.ptr != end) {
        return false;
    }
    out_value = parsed;
    return true;
}

bool parseSignedInt64(std::string_view token, std::int64_t& out_value) noexcept {
    if (token.empty()) {
        return false;
    }
    std::int64_t parsed = 0;
    const char* const begin = token.data();
    const char* const end = begin + token.size();
    const auto res = std::from_chars(begin, end, parsed);
    if (res.ec != std::errc{} || res.ptr != end) {
        return false;
    }
    out_value = parsed;
    return true;
}

bool parseItoaUint32(std::string_view token, std::uint32_t& out_value) noexcept {
    std::int64_t v = 0;
    if (!parseSignedInt64(token, v)) {
        return false;
    }
    if (v < static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min()) ||
        v > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
        return false;
    }
    out_value = (v < 0)
                    ? static_cast<std::uint32_t>(static_cast<std::int32_t>(v))
                    : static_cast<std::uint32_t>(v);
    return true;
}

bool parseStrictFiniteDouble(std::string_view token, double& out_value) noexcept {
    if (token.empty()) {
        return false;
    }
    double parsed = 0.0;
    const char* const begin = token.data();
    const char* const end = begin + token.size();
    const auto res = std::from_chars(begin, end, parsed);
    if (res.ec != std::errc{} || res.ptr != end || !std::isfinite(parsed)) {
        return false;
    }
    out_value = parsed;
    return true;
}

template <typename... Args>
std::string formatCsv(const char* fmt, Args... args) {
    char stack_buf[256];
    const int needed = std::snprintf(stack_buf, sizeof(stack_buf), fmt, args...);
    if (needed < 0) {
        return {};
    }
    const auto len = static_cast<std::size_t>(needed);
    if (len < sizeof(stack_buf)) {
        return std::string(stack_buf, len);
    }

    std::string out(len, '\0');
    const int written = std::snprintf(out.data(), out.size() + 1u, fmt, args...);
    if (written < 0) {
        return {};
    }
    out.resize(static_cast<std::size_t>(written));
    return out;
}

}  // namespace

std::string sanitizeCallsign(std::string_view raw) {
    std::string out;
    out.reserve(kMaxCallsignLen);
    for (char ch : raw) {
        if (out.size() >= kMaxCallsignLen) {
            break;
        }
        if (ch >= 'a' && ch <= 'z') {
            out.push_back(static_cast<char>(ch - 'a' + 'A'));
        } else if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
            out.push_back(ch);
        }
    }
    if (out.empty()) {
        return "BACN";
    }
    return out;
}

bool isHostileOrUnknownIdentity(int identity) noexcept {
    switch (identity) {
        case kIdentUnknown:
        case kIdentPending:
        case kIdentSuspect:
        case kIdentHostile:
            return true;
        default:
            return false;
    }
}

int mapAirSpecificTypeToSadlPlatform(int air_specific_type) noexcept {
    switch (air_specific_type) {
        case kAirSpecificA10:
        case 43:   // SADL A-10
        case 59:   // Su-25
        case 93:   // Su-39
        case 323:  // AV-8B
        case 257:  // A-6
            return kPlatAttack;
        case 261:  // B-1
        case 262:  // B-52
        case 291:  // Tu-16
        case 293:  // Tu-22
        case 294:  // Tu-95
        case 295:  // Tu-142
        case 298:  // Tu-160
        case 90:   // Su-34
            return kPlatBomber;
        case kAirSpecificF16:
        case kAirSpecificFA18:
        case kAirSpecificMg29:
        case kAirSpecificJf17:
        default:
            return kPlatFighter;
    }
}

std::string formatTadilJ23(const AirTrack& trk, std::uint32_t track_tn5, int air_specific_type) {
    if (track_tn5 == 0u || track_tn5 > kMaxOctal5) {
        return {};
    }

    const std::uint32_t wire_tn19 = octal15ToL16Tn19(track_tn5);
    const double alt_ft = normalizeSignedZero(trk.alt_ft, 1.0);
    const double lat_deg = normalizeSignedZero(trk.lat_deg, 1e6);
    const double lon_deg = normalizeSignedZero(trk.lon_deg, 1e6);
    const double course_deg = normalizeSignedZero(trk.course_deg, 10.0);
    const double speed_kt = normalizeSignedZero(trk.speed_kt, 10.0);

    return formatCsv("TADIL J,23,%u,%.0f,%d,%.6f,%.6f,%.1f,%.1f,1,7,%d,%u",
                     wire_tn19,
                     alt_ft,
                     trk.identity,
                     lat_deg,
                     lon_deg,
                     course_deg,
                     speed_kt,
                     air_specific_type,
                     trk.object_id);
}

std::optional<AirTrack> parseTadilJ23(std::string_view csv) {
    std::array<std::string_view, kJ23ColumnCount> cols{};
    if (!splitExactColumns(csv, cols)) {
        return std::nullopt;
    }
    if (cols[0] != "TADIL J" || cols[1] != "23") {
        return std::nullopt;
    }
    std::uint32_t raw_tn = 0u;
    if (!parseStrictUint32(cols[2], raw_tn)) {
        return std::nullopt;
    }
    const auto oct15 = l16Tn19ToOctal15(static_cast<std::uint64_t>(raw_tn));
    if (!oct15.has_value()) {
        return std::nullopt;
    }

    AirTrack out{};
    int strength = 0;
    int quality = 0;
    if (!parseStrictFiniteDouble(cols[3], out.alt_ft) ||
        !parseStrictInt(cols[4], out.identity) ||
        !parseStrictFiniteDouble(cols[5], out.lat_deg) ||
        !parseStrictFiniteDouble(cols[6], out.lon_deg) ||
        !parseStrictFiniteDouble(cols[7], out.course_deg) ||
        !parseStrictFiniteDouble(cols[8], out.speed_kt) ||
        !parseStrictInt(cols[9], strength) ||
        !parseStrictInt(cols[10], quality) ||
        !parseStrictInt(cols[11], out.air_specific_type) ||
        !parseStrictUint32(cols[12], out.object_id)) {
        return std::nullopt;
    }

    out.track_tn_octal = formatOctal5(*oct15);
    out.platform = mapAirSpecificTypeToSadlPlatform(out.air_specific_type);
    return out;
}

std::string formatTadilJ60(const PlatformStatus& status) {
    const auto stn15 = parseOctal(status.stn_octal5, kTrackTnDigits);
    if (!stn15.has_value()) {
        return {};
    }

    const std::uint32_t wire_stn19 = octal15ToL16Tn19(*stn15);
    return formatCsv("TADIL J,60,%u,0,%d,%d,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0",
                     wire_stn19,
                     status.fuel,
                     status.air_specific_type);
}

std::optional<PlatformStatus> parseTadilJ60(std::string_view csv) {
    std::array<std::string_view, kJ60ColumnCount> cols{};
    if (!splitExactColumns(csv, cols)) {
        return std::nullopt;
    }
    if (cols[0] != "TADIL J" || cols[1] != "60") {
        return std::nullopt;
    }
    std::uint32_t raw_stn = 0u;
    if (!parseStrictUint32(cols[2], raw_stn)) {
        return std::nullopt;
    }
    const auto oct15 = l16Tn19ToOctal15(static_cast<std::uint64_t>(raw_stn));
    if (!oct15.has_value()) {
        return std::nullopt;
    }

    double fuel_dbl = 0.0;
    PlatformStatus out{};
    if (!parseStrictFiniteDouble(cols[4], fuel_dbl) ||
        !parseStrictInt(cols[5], out.air_specific_type)) {
        return std::nullopt;
    }
    if (fuel_dbl < static_cast<double>(std::numeric_limits<int>::min()) ||
        fuel_dbl > static_cast<double>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }

    out.stn_octal5 = formatOctal5(*oct15);
    out.fuel = static_cast<int>(std::llround(fuel_dbl));
    return out;
}

std::string formatTadilJ54(const TargetSorting& sorting) {
    const auto sender_stn15 = parseOctal(sorting.sender_stn_octal5, kTrackTnDigits);
    if (!sender_stn15.has_value()) {
        return {};
    }
    const std::uint32_t wire_sender_stn19 = octal15ToL16Tn19(*sender_stn15);

    std::int64_t wire_target_tn = -1;
    if (!sorting.target_tn_octal5.empty() && sorting.target_tn_octal5 != "00000") {
        const auto target_tn15 = parseOctal(sorting.target_tn_octal5, kTrackTnDigits);
        if (!target_tn15.has_value()) {
            return {};
        }
        wire_target_tn = static_cast<std::int64_t>(octal15ToL16Tn19(*target_tn15));
    }

    const int air_spec = (sorting.environment == 1) ? sorting.specific_type : 0;
    const int surf_spec = (sorting.environment == 2) ? sorting.specific_type : 0;
    const int land_spec = (sorting.environment == 3) ? sorting.specific_type : 0;
    const int sub_spec = (sorting.environment == 4 || sorting.environment == 5)
                             ? sorting.specific_type
                             : 0;

    const double lat_deg = normalizeSignedZero(sorting.lat_deg, 1e6);
    const double lon_deg = normalizeSignedZero(sorting.lon_deg, 1e6);
    const double course_deg = normalizeSignedZero(sorting.course_deg, 10.0);
    const double speed_kt = normalizeSignedZero(sorting.speed_kt, 10.0);
    const double alt_ft = normalizeSignedZero(sorting.alt_ft, 1.0);

    return formatCsv(
        "TADIL J,54,%d,%d,%.6f,%.6f,%lld,%.1f,%.1f,%.0f,%d,%d,%d,%d,%d,%u,%u,%u",
        sorting.active ? 1 : 0,
        sorting.environment,
        lat_deg,
        lon_deg,
        static_cast<long long>(wire_target_tn),
        course_deg,
        speed_kt,
        alt_ft,
        sorting.identity,
        air_spec,
        surf_spec,
        land_spec,
        sub_spec,
        wire_sender_stn19,
        sorting.sender_object_id,
        sorting.target_object_id);
}

std::optional<TargetSorting> parseTadilJ54(std::string_view csv) {
    std::array<std::string_view, kJ54ColumnCount> cols{};
    if (!splitExactColumns(csv, cols)) {
        return std::nullopt;
    }
    if (cols[0] != "TADIL J" || cols[1] != "54") {
        return std::nullopt;
    }

    int active_int = 0;
    std::int64_t raw_target_tn = 0;
    int air_spec = 0;
    int surf_spec = 0;
    int land_spec = 0;
    int sub_spec = 0;
    std::uint32_t raw_sender_stn = 0u;

    TargetSorting out{};
    if (!parseStrictInt(cols[2], active_int) || (active_int != 0 && active_int != 1) ||
        !parseStrictInt(cols[3], out.environment) ||
        !parseStrictFiniteDouble(cols[4], out.lat_deg) ||
        !parseStrictFiniteDouble(cols[5], out.lon_deg) ||
        !parseSignedInt64(cols[6], raw_target_tn) ||
        !parseStrictFiniteDouble(cols[7], out.course_deg) ||
        !parseStrictFiniteDouble(cols[8], out.speed_kt) ||
        !parseStrictFiniteDouble(cols[9], out.alt_ft) ||
        !parseStrictInt(cols[10], out.identity) ||
        !parseStrictInt(cols[11], air_spec) ||
        !parseStrictInt(cols[12], surf_spec) ||
        !parseStrictInt(cols[13], land_spec) ||
        !parseStrictInt(cols[14], sub_spec) ||
        !parseStrictUint32(cols[15], raw_sender_stn) ||
        !parseItoaUint32(cols[16], out.sender_object_id) ||
        !parseItoaUint32(cols[17], out.target_object_id)) {
        return std::nullopt;
    }

    const auto sender_oct15 = l16Tn19ToOctal15(static_cast<std::uint64_t>(raw_sender_stn));
    if (!sender_oct15.has_value()) {
        return std::nullopt;
    }
    out.sender_stn_octal5 = formatOctal5(*sender_oct15);

    if (raw_target_tn < -1) {
        return std::nullopt;
    }
    if (raw_target_tn > 0) {
        const auto target_oct15 = l16Tn19ToOctal15(static_cast<std::uint64_t>(raw_target_tn));
        if (!target_oct15.has_value()) {
            return std::nullopt;
        }
        out.target_tn_octal5 = formatOctal5(*target_oct15);
    }

    out.active = (active_int == 1);
    switch (out.environment) {
        case 1: out.specific_type = air_spec; break;
        case 2: out.specific_type = surf_spec; break;
        case 3: out.specific_type = land_spec; break;
        case 4:
        case 5: out.specific_type = sub_spec; break;
        default: out.specific_type = 0; break;
    }
    return out;
}

}  // namespace dcs_bridge
