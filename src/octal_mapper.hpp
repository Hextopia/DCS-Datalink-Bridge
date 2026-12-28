#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace dcs_bridge {

std::optional<std::uint32_t> parseOctal(std::string_view text, std::size_t expected_digits) noexcept;
std::string formatOctal4(std::uint32_t val);
std::string formatOctal5(std::uint32_t val);
std::uint32_t octal15ToL16Tn19(std::uint32_t octal15) noexcept;
std::optional<std::uint32_t> l16Tn19ToOctal15(std::uint64_t tn19) noexcept;
bool isValidSadlId(std::string_view text) noexcept;
std::optional<std::uint32_t> bridgeOwnshipSadlTn(std::size_t slot) noexcept;
std::optional<std::uint32_t> bridgeOwnshipL16Stn(std::size_t slot) noexcept;

class CoalitionEchoRegistry {
public:
    void clear() noexcept;
    void recordNativeSadlTn(std::uint32_t tn4);
    void recordNativeSadlFlightGroup(std::uint32_t tn4);
    void recordBridgedSadlTn(std::uint32_t tn4);
    void recordBridgedL16Stn(std::uint32_t stn5);
    void recordBridgedL16TrackTn(std::uint32_t tn5);

    bool isNativeSadlFlightGroup(std::uint32_t tn4) const noexcept;
    bool isEchoSadlTn(std::uint32_t tn4) const noexcept;
    bool isEchoL16Stn(std::uint32_t stn5) const noexcept;
    bool isEchoL16TrackTn(std::uint32_t tn5) const noexcept;

    std::optional<std::uint32_t> mapL16ToSadlTn(std::uint32_t l16_id, bool is_air_track = false);
    std::optional<std::uint32_t> remapSadlPpliOnGroupCollision(std::uint32_t l16_id);
    std::optional<std::uint32_t> mapSadlToL16Stn(std::uint32_t sadl_tn4);
    std::optional<std::uint32_t> allocGroundL16TrackTn(std::uint64_t stable_key);

private:
    std::unordered_set<std::uint32_t> native_sadl_tns_;
    std::unordered_set<std::uint32_t> native_sadl_flight_groups_;
    std::unordered_set<std::uint32_t> bridged_sadl_tns_;
    std::unordered_set<std::uint32_t> bridged_l16_stns_;
    std::unordered_set<std::uint32_t> bridged_l16_track_tns_;
    std::unordered_map<std::uint64_t, std::uint32_t> l16_to_sadl_;
    std::unordered_map<std::uint64_t, std::uint32_t> ground_l16_tns_;
    std::uint32_t next_overflow_sadl_tn_ = 04001u;
    std::uint32_t next_ground_l16_tn_ = 070001u;
};

}  // namespace dcs_bridge
