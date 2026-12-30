#pragma once

#include "bridge_config.hpp"
#include "bridge_types.hpp"
#include "csv_utils.hpp"
#include "octal_mapper.hpp"
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
namespace dcs_bridge {
namespace codec_detail {
inline constexpr std::size_t kMaxCallsignLen = 8u, kTrackTnDigits = 5u;
inline constexpr std::uint32_t kMaxOctal5 = 077777u;
inline double normZero(double v, double scale) noexcept {
    return (std::isfinite(v) && std::nearbyint(v * scale) == 0.0) ? 0.0 : v;
}
inline bool parseItoaUint32(std::string_view token, std::uint32_t& out_value) noexcept {
    std::int64_t v = 0;
    if (!parseStrictIntegral(token, v) ||
        v < static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min()) ||
        v > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) return false;
    out_value = (v < 0) ? static_cast<std::uint32_t>(static_cast<std::int32_t>(v))
                        : static_cast<std::uint32_t>(v);
    return true;
}
template <std::size_t N>
inline bool splitTadilJ(std::string_view csv, std::string_view kind_str,
                        std::array<std::string_view, N>& cols) noexcept {
    return splitExactColumns(csv, cols) && cols[0] == "TADIL J" && cols[1] == kind_str;
}
inline std::optional<std::uint32_t> parseWireTn19Octal5(std::string_view token) noexcept {
    std::uint32_t raw_tn = 0u;
    return parseStrictIntegral(token, raw_tn) ? l16Tn19ToOctal15(raw_tn) : std::nullopt;
}
inline bool isLatLonInBounds(double lat_deg, double lon_deg) noexcept {
    return std::abs(lat_deg) <= 90.0 && std::abs(lon_deg) <= 180.0;
}
}  // namespace codec_detail
inline std::string sanitizeCallsignWithFallback(std::string_view raw, std::string_view fallback) {
    std::string out;
    out.reserve(codec_detail::kMaxCallsignLen);
    for (char ch : raw) {
        if (out.size() >= codec_detail::kMaxCallsignLen) break;
        const char up = asciiToUpper(ch);
        if ((up >= 'A' && up <= 'Z') || (up >= '0' && up <= '9')) out.push_back(up);
    }
    return out.empty() ? std::string(fallback.substr(0u, codec_detail::kMaxCallsignLen)) : out;
}
inline std::string sanitizeCallsign(std::string_view raw) {
    return sanitizeCallsignWithFallback(raw, "BACN");
}
inline bool isHostileOrUnknownIdentity(int identity) noexcept {
    return identity == kIdentUnknown || identity == kIdentPending ||
           identity == kIdentSuspect || identity == kIdentHostile;
}
inline int mapAirSpecificTypeToSadlPlatform(int air_specific_type) noexcept {
    switch (air_specific_type) {
        case kAirSpecificA10: case 43: case 59: case 93: case 323: case 257: return kPlatAttack;
        case 261: case 262: case 291: case 293: case 294: case 295: case 298: case 90:
            return kPlatBomber;
        default: return kPlatFighter;
    }
}
inline std::string formatTadilJ23(const AirTrack& trk, std::uint32_t track_tn5,
                                  int air_specific_type) {
    if (track_tn5 == 0u || track_tn5 > codec_detail::kMaxOctal5) return {};
    return formatStr("TADIL J,23,%u,%.0f,%d,%.6f,%.6f,%.1f,%.1f,1,7,%d,%u",
                     octal15ToL16Tn19(track_tn5), codec_detail::normZero(trk.alt_ft, 1.0),
                     trk.identity, codec_detail::normZero(trk.lat_deg, 1e6),
                     codec_detail::normZero(trk.lon_deg, 1e6),
                     codec_detail::normZero(trk.course_deg, 10.0),
                     codec_detail::normZero(trk.speed_kt, 10.0), air_specific_type, trk.object_id);
}
inline std::optional<AirTrack> parseTadilJ23(std::string_view csv) {
    std::array<std::string_view, 13> c{};
    if (!codec_detail::splitTadilJ(csv, "23", c)) return std::nullopt;
    const auto oct15 = codec_detail::parseWireTn19Octal5(c[2]);
    if (!oct15.has_value()) return std::nullopt;
    AirTrack out{};
    int strength = 0, quality = 0;
    if (!parseStrictFiniteDouble(c[3], out.alt_ft) || !parseStrictIntegral(c[4], out.identity) ||
        !parseStrictFiniteDouble(c[5], out.lat_deg) || !parseStrictFiniteDouble(c[6], out.lon_deg) ||
        !codec_detail::isLatLonInBounds(out.lat_deg, out.lon_deg) ||
        !parseStrictFiniteDouble(c[7], out.course_deg) ||
        !parseStrictFiniteDouble(c[8], out.speed_kt) || !parseStrictIntegral(c[9], strength) ||
        !parseStrictIntegral(c[10], quality) || !parseStrictIntegral(c[11], out.air_specific_type) ||
        !codec_detail::parseItoaUint32(c[12], out.object_id)) return std::nullopt;
    out.track_tn_octal = formatOctal5(*oct15);
    out.platform = mapAirSpecificTypeToSadlPlatform(out.air_specific_type);
    return out;
}
inline std::string formatTadilJ60(const PlatformStatus& status) {
    const auto stn15 = parseOctal(status.stn_octal5, codec_detail::kTrackTnDigits);
    if (!stn15.has_value()) return {};
    return formatStr("TADIL J,60,%u,0,%d,%d,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0",
                     octal15ToL16Tn19(*stn15), status.fuel, status.air_specific_type);
}
inline std::optional<PlatformStatus> parseTadilJ60(std::string_view csv) {
    std::array<std::string_view, 23> c{};
    if (!codec_detail::splitTadilJ(csv, "60", c)) return std::nullopt;
    const auto oct15 = codec_detail::parseWireTn19Octal5(c[2]);
    if (!oct15.has_value()) return std::nullopt;
    double fuel_dbl = 0.0;
    PlatformStatus out{};
    if (!parseStrictFiniteDouble(c[4], fuel_dbl) ||
        !parseStrictIntegral(c[5], out.air_specific_type) ||
        fuel_dbl < static_cast<double>(std::numeric_limits<int>::min()) ||
        fuel_dbl > static_cast<double>(std::numeric_limits<int>::max())) return std::nullopt;
    out.stn_octal5 = formatOctal5(*oct15);
    out.fuel = static_cast<int>(std::llround(fuel_dbl));
    return out;
}

inline std::string formatTadilJ54(const TargetSorting& sorting) {
    const auto sender_stn15 = parseOctal(sorting.sender_stn_octal5, codec_detail::kTrackTnDigits);
    if (!sender_stn15.has_value()) return {};
    std::int64_t wire_target_tn = -1;
    if (sorting.raw_target_tn_override.has_value()) {
        if (*sorting.raw_target_tn_override < -1 || *sorting.raw_target_tn_override > 0x7FFFF) return {};
        wire_target_tn = *sorting.raw_target_tn_override;
    } else if (!sorting.target_tn_octal5.empty() && sorting.target_tn_octal5 != "00000") {
        const auto target_tn15 = parseOctal(sorting.target_tn_octal5, codec_detail::kTrackTnDigits);
        if (!target_tn15.has_value()) return {};
        wire_target_tn = static_cast<std::int64_t>(octal15ToL16Tn19(*target_tn15));
    }
    int specs[4]{};
    if (sorting.environment >= 1 && sorting.environment <= 5) {
        specs[(sorting.environment == 5) ? 3 : (sorting.environment - 1)] = sorting.specific_type;
    }
    return formatStr(
        "TADIL J,54,%d,%d,%.6f,%.6f,%lld,%.1f,%.1f,%.0f,%d,%d,%d,%d,%d,%u,%u,%u",
        static_cast<int>(sorting.mode), sorting.environment,
        codec_detail::normZero(sorting.lat_deg, 1e6), codec_detail::normZero(sorting.lon_deg, 1e6),
        static_cast<long long>(wire_target_tn), codec_detail::normZero(sorting.course_deg, 10.0),
        codec_detail::normZero(sorting.speed_kt, 10.0), codec_detail::normZero(sorting.alt_ft, 1.0),
        sorting.identity, specs[0], specs[1], specs[2], specs[3],
        octal15ToL16Tn19(*sender_stn15), sorting.sender_object_id, sorting.target_object_id);
}
inline std::optional<TargetSorting> parseTadilJ54(std::string_view csv) {
    std::array<std::string_view, 18> c{};
    if (!codec_detail::splitTadilJ(csv, "54", c)) return std::nullopt;
    int mode_int = 0, specs[4]{};
    std::int64_t raw_target_tn = 0;
    std::uint32_t raw_sender_stn = 0u;
    TargetSorting out{};
    if (!parseStrictIntegral(c[2], mode_int) || mode_int < 0 || mode_int > 255 ||
        !parseStrictIntegral(c[3], out.environment) || !parseStrictFiniteDouble(c[4], out.lat_deg) ||
        !parseStrictFiniteDouble(c[5], out.lon_deg) ||
        !codec_detail::isLatLonInBounds(out.lat_deg, out.lon_deg) ||
        !parseStrictIntegral(c[6], raw_target_tn) || !parseStrictFiniteDouble(c[7], out.course_deg) ||
        !parseStrictFiniteDouble(c[8], out.speed_kt) || !parseStrictFiniteDouble(c[9], out.alt_ft) ||
        !parseStrictIntegral(c[10], out.identity) || !parseStrictIntegral(c[11], specs[0]) ||
        !parseStrictIntegral(c[12], specs[1]) || !parseStrictIntegral(c[13], specs[2]) ||
        !parseStrictIntegral(c[14], specs[3]) || !parseStrictIntegral(c[15], raw_sender_stn) ||
        !codec_detail::parseItoaUint32(c[16], out.sender_object_id) ||
        !codec_detail::parseItoaUint32(c[17], out.target_object_id)) return std::nullopt;
    const auto sender_oct15 = l16Tn19ToOctal15(raw_sender_stn);
    if (!sender_oct15.has_value() || raw_target_tn < -1) return std::nullopt;
    out.sender_stn_octal5 = formatOctal5(*sender_oct15);
    if (raw_target_tn > 0) {
        const auto target_oct15 = l16Tn19ToOctal15(static_cast<std::uint64_t>(raw_target_tn));
        if (!target_oct15.has_value()) return std::nullopt;
        out.target_tn_octal5 = formatOctal5(*target_oct15);
    }
    out.mode = static_cast<std::uint8_t>(mode_int);
    if (out.environment >= 1 && out.environment <= 5) {
        out.specific_type = specs[(out.environment == 5) ? 3 : (out.environment - 1)];
    }
    return out;
}
class IDatalinkCodec {
public:
    virtual ~IDatalinkCodec() = default;
    virtual DecodedLink16 decodeLink16(std::string_view csv, std::uint32_t sender_id) = 0;
    virtual DecodedSadl decodeSadl(std::string_view csv, std::uint32_t sender_id) = 0;
    virtual std::string encodeSadlAirPpli(const AirPpli& ppli) = 0;
    virtual std::string encodeSadlGroundPpli(const GroundMarker& marker) = 0;
    virtual std::string encodeSadlAirTrack(const AirTrack& trk) = 0;
    virtual std::string encodeSadlMiniSpi(const MiniSpi& spi) = 0;
    virtual std::string encodeL16AirPpli(const AirPpli& ppli) = 0;
    virtual std::string encodeL16AirTrack(const AirTrack& trk, std::uint32_t track_tn5,
                                          int air_specific_type) {
        return formatTadilJ23(trk, track_tn5, air_specific_type);
    }
    virtual std::string encodeL16PlatformStatus(const PlatformStatus& s) { return formatTadilJ60(s); }
    virtual std::string encodeL16TargetSorting(const TargetSorting& s) { return formatTadilJ54(s); }
};

}  // namespace dcs_bridge
