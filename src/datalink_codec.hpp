#pragma once

#include "bridge_types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace dcs_bridge {

std::string sanitizeCallsign(std::string_view raw);
std::string sanitizeCallsignWithFallback(std::string_view raw, std::string_view fallback);
bool isHostileOrUnknownIdentity(int identity) noexcept;
int mapAirSpecificTypeToSadlPlatform(int air_specific_type) noexcept;

std::string formatTadilJ23(const AirTrack& trk, std::uint32_t track_tn5, int air_specific_type);
std::optional<AirTrack> parseTadilJ23(std::string_view csv);

std::string formatTadilJ60(const PlatformStatus& status);
std::optional<PlatformStatus> parseTadilJ60(std::string_view csv);

std::string formatTadilJ54(const TargetSorting& sorting);
std::optional<TargetSorting> parseTadilJ54(std::string_view csv);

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
    virtual std::string encodeL16PlatformStatus(const PlatformStatus& status) {
        return formatTadilJ60(status);
    }
    virtual std::string encodeL16TargetSorting(const TargetSorting& sorting) {
        return formatTadilJ54(sorting);
    }
};

}  // namespace dcs_bridge
