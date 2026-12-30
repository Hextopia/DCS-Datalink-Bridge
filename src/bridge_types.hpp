#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace dcs_bridge {

inline constexpr int kCoalitionNeutral = 0, kCoalitionRed = 1, kCoalitionBlue = 2;
inline constexpr std::size_t kMaxBridgeSlots = 31u;
inline constexpr std::uint32_t kBridgeOwnshipSadlTnMin = 07741u, kBridgeOwnshipSadlTnMax = 07777u;
inline constexpr std::uint32_t kBridgeOwnshipL16StnMin = 077701u, kBridgeOwnshipL16StnMax = 077737u;
inline constexpr int kAirSpecificF16 = 6, kAirSpecificFA18 = 12;
inline constexpr int kAirSpecificA10 = 259, kAirSpecificE3 = 513;
inline constexpr int kIdentUnknown = 0, kIdentPending = 1, kIdentAssumedFriend = 2;
inline constexpr int kIdentFriend = 3, kIdentNeutral = 4, kIdentSuspect = 5, kIdentHostile = 6;
inline constexpr int kPlatUnknown = 0, kPlatFighter = 1, kPlatAttack = 2;
inline constexpr int kPlatBomber = 3, kPlatSam = 5, kPlatTank = 6;
inline constexpr std::uint8_t kTargetSortingClearMode = 0u, kTargetSortingActiveMode = 4u;
inline constexpr int kTargetSortingEnvAir = 1, kTargetSortingEnvSurface = 2;
inline constexpr int kTargetSortingEnvLand = 3, kTargetSortingEnvPoint = 5;
inline constexpr int kSadlMiniSpiActionCreate = 4, kSadlMiniSpiActionUpdate = 10;
inline constexpr int kSadlMiniSpiActionCancel = 5, kSadlMiniSpiEnvLand = 2;
inline constexpr double kDatalinkNetFreqDedupTolHz = 0.5;
inline bool isSameDatalinkNetFreq(double a_hz, double b_hz) noexcept {
    return std::abs(a_hz - b_hz) <= kDatalinkNetFreqDedupTolHz;
}
inline bool shouldAdvertiseMpSadlFreq(double candidate_hz, const double* anchor_base_freqs,
                                      std::size_t anchor_base_count) noexcept {
    for (std::size_t i = 0u; i < anchor_base_count; ++i) {
        if (isSameDatalinkNetFreq(candidate_hz, anchor_base_freqs[i])) return false;
    }
    return true;
}
inline constexpr bool isOwnshipSadlTn(std::uint32_t tn4) noexcept {
    return tn4 >= kBridgeOwnshipSadlTnMin && tn4 <= kBridgeOwnshipSadlTnMax;
}
inline constexpr bool isOwnshipL16Stn(std::uint32_t stn5) noexcept {
    return stn5 >= kBridgeOwnshipL16StnMin && stn5 <= kBridgeOwnshipL16StnMax;
}
inline constexpr std::uint64_t packSadlId(std::string_view s) noexcept {
    if (s.empty() || s.size() > 8u) return 0ull;
    std::uint64_t packed = 0ull;
    for (char ch : s) packed = (packed << 8) | static_cast<unsigned char>(ch);
    return packed;
}
inline constexpr std::int64_t makeL16PointTn(std::uint32_t stn_or_unique12,
                                             std::uint32_t point_idx = 0u) noexcept {
    return static_cast<std::int64_t>(((stn_or_unique12 & 0xFFFu) << 7) | (point_idx & 0x7Fu));
}

enum class TxPriority : int {
    Heartbeat = 0, Ppli = 1, MiniSpiAndHostileGround = 2, AirContact = 3, FriendlyGround = 4,
};
enum class TxChannel : int { Sadl = 1, Link16 = 2 };

struct AirPpli {
    std::string tn_octal;
    int platform = 0;
    double lat_deg = 0.0, lon_deg = 0.0, alt_ft = 0.0, course_deg = 0.0, speed_kt = 0.0;
    std::string callsign;
    std::uint32_t object_id = 0;
    bool is_c2 = false;
};
struct AirTrack {
    std::string sender_tn_octal, track_tn_octal;
    int identity = 0, platform = 0, air_specific_type = 0;
    double lat_deg = 0.0, lon_deg = 0.0, alt_ft = 0.0, course_deg = 0.0, speed_kt = 0.0;
    std::uint32_t object_id = 0;
    bool is_j91_fighter_donor = false;
    std::array<double, 11> j91_fields{};
    bool has_j91_fields = false;
};
struct PlatformStatus {
    std::string stn_octal5;
    int fuel = 0, air_specific_type = 0;
};
struct GroundMarker {
    std::string source_tn_octal4, track_tn_octal4;
    bool is_hostile_target = false, spi_cleared = false, is_spi = false;
    int platform = 0;
    double lat_deg = 0.0, lon_deg = 0.0, alt_ft = 0.0, course_deg = 0.0, speed_kt = 0.0;
};
struct TargetSorting {
    std::uint8_t mode = kTargetSortingActiveMode;
    int environment = kTargetSortingEnvPoint;
    double lat_deg = 0.0, lon_deg = 0.0, alt_ft = 0.0, course_deg = 0.0, speed_kt = 0.0;
    int identity = kIdentHostile, specific_type = 0;
    std::string target_tn_octal5;
    std::optional<std::int64_t> raw_target_tn_override;
    std::string sender_stn_octal5;
    std::uint32_t sender_object_id = 0, target_object_id = 0;
    bool isActive() const noexcept { return mode != kTargetSortingClearMode; }
};
struct MiniSpi {
    std::string fighter_sadl_tn_octal4;
    double lat_deg = 0.0, lon_deg = 0.0, alt_ft = 0.0;
    int action = kSadlMiniSpiActionUpdate, target_index = 1;
};
struct DecodedLink16 {
    enum class Kind { None, Ppli, AirTrack, PlatformStatus, TargetSorting };
    Kind kind = Kind::None;
    AirPpli ppli;
    AirTrack track;
    PlatformStatus status;
    TargetSorting sorting;
};
struct DecodedSadl {
    enum class Kind { None, AirPpli, GroundPpli, HostileGroundOrSpi, AirTrack };
    Kind kind = Kind::None;
    AirPpli air_ppli;
    GroundMarker ground_marker;
    AirTrack air_track;
};
struct TaggedBacnUnit {
    std::uint32_t object_id = 0;
    double x = 0.0, y = 0.0, z = 0.0;
    int coalition = 0;
};
struct EntityInfo {
    std::uint32_t object_id = 0;
    int coalition = 0;
    bool is_air = false, is_awacs = false;
    std::uint64_t group_key = 0;
    bool is_player = false, has_link16 = false;
};
struct TxEnvelope {
    TxPriority priority = TxPriority::Heartbeat;
    TxChannel channel = TxChannel::Sadl;
    std::uint32_t sender_id = 0;
    std::string csv;
};

#define DCS_BRIDGE_STATS_FIELDS(X) \
    X(active_nodes) X(rx_l16) X(rx_sadl) X(tx_l16) X(tx_sadl) \
    X(dropped_coalition) X(dropped_neutral) X(dropped_echo) X(dropped_malformed_j91) \
    X(dropped_friendly_track) X(dropped_group_cap) X(dropped_air_track_cap) X(dropped_tx_budget) \
    X(dropped_dead_unit) X(load_tier) X(shed_load_tier) X(dropped_flow_disabled) \
    X(dropped_range_gate) X(evicted_low_priority_track) X(deduped_multi_bacn) X(reclaimed_tns) \
    X(active_players) X(last_step_us) X(max_step_us)

struct BridgeStats {
#define DCS_STAT_MEMBER(name) std::uint64_t name = 0;
    DCS_BRIDGE_STATS_FIELDS(DCS_STAT_MEMBER)
#undef DCS_STAT_MEMBER
};

struct StatFieldDesc {
    const char* name;
    std::uint64_t BridgeStats::*member;
};

inline constexpr std::array<StatFieldDesc, 24> kStatFields = {{
#define DCS_STAT_DESC(name) {#name, &BridgeStats::name},
    DCS_BRIDGE_STATS_FIELDS(DCS_STAT_DESC)
#undef DCS_STAT_DESC
}};

}  // namespace dcs_bridge
