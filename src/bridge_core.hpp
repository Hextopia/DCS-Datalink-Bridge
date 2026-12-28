#pragma once

#include "bridge_config.hpp"
#include "bridge_types.hpp"
#include "datalink_codec.hpp"
#include "octal_mapper.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dcs_bridge {

class IEntityLookup {
public:
    virtual ~IEntityLookup() = default;
    virtual std::optional<EntityInfo> lookupSender(std::uint32_t object_id, double lat_deg,
                                                   double lon_deg) = 0;
};

class ITxSink {
public:
    virtual ~ITxSink() = default;
    virtual void send(std::uint32_t node_object_id, const TxEnvelope& env) = 0;
};

struct NodeDescriptor {
    std::uint32_t object_id = 0;
    int coalition = 0;
    bool is_air = false;
    std::size_t slot = 0;
    std::string callsign;
    double lat_deg = 0.0;
    double lon_deg = 0.0;
    double alt_ft = 0.0;
    double course_deg = 0.0;
    double speed_kt = 0.0;
};

class BridgeCore {
public:
    using LogFn = std::function<void(std::string_view)>;

    BridgeCore(BridgeConfig cfg, IDatalinkCodec& codec, IEntityLookup& entities, ITxSink& sink);

    void reset();
    void configure(const BridgeConfig& cfg);
    void setDiagnosticLogger(LogFn fn);
    void addOrUpdateNode(const NodeDescriptor& desc);
    void removeNode(std::uint32_t object_id);
    void onLink16Message(std::uint32_t node_object_id, std::uint32_t sender_id,
                         std::string_view csv, double now_sec);
    void onSadlMessage(std::uint32_t node_object_id, std::uint32_t sender_id,
                       std::string_view csv, double now_sec);
    void step(double now_sec);
    const BridgeStats& stats() const noexcept;

private:
    struct L16PpliEntry {
        AirPpli ppli;
        double first_seen_sec = 0.0;
        double last_seen_sec = 0.0;
        std::optional<double> last_tx_sec;
        bool hold_for_dual_stack_check = false;
    };

    struct L16AirTrackEntry {
        AirTrack track;
        double last_seen_sec = 0.0;
        std::optional<double> last_tx_sec;
        bool from_awacs = false;
    };

    struct MiniSpiEntry {
        MiniSpi spi;
        double last_seen_sec = 0.0;
        std::optional<double> last_tx_sec;
        bool from_target_sorting = false;
    };

    struct SadlPpliEntry {
        AirPpli ppli;
        double last_seen_sec = 0.0;
        std::optional<double> last_ppli_tx_sec;
        std::optional<double> last_status_tx_sec;
        std::optional<double> last_surv_tx_sec;
    };

    struct GroundTrackEntry {
        AirTrack track;
        std::uint32_t track_tn5 = 0;
        std::uint32_t lead_sender_id = 0;
        std::string source_sadl_tn;
        std::uint32_t source_sadl_tn4 = 0;
        bool is_spi = false;
        double last_seen_sec = 0.0;
        std::optional<double> last_tx_sec;
        std::optional<double> last_sorting_tx_sec;
    };

    struct PlatformTypeEntry {
        int air_specific_type = 0;
        double last_seen_sec = 0.0;
    };

    struct AwacsDonorEntry {
        std::uint32_t object_id = 0;
        std::uint32_t stn5 = 0;
        double last_seen_sec = 0.0;
    };

    struct CoalitionState {
        CoalitionEchoRegistry echo;
        std::unordered_set<std::uint32_t> native_sadl_tns;
        std::unordered_map<std::uint32_t, std::uint32_t> fallback_sender_sadl_tns;
        std::unordered_map<std::uint32_t, std::uint32_t> fallback_track_sadl_tns;
        std::unordered_map<std::string, std::uint32_t> non_octal_sadl_tns;
        std::unordered_map<std::uint32_t, double> native_sadl_air_objects;
        std::unordered_map<std::uint32_t, double> native_l16_air_objects;
        std::unordered_map<std::string, std::uint32_t> sadl_tn_to_sender_id;
        std::uint32_t next_fallback_sadl_tn = 06777u;
        std::uint32_t next_non_octal_sadl_tn = 03001u;
    };

    struct NodeState {
        NodeDescriptor desc;
        bool is_awacs = false;
        std::optional<double> last_heartbeat_tx_sec;
        std::optional<double> last_l16_heartbeat_tx_sec;
        std::optional<double> last_l16_donor_status_tx_sec;
        double tokens = 0.0;
        std::optional<double> last_token_refill_sec;

        std::unordered_map<std::uint32_t, L16PpliEntry> l16_pplis;
        std::unordered_map<std::uint64_t, L16AirTrackEntry> l16_air_tracks;
        std::unordered_map<std::string, MiniSpiEntry> mini_spis;
        std::unordered_map<std::uint32_t, std::string> fighter_sender_to_mini_spi_key;
        std::unordered_map<std::uint32_t, SadlPpliEntry> sadl_pplis;
        std::unordered_map<std::uint64_t, GroundTrackEntry> hostile_ground_markers;
        std::unordered_map<std::uint64_t, GroundTrackEntry> friendly_ground_groups;
        std::unordered_map<std::uint32_t, PlatformTypeEntry> platform_specific_types;
        std::unordered_map<std::uint32_t, std::uint32_t> sender_id_to_l16_stn;
        std::unordered_map<std::uint32_t, AwacsDonorEntry> awacs_donors;
        std::vector<TargetSorting> pending_target_sorting_clears;

        void clearDynamicState(double initial_tokens) noexcept;
    };

    void checkAndResetForTimeRewind(double now_sec);
    void resetForTimeRewind();
    CoalitionState& coalitionState(int coalition);
    std::optional<std::uint32_t> allocFallbackSadlTn(
        CoalitionState& coal, std::unordered_map<std::uint32_t, std::uint32_t>& map,
        std::uint32_t decimal_id);
    std::optional<std::uint32_t> resolveOrAllocSadlTn4(CoalitionState& coal,
                                                       std::string_view raw_tn,
                                                       bool& out_is_echo);
    const SadlPpliEntry* findA10PpliForMarker(const NodeState& node,
                                              std::uint32_t source_sadl_tn4,
                                              std::uint32_t sender_id) const noexcept;
    void expireNodeState(NodeState& node, double now_sec);
    void recordAwacsDonor(NodeState& node, std::uint32_t sender_id, std::uint32_t stn5,
                          double now_sec);
    std::uint32_t selectFlow5SenderId(const NodeState& node, double now_sec) const noexcept;
    bool isLockFieldActive(const AirTrack& track) const noexcept;
    void maybeLogJ91Diagnostic(std::uint32_t sender_id, const AirTrack& track,
                               std::string_view csv, double now_sec);
    std::optional<std::uint32_t> resolveFighterSadlTn(
        CoalitionState& coal, const NodeState& node, std::uint32_t sender_id,
        std::optional<std::uint32_t> sender_stn5);

    void handleLink16Ppli(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                          const EntityInfo& sender_info, const AirPpli& ppli, double now_sec);
    void handleLink16Status(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                            const EntityInfo& sender_info, const PlatformStatus& status,
                            double now_sec);
    void handleLink16TargetSorting(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                                   const TargetSorting& sorting, double now_sec);
    void handleLink16AirTrack(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                              const EntityInfo& sender_info, AirTrack track, std::string_view csv,
                              double now_sec);

    void handleSadlAirPpli(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                           const EntityInfo& sender_info, const AirPpli& ppli, double now_sec);
    void handleSadlGroundMarker(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                                const EntityInfo& sender_info, const GroundMarker& marker,
                                bool is_hostile, double now_sec);
    void stepNode(NodeState& node, double now_sec);

    BridgeConfig cfg_;
    IDatalinkCodec& codec_;
    IEntityLookup& entities_;
    ITxSink& sink_;
    LogFn diag_logger_;

    std::unordered_map<int, CoalitionState> coalitions_;
    std::map<std::uint32_t, NodeState> nodes_;
    BridgeStats stats_;

    bool has_last_step_ = false;
    double last_step_sec_ = 0.0;
    bool has_last_diag_log_ = false;
    double last_diag_log_sec_ = 0.0;
};

}  // namespace dcs_bridge
