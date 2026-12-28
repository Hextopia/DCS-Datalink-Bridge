#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace dcs_bridge {

inline constexpr int kCoalitionNeutral = 0;
inline constexpr int kCoalitionRed = 1;
inline constexpr int kCoalitionBlue = 2;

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
    bool active = true;
    int environment = 3;  // 1=Air, 2=Surface, 3=Land, 4/5=Subsurface
    double lat_deg = 0.0;
    double lon_deg = 0.0;
    double alt_ft = 0.0;
    double course_deg = 0.0;
    double speed_kt = 0.0;
    int identity = kIdentHostile;
    int specific_type = 0;
    std::string target_tn_octal5;
    std::string sender_stn_octal5;
    std::uint32_t sender_object_id = 0;
    std::uint32_t target_object_id = 0;
};

struct MiniSpi {
    std::string fighter_sadl_tn_octal4;
    double lat_deg = 0.0;
    double lon_deg = 0.0;
    double alt_ft = 0.0;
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
};

}  // namespace dcs_bridge
