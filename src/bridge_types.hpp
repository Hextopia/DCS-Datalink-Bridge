#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>

namespace dcs_bridge {

inline constexpr int kCoalitionNeutral = 0;
inline constexpr int kCoalitionRed = 1;
inline constexpr int kCoalitionBlue = 2;

inline constexpr std::size_t kMaxBridgeSlots = 31u;
inline constexpr std::uint32_t kBridgeOwnshipSadlTnMin = 07741u;
inline constexpr std::uint32_t kBridgeOwnshipSadlTnMax = 07777u;
inline constexpr std::uint32_t kBridgeOwnshipL16StnMin = 077701u;
inline constexpr std::uint32_t kBridgeOwnshipL16StnMax = 077737u;

inline constexpr int kAirSpecificF16 = 6;
inline constexpr int kAirSpecificFA18 = 12;
inline constexpr int kAirSpecificA10 = 259;
inline constexpr int kAirSpecificE3 = 513;

inline constexpr int kIdentUnknown = 0;
inline constexpr int kIdentPending = 1;
inline constexpr int kIdentAssumedFriend = 2;
inline constexpr int kIdentFriend = 3;
inline constexpr int kIdentNeutral = 4;
inline constexpr int kIdentSuspect = 5;
inline constexpr int kIdentHostile = 6;

inline constexpr int kPlatUnknown = 0;
inline constexpr int kPlatFighter = 1;
inline constexpr int kPlatAttack = 2;
inline constexpr int kPlatBomber = 3;
inline constexpr int kPlatSam = 5;
inline constexpr int kPlatTank = 6;

inline constexpr std::uint8_t kTargetSortingClearMode = 0u;
inline constexpr std::uint8_t kTargetSortingActiveMode = 4u;
inline constexpr int kTargetSortingEnvAir = 1;
inline constexpr int kTargetSortingEnvSurface = 2;
inline constexpr int kTargetSortingEnvLand = 3;
inline constexpr int kTargetSortingEnvPoint = 5;

inline constexpr int kSadlMiniSpiActionCreate = 4;
inline constexpr int kSadlMiniSpiActionUpdate = 10;
inline constexpr int kSadlMiniSpiActionCancel = 5;
inline constexpr int kSadlMiniSpiEnvLand = 2;

inline constexpr double kDatalinkNetFreqDedupTolHz = 0.5;
inline bool isSameDatalinkNetFreq(double a_hz, double b_hz) noexcept {
    return std::abs(a_hz - b_hz) <= kDatalinkNetFreqDedupTolHz;
}
inline bool shouldAdvertiseMpSadlFreq(double candidate_hz,
                                      const double* anchor_base_freqs,
                                      std::size_t anchor_base_count) noexcept {
    for (std::size_t i = 0u; i < anchor_base_count; ++i) {
        if (isSameDatalinkNetFreq(candidate_hz, anchor_base_freqs[i])) return false;
    }
    return true;
}

inline constexpr std::int64_t makeL16PointTn(std::uint32_t stn_or_unique12,
                                             std::uint32_t point_idx = 0u) noexcept {
    return static_cast<std::int64_t>(((stn_or_unique12 & 0xFFFu) << 7) | (point_idx & 0x7Fu));
}

enum class TxPriority : int {
    Heartbeat = 0,
    Ppli = 1,
    MiniSpiAndHostileGround = 2,
    AirContact = 3,
    FriendlyGround = 4,
};

enum class TxChannel : int {
    Sadl = 1,
    Link16 = 2,
};

struct AirPpli {
    std::string tn_octal;
    int platform = 0;
    double lat_deg = 0.0;
    double lon_deg = 0.0;
    double alt_ft = 0.0;
    double course_deg = 0.0;
    double speed_kt = 0.0;
    std::string callsign;
    std::uint32_t object_id = 0;
    bool is_c2 = false;
};

struct AirTrack {
    std::string sender_tn_octal;
    std::string track_tn_octal;
    int identity = 0;
    int platform = 0;
    int air_specific_type = 0;
    double lat_deg = 0.0;
    double lon_deg = 0.0;
    double alt_ft = 0.0;
    double course_deg = 0.0;
    double speed_kt = 0.0;
    std::uint32_t object_id = 0;
    bool is_j91_fighter_donor = false;
    std::array<double, 11> j91_fields{};
    bool has_j91_fields = false;
};

struct PlatformStatus {
    std::string stn_octal5;
    int fuel = 0;
    int air_specific_type = 0;
};

struct GroundMarker {
    std::string source_tn_octal4;
    std::string track_tn_octal4;
    bool is_hostile_target = false;
    bool spi_cleared = false;
    bool is_spi = false;
    int platform = 0;
    double lat_deg = 0.0;
    double lon_deg = 0.0;
    double alt_ft = 0.0;
    double course_deg = 0.0;
    double speed_kt = 0.0;
};

struct TargetSorting {
    std::uint8_t mode = kTargetSortingActiveMode;
    int environment = kTargetSortingEnvPoint;  // 1=Air, 2=Surface, 3=Land, 4/5=Subsurface/Point
    double lat_deg = 0.0;
    double lon_deg = 0.0;
    double alt_ft = 0.0;
    double course_deg = 0.0;
    double speed_kt = 0.0;
    int identity = kIdentHostile;
    int specific_type = 0;
    std::string target_tn_octal5;
    std::optional<std::int64_t> raw_target_tn_override;
    std::string sender_stn_octal5;
    std::uint32_t sender_object_id = 0;
    std::uint32_t target_object_id = 0;

    bool isActive() const noexcept { return mode != kTargetSortingClearMode; }
};

struct MiniSpi {
    std::string fighter_sadl_tn_octal4;
    double lat_deg = 0.0;
    double lon_deg = 0.0;
    double alt_ft = 0.0;
    int action = kSadlMiniSpiActionUpdate;
    int target_index = 1;
};

struct DecodedLink16 {
    enum class Kind {
        None,
        Ppli,
        AirTrack,
        PlatformStatus,
        TargetSorting,
    };

    Kind kind = Kind::None;
    AirPpli ppli;
    AirTrack track;
    PlatformStatus status;
    TargetSorting sorting;
};

struct DecodedSadl {
    enum class Kind {
        None,
        AirPpli,
        GroundPpli,
        HostileGroundOrSpi,
        AirTrack,
    };

    Kind kind = Kind::None;
    AirPpli air_ppli;
    GroundMarker ground_marker;
    AirTrack air_track;
};

struct TaggedBacnUnit {
    std::uint32_t object_id = 0;
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
    int coalition = 0;
};

struct EntityInfo {
    std::uint32_t object_id = 0;
    int coalition = 0;
    bool is_air = false;
    bool is_awacs = false;
    std::uint64_t group_key = 0;
    bool is_player = false;
    bool has_link16 = false;
};

struct TxEnvelope {
    TxPriority priority = TxPriority::Heartbeat;
    TxChannel channel = TxChannel::Sadl;
    std::uint32_t sender_id = 0;
    std::string csv;
};

struct BridgeStats {
    std::uint64_t active_nodes = 0;
    std::uint64_t rx_l16 = 0;
    std::uint64_t rx_sadl = 0;
    std::uint64_t tx_l16 = 0;
    std::uint64_t tx_sadl = 0;
    std::uint64_t dropped_coalition = 0;
    std::uint64_t dropped_neutral = 0;
    std::uint64_t dropped_echo = 0;
    std::uint64_t dropped_malformed_j91 = 0;
    std::uint64_t dropped_friendly_track = 0;
    std::uint64_t dropped_group_cap = 0;
    std::uint64_t dropped_air_track_cap = 0;
    std::uint64_t dropped_tx_budget = 0;
    std::uint64_t dropped_dead_unit = 0;
    std::uint64_t load_tier = 0;
    std::uint64_t shed_load_tier = 0;
    std::uint64_t dropped_flow_disabled = 0;
    std::uint64_t dropped_range_gate = 0;
    std::uint64_t evicted_low_priority_track = 0;
    std::uint64_t deduped_multi_bacn = 0;
    std::uint64_t reclaimed_tns = 0;
    std::uint64_t active_players = 0;
    std::uint64_t last_step_us = 0;
    std::uint64_t max_step_us = 0;
};

struct StatFieldDesc {
    const char* name;
    std::uint64_t BridgeStats::*member;
};

inline constexpr std::array<StatFieldDesc, 24> kStatFields = {{
    {"active_nodes", &BridgeStats::active_nodes},
    {"rx_l16", &BridgeStats::rx_l16},
    {"rx_sadl", &BridgeStats::rx_sadl},
    {"tx_l16", &BridgeStats::tx_l16},
    {"tx_sadl", &BridgeStats::tx_sadl},
    {"dropped_coalition", &BridgeStats::dropped_coalition},
    {"dropped_neutral", &BridgeStats::dropped_neutral},
    {"dropped_echo", &BridgeStats::dropped_echo},
    {"dropped_malformed_j91", &BridgeStats::dropped_malformed_j91},
    {"dropped_friendly_track", &BridgeStats::dropped_friendly_track},
    {"dropped_group_cap", &BridgeStats::dropped_group_cap},
    {"dropped_air_track_cap", &BridgeStats::dropped_air_track_cap},
    {"dropped_tx_budget", &BridgeStats::dropped_tx_budget},
    {"dropped_dead_unit", &BridgeStats::dropped_dead_unit},
    {"load_tier", &BridgeStats::load_tier},
    {"shed_load_tier", &BridgeStats::shed_load_tier},
    {"dropped_flow_disabled", &BridgeStats::dropped_flow_disabled},
    {"dropped_range_gate", &BridgeStats::dropped_range_gate},
    {"evicted_low_priority_track", &BridgeStats::evicted_low_priority_track},
    {"deduped_multi_bacn", &BridgeStats::deduped_multi_bacn},
    {"reclaimed_tns", &BridgeStats::reclaimed_tns},
    {"active_players", &BridgeStats::active_players},
    {"last_step_us", &BridgeStats::last_step_us},
    {"max_step_us", &BridgeStats::max_step_us},
}};

}  // namespace dcs_bridge
