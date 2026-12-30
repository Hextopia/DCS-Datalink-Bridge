#include "bridge_core.hpp"

#include "csv_utils.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <unordered_map>
#include <utility>

namespace dcs_bridge {
namespace {

constexpr double kCadenceEpsilonSec = 1e-9;
constexpr double kTokenEpsilon = 1e-9;
constexpr double kDiagLogMinIntervalSec = 2.0;
constexpr double kDualStackHoldSec = 2.5;
constexpr double kOwnshipSadlHoldSec = 3.0;
constexpr double kLeaseReclaimIntervalSec = 10.0;
constexpr double kTierHysteresisSec = 5.0;
constexpr double kDegToRad = 0.01745329251994329577;
constexpr double kEarthRadiusNm = 3440.065;
constexpr std::size_t kMaxPendingSortingClears = 16u;
constexpr int kDefaultA10FuelPercent = 100;
constexpr std::uint64_t kHostileStableKeyBit = 1ull << 63;

struct TransparentStringHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
};

double approxDistanceNm(double lat1_deg, double lon1_deg,
                        double lat2_deg, double lon2_deg) noexcept {
    if (!std::isfinite(lat1_deg) || !std::isfinite(lon1_deg) ||
        !std::isfinite(lat2_deg) || !std::isfinite(lon2_deg)) {
        return 0.0;
    }
    const double dlat = (lat2_deg - lat1_deg) * kDegToRad;
    const double mid_lat = 0.5 * (lat1_deg + lat2_deg) * kDegToRad;
    const double dlon = (lon2_deg - lon1_deg) * kDegToRad * std::cos(mid_lat);
    return kEarthRadiusNm * std::sqrt(dlat * dlat + dlon * dlon);
}

std::string_view extractCsvCol1(std::string_view csv) noexcept {
    const std::size_t first = csv.find(',');
    if (first == std::string_view::npos) return {};
    const std::size_t start = first + 1u;
    const std::size_t second = csv.find(',', start);
    return (second == std::string_view::npos) ? csv.substr(start) : csv.substr(start, second - start);
}

int identityPriority(int ident) noexcept {
    switch (ident) {
        case kIdentHostile: return 4;
        case kIdentSuspect: return 3;
        case kIdentPending: return 2;
        case kIdentUnknown: return 1;
        default: return 0;
    }
}

bool isDue(const std::optional<double>& last_tx_sec, double now_sec, double cadence_sec) noexcept {
    return !last_tx_sec.has_value() || (now_sec - *last_tx_sec) >= (cadence_sec - kCadenceEpsilonSec);
}

bool isOwnshipSadlTn(std::uint32_t tn4) noexcept {
    return tn4 >= kBridgeOwnshipSadlTnMin && tn4 <= kBridgeOwnshipSadlTnMax;
}

bool areAllFinite(const std::array<double, 11>& values) noexcept {
    for (double v : values) {
        if (!std::isfinite(v)) return false;
    }
    return true;
}

template <typename Map, typename Pred>
std::size_t eraseExpired(Map& map, Pred&& should_erase) {
    std::size_t removed = 0u;
    for (auto it = map.begin(); it != map.end();) {
        if (should_erase(it->second)) {
            it = map.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

template <typename Map>
std::size_t eraseTimedExpired(Map& map, double now_sec, double ttl_sec) {
    return eraseExpired(map, [&](const auto& entry) {
        return (now_sec - entry.last_seen_sec) >= ttl_sec;
    });
}

int refillTokenBucket(double& tokens, std::optional<double>& last_refill_sec,
                      double now_sec, double rate_per_sec, int burst_cap) noexcept {
    const double cap = static_cast<double>(burst_cap);
    if (!last_refill_sec.has_value()) {
        tokens = cap;
    } else {
        const double dt = std::max(0.0, now_sec - *last_refill_sec);
        tokens = std::min(cap, tokens + dt * rate_per_sec);
    }
    last_refill_sec = now_sec;
    return std::min(static_cast<int>(std::floor(tokens + kTokenEpsilon)), burst_cap);
}

template <typename Map, typename Key>
bool isFreshEntry(const Map& map, const Key& key, double now_sec, double ttl_sec) noexcept {
    const auto it = map.find(key);
    return it != map.end() && (now_sec - it->second.last_seen_sec) < ttl_sec;
}

template <typename T>
void pushBoundedClear(std::vector<T>& vec, T item) {
    if (vec.size() >= kMaxPendingSortingClears) {
        vec.erase(vec.begin());
    }
    vec.push_back(std::move(item));
}

template <typename T>
void eraseMarkedIndices(std::vector<T>& vec, std::uint16_t mask) {
    if (mask == 0u) return;
    for (int idx = static_cast<int>(kMaxPendingSortingClears) - 1; idx >= 0; --idx) {
        if ((mask & (1u << idx)) != 0u && static_cast<std::size_t>(idx) < vec.size()) {
            vec.erase(vec.begin() + idx);
        }
    }
}

AirPpli makeOwnshipAirPpli(const NodeDescriptor& desc, std::string tn_octal, bool is_c2) {
    return AirPpli{std::move(tn_octal), kPlatFighter, desc.lat_deg, desc.lon_deg, desc.alt_ft,
                   desc.course_deg, desc.speed_kt, sanitizeCallsign(desc.callsign),
                   desc.object_id, is_c2};
}

}  // namespace

struct BridgeCore::Impl {
    enum class CandidateKind : int {
        Heartbeat = 0,
        L16DonorHeartbeat,
        L16DonorStatus,
        Flow1SadlPpli,
        Flow4L16Ppli,
        Flow4L16Status,
        Flow4L16SurvTrack,
        Flow3MiniSpi,
        Flow3MiniSpiClear,
        Flow5aTargetSortingClear,
        Flow5aHostileGround,
        Flow5aTargetSorting,
        Flow2SadlAirTrack,
        Flow5bFriendlyGround,
    };

    struct TxCandidate {
        TxPriority priority = TxPriority::Heartbeat;
        CandidateKind kind = CandidateKind::Heartbeat;
        double sort_last_tx_sec = 0.0;
        std::uint64_t key = 0u;
        TxChannel channel = TxChannel::Sadl;
        std::uint32_t sender_id = 0u;
        const void* item = nullptr;
        std::optional<double>* stamp_on_tx = nullptr;
    };

    template <typename V>
    struct TimedValue {
        V value{};
        double last_seen_sec = 0.0;
    };

    struct L16PpliEntry {
        AirPpli ppli;
        std::uint32_t sadl_tn4 = 0u;
        double first_seen_sec = 0.0;
        double last_seen_sec = 0.0;
        std::optional<double> last_tx_sec;
        bool hold_for_dual_stack_check = false;
        bool is_awacs = false;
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
        bool is_ground_target_sorting = false;
        bool sent_initial_create = false;
    };

    struct SadlPpliEntry {
        AirPpli ppli;
        std::uint32_t l16_stn5 = 0u;
        double last_seen_sec = 0.0;
        std::optional<double> last_ppli_tx_sec;
        std::optional<double> last_status_tx_sec;
        std::optional<double> last_surv_tx_sec;
    };

    struct GroundTrackEntry {
        AirTrack track;
        std::uint32_t track_tn5 = 0u;
        std::uint32_t lead_sender_id = 0u;
        std::uint32_t resolved_target_object_id = 0u;
        std::uint32_t source_sadl_tn4 = 0u;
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
        std::uint32_t object_id = 0u;
        std::uint32_t stn5 = 0u;
        double last_seen_sec = 0.0;
    };

    struct CoalitionState {
        CoalitionEchoRegistry echo;
        std::unordered_map<std::uint32_t, TimedValue<std::uint32_t>> native_sadl_air_objects;
        std::unordered_map<std::uint32_t, TimedValue<std::uint32_t>> native_l16_air_objects;
        std::unordered_map<std::string, TimedValue<std::uint32_t>,
                           TransparentStringHash, std::equal_to<>> sadl_tn_to_sender_id;
        double coal_tokens = 0.0;
        std::optional<double> last_coal_refill_sec;
        std::optional<double> last_reclaim_sec;
        std::size_t rr_node_offset = 0u;
    };

    struct NodeState {
        NodeDescriptor desc;
        bool is_awacs = false;
        double first_added_sec = -1.0;
        std::optional<double> last_heartbeat_tx_sec;
        std::optional<double> last_l16_heartbeat_tx_sec;
        std::optional<double> last_l16_donor_status_tx_sec;
        double tokens = 0.0;
        std::optional<double> last_token_refill_sec;
        std::unordered_map<std::uint32_t, L16PpliEntry> l16_pplis;
        std::unordered_map<std::uint64_t, L16AirTrackEntry> l16_air_tracks;
        std::unordered_map<std::uint32_t, MiniSpiEntry> mini_spis;
        std::unordered_map<std::uint32_t, std::uint32_t> fighter_sender_to_mini_spi_tn;
        std::unordered_map<std::uint32_t, SadlPpliEntry> sadl_pplis;
        std::unordered_map<std::uint64_t, GroundTrackEntry> hostile_ground_markers;
        std::unordered_map<std::uint64_t, GroundTrackEntry> friendly_ground_groups;
        std::unordered_map<std::uint32_t, PlatformTypeEntry> platform_specific_types;
        std::unordered_map<std::uint32_t, TimedValue<std::uint32_t>> sender_id_to_l16_stn;
        std::unordered_map<std::uint32_t, AwacsDonorEntry> awacs_donors;
        std::vector<TargetSorting> pending_target_sorting_clears;
        std::vector<MiniSpi> pending_mini_spi_clears;

        void clearDynamicState(double initial_tokens) noexcept {
            NodeState fresh;
            fresh.desc = std::move(desc);
            fresh.tokens = initial_tokens;
            *this = std::move(fresh);
        }
    };

    struct ResolvedA10L16Origin {
        std::string stn_octal5;
        std::uint32_t stn5 = 0u;
        std::uint32_t object_id = 0u;
    };

    Impl(BridgeConfig cfg, IDatalinkCodec& codec, IEntityLookup& entities, ITxSink& sink)
        : cfg_(std::move(cfg)), codec_(codec), entities_(entities), sink_(sink) {
        normalizeConfig(cfg_);
    }

    void reset() {
        coalitions_.clear();
        nodes_.clear();
        stats_ = BridgeStats{};
        last_step_sec_.reset();
        last_diag_log_sec_.reset();
        last_tier_change_sec_.reset();
        load_tier_ = 0;
        active_players_ = 0u;
        ewma_step_us_ = 0.0;
    }

    void configure(const BridgeConfig& cfg) {
        cfg_ = cfg;
        normalizeConfig(cfg_);
        const double cap = static_cast<double>(cfg_.max_tx_burst_per_tick);
        const double coal_cap = static_cast<double>(cfg_.coalition_max_tx_burst_per_tick);
        for (auto& [id, node] : nodes_) {
            (void)id;
            node.tokens = std::min(node.tokens, cap);
            if (!cfg_.bridge_friendly_ground_to_l16) node.friendly_ground_groups.clear();
        }
        for (auto& [cid, coal] : coalitions_) {
            (void)cid;
            coal.coal_tokens = std::min(coal.coal_tokens, coal_cap);
        }
    }

    void setDiagnosticLogger(LogFn fn) {
        diag_logger_ = std::move(fn);
    }

    void setRuntimeTelemetry(std::uint32_t active_players, std::uint64_t last_step_us) noexcept {
        active_players_ = active_players;
        stats_.active_players = static_cast<std::uint64_t>(active_players);
        stats_.last_step_us = last_step_us;
        stats_.max_step_us = std::max(stats_.max_step_us, last_step_us);
        const double sample = static_cast<double>(last_step_us);
        ewma_step_us_ = (ewma_step_us_ <= 0.0) ? sample : (0.7 * ewma_step_us_ + 0.3 * sample);
    }

    void addOrUpdateNode(const NodeDescriptor& desc) {
        if (desc.coalition == kCoalitionNeutral) {
            ++stats_.dropped_neutral;
            return;
        }
        if (desc.coalition != kCoalitionRed && desc.coalition != kCoalitionBlue) {
            ++stats_.dropped_coalition;
            return;
        }
        if (!bridgeOwnshipSadlTn(desc.slot).has_value() ||
            !bridgeOwnshipL16Stn(desc.slot).has_value()) {
            return;
        }
        const double initial_tokens = static_cast<double>(cfg_.max_tx_burst_per_tick);
        auto it = nodes_.find(desc.object_id);
        if (it == nodes_.end()) {
            NodeState state;
            state.desc = desc;
            state.tokens = initial_tokens;
            nodes_.emplace(desc.object_id, std::move(state));
        } else {
            if (it->second.desc.coalition != desc.coalition) {
                it->second.clearDynamicState(initial_tokens);
            }
            it->second.desc = desc;
        }
        stats_.active_nodes = static_cast<std::uint64_t>(nodes_.size());
    }

    void removeNode(std::uint32_t object_id) {
        nodes_.erase(object_id);
        stats_.active_nodes = static_cast<std::uint64_t>(nodes_.size());
    }

    void checkAndResetForTimeRewind(double now_sec) {
        if (last_step_sec_.has_value() && now_sec < *last_step_sec_) {
            resetForTimeRewind();
            last_step_sec_ = now_sec;
        }
    }

    void resetForTimeRewind() {
        coalitions_.clear();
        const double initial_tokens = static_cast<double>(cfg_.max_tx_burst_per_tick);
        for (auto& [id, node] : nodes_) {
            (void)id;
            node.clearDynamicState(initial_tokens);
        }
        last_diag_log_sec_.reset();
        last_tier_change_sec_.reset();
        load_tier_ = 0;
        stats_.load_tier = 0u;
    }

    void updateLoadTier(double now_sec) {
        if (!cfg_.adaptive_load_shedding) {
            load_tier_ = 0;
            stats_.load_tier = 0u;
            return;
        }
        int target_tier = 0;
        if ((cfg_.degrade_tier2_player_threshold > 0 &&
             active_players_ >= static_cast<std::uint32_t>(cfg_.degrade_tier2_player_threshold)) ||
            ewma_step_us_ >= static_cast<double>(cfg_.step_budget_crit_us)) {
            target_tier = 2;
        } else if ((cfg_.degrade_tier1_player_threshold > 0 &&
                    active_players_ >= static_cast<std::uint32_t>(cfg_.degrade_tier1_player_threshold)) ||
                   ewma_step_us_ >= static_cast<double>(cfg_.step_budget_warn_us)) {
            target_tier = 1;
        }

        int next_tier = load_tier_;
        if (target_tier > load_tier_) {
            next_tier = target_tier;
            last_tier_change_sec_ = now_sec;
        } else if (target_tier < load_tier_ &&
                   (!last_tier_change_sec_.has_value() ||
                    (now_sec - *last_tier_change_sec_) >= kTierHysteresisSec)) {
            next_tier = load_tier_ - 1;
            last_tier_change_sec_ = now_sec;
        }

        if (next_tier != load_tier_) {
            if (diag_logger_) {
                diag_logger_(formatStr("Load tier changed %d -> %d (players=%u ewma_step_us=%llu)",
                                       load_tier_, next_tier, active_players_,
                                       static_cast<unsigned long long>(ewma_step_us_)));
            }
            load_tier_ = next_tier;
            stats_.load_tier = static_cast<std::uint64_t>(load_tier_);
        }
    }

    bool isFlow5bEnabled() const noexcept {
        if (!cfg_.bridge_friendly_ground_to_l16) return false;
        if (cfg_.adaptive_load_shedding && load_tier_ >= 1) return false;
        return cfg_.prune_feature5b_player_threshold <= 0 ||
               active_players_ < static_cast<std::uint32_t>(cfg_.prune_feature5b_player_threshold);
    }

    void recordFlow5bDrop() noexcept {
        if (cfg_.bridge_friendly_ground_to_l16) {
            ++stats_.shed_load_tier;
        } else {
            ++stats_.dropped_flow_disabled;
        }
    }

    template <typename Fn>
    void forEachCoalitionNode(int coalition, Fn&& fn) {
        for (auto& [nid, n] : nodes_) {
            (void)nid;
            if (n.desc.coalition == coalition) fn(n);
        }
    }

    static void populateGroundTrack(GroundTrackEntry& entry, std::uint32_t tn5,
                                    std::uint32_t sender_id, int ident,
                                    const GroundMarker& m, double now_sec) {
        entry.track_tn5 = tn5;
        entry.lead_sender_id = sender_id;
        entry.track.track_tn_octal = formatOctal5(tn5);
        entry.track.identity = ident;
        entry.track.platform = m.platform;
        entry.track.air_specific_type = 0;
        entry.track.lat_deg = m.lat_deg;
        entry.track.lon_deg = m.lon_deg;
        entry.track.alt_ft = m.alt_ft;
        entry.track.course_deg = 0.0;
        entry.track.speed_kt = 0.0;
        entry.last_seen_sec = now_sec;
    }

    double cadenceScaleForTier(bool critical) const noexcept {
        if (load_tier_ <= 0) return 1.0;
        if (load_tier_ == 1) return critical ? 1.0 : 1.75;
        return critical ? 1.25 : 3.0;
    }

    int effectiveMaxAirTracks() const noexcept {
        return (load_tier_ >= 2) ? std::max(4, cfg_.max_air_tracks / 2) : cfg_.max_air_tracks;
    }

    double effectiveMaxAirTrackRangeNm() const noexcept {
        if (cfg_.max_air_track_range_nm <= 0.0) return 0.0;
        return (load_tier_ >= 2) ? (cfg_.max_air_track_range_nm * 0.65) : cfg_.max_air_track_range_nm;
    }

    CoalitionState& coalitionState(int coalition) {
        return coalitions_[coalition];
    }

    void reclaimCoalitionLeases(CoalitionState& coal, double now_sec) {
        if (coal.last_reclaim_sec.has_value() &&
            (now_sec - *coal.last_reclaim_sec) < kLeaseReclaimIntervalSec) {
            return;
        }
        coal.last_reclaim_sec = now_sec;
        const double lease_ttl = std::max(60.0, 2.0 * cfg_.track_expiry_sec);
        stats_.reclaimed_tns += static_cast<std::uint64_t>(coal.echo.reclaimStaleLeases(now_sec, lease_ttl));
        eraseTimedExpired(coal.sadl_tn_to_sender_id, now_sec, lease_ttl);
        eraseTimedExpired(coal.native_sadl_air_objects, now_sec, lease_ttl);
        eraseTimedExpired(coal.native_l16_air_objects, now_sec, lease_ttl);
    }

    void rekeyNodeMiniSpi(NodeState& node, std::uint32_t old_tn4, std::uint32_t new_tn4) {
        if (old_tn4 == new_tn4) return;
        for (auto& [obj_id, mapped_tn] : node.fighter_sender_to_mini_spi_tn) {
            (void)obj_id;
            if (mapped_tn == old_tn4) mapped_tn = new_tn4;
        }
        const auto spi_it = node.mini_spis.find(old_tn4);
        if (spi_it == node.mini_spis.end()) return;
        MiniSpiEntry moved = std::move(spi_it->second);
        node.mini_spis.erase(spi_it);
        if (moved.sent_initial_create) enqueueMiniSpiClear(node, moved.spi);
        moved.spi.fighter_sadl_tn_octal4 = formatOctal4(new_tn4);
        moved.sent_initial_create = false;
        moved.last_tx_sec.reset();
        const auto existing_it = node.mini_spis.find(new_tn4);
        if (existing_it == node.mini_spis.end() ||
            moved.last_seen_sec >= existing_it->second.last_seen_sec) {
            node.mini_spis[new_tn4] = std::move(moved);
        }
    }

    void applyRemappedFighterSadlTn(NodeState& n, std::uint32_t old_tn4, std::uint32_t new_tn4) {
        if (old_tn4 == new_tn4) return;
        const std::string old_key = formatOctal4(old_tn4);
        const std::string new_key = formatOctal4(new_tn4);
        rekeyNodeMiniSpi(n, old_tn4, new_tn4);
        for (auto& [tkey, trk_entry] : n.l16_air_tracks) {
            (void)tkey;
            if (trk_entry.track.sender_tn_octal == old_key) trk_entry.track.sender_tn_octal = new_key;
        }
    }

    void updateRemappedL16Ppli(NodeState& n, L16PpliEntry& entry, std::uint32_t new_tn4) {
        const std::uint32_t old_tn4 = entry.sadl_tn4;
        entry.sadl_tn4 = new_tn4;
        entry.ppli.tn_octal = formatOctal4(new_tn4);
        applyRemappedFighterSadlTn(n, old_tn4, new_tn4);
    }

    void remapBridgedSadlTnInCoalition(int coalition, std::uint32_t displaced_tn4, double now_sec) {
        CoalitionState& coal = coalitionState(coalition);
        const std::string old_key = formatOctal4(displaced_tn4);
        forEachCoalitionNode(coalition, [&](NodeState& n) {
            for (auto& [stn5, l16_entry] : n.l16_pplis) {
                if (l16_entry.sadl_tn4 != displaced_tn4) continue;
                const bool allow_group_join = (!cfg_.prevent_sadl_group_join && !l16_entry.is_awacs);
                const auto new_tn4 = coal.echo.mapL16ToSadlTn(stn5, false, now_sec, allow_group_join);
                if (new_tn4.has_value() && *new_tn4 != displaced_tn4) {
                    updateRemappedL16Ppli(n, l16_entry, *new_tn4);
                }
            }
            for (auto& [tkey, trk_entry] : n.l16_air_tracks) {
                if (trk_entry.track.track_tn_octal != old_key) continue;
                const auto l16_trk = static_cast<std::uint32_t>(tkey >> 1);
                if (const auto new_tn4 = coal.echo.mapL16ToSadlTn(l16_trk, true, now_sec);
                    new_tn4.has_value() && *new_tn4 != displaced_tn4) {
                    trk_entry.track.track_tn_octal = formatOctal4(*new_tn4);
                }
            }
        });
    }

    bool maybeReclaimCollidingNativeSadlTn(CoalitionState& coal, const NodeState& node,
                                           std::uint32_t sender_id, const EntityInfo& sender_info,
                                           std::uint32_t tn4, double now_sec) {
        const bool native_non_l16 =
            (sender_id != 0u && sender_id != node.desc.object_id &&
             !nodes_.contains(sender_id) && !sender_info.has_link16 && !sender_info.is_awacs);
        if (!native_non_l16 || tn4 == 0u || isOwnshipSadlTn(tn4) || !coal.echo.isEchoSadlTn(tn4)) {
            return false;
        }
        if (coal.echo.claimNativeSadlTn(tn4)) {
            remapBridgedSadlTnInCoalition(node.desc.coalition, tn4, now_sec);
        }
        return true;
    }

    std::optional<std::uint32_t> resolveOrAllocSadlTn4(CoalitionState& coal,
                                                       std::string_view raw_tn,
                                                       double now_sec, bool& out_is_echo) {
        out_is_echo = false;
        if (const auto sadl_tn4 = parseOctal(raw_tn, 4u); sadl_tn4.has_value()) {
            if (coal.echo.isEchoSadlTn(*sadl_tn4)) {
                out_is_echo = true;
                return std::nullopt;
            }
            return sadl_tn4;
        }
        if (!isValidSadlId(raw_tn)) return std::nullopt;
        return coal.echo.resolveOrAllocNativeSadlTn(raw_tn, 0u, now_sec);
    }

    const SadlPpliEntry* findA10PpliForMarker(const NodeState& node,
                                              std::uint32_t source_sadl_tn4,
                                              std::uint32_t sender_id) const noexcept {
        if (source_sadl_tn4 != 0u) {
            if (const auto it = node.sadl_pplis.find(source_sadl_tn4); it != node.sadl_pplis.end()) {
                return &it->second;
            }
        }
        if (sender_id != 0u) {
            for (const auto& [tn4, entry] : node.sadl_pplis) {
                (void)tn4;
                if (entry.ppli.object_id == sender_id) return &entry;
            }
        }
        return nullptr;
    }

    std::optional<ResolvedA10L16Origin> resolveA10L16OriginForMarker(
        const NodeState& node, const CoalitionState& coal,
        std::uint32_t source_sadl_tn4, std::uint32_t sender_id, double now_sec) const {
        if (const SadlPpliEntry* a10_ppli = findA10PpliForMarker(node, source_sadl_tn4, sender_id)) {
            if (a10_ppli->l16_stn5 != 0u) {
                return ResolvedA10L16Origin{a10_ppli->ppli.tn_octal, a10_ppli->l16_stn5,
                                            a10_ppli->ppli.object_id};
            }
        }
        std::uint32_t obj_id = sender_id;
        if (obj_id == 0u && source_sadl_tn4 != 0u) {
            const std::string key = formatOctal4(source_sadl_tn4);
            if (const auto map_it = coal.sadl_tn_to_sender_id.find(key);
                map_it != coal.sadl_tn_to_sender_id.end()) {
                obj_id = map_it->second.value;
            }
        }
        if (obj_id != 0u) {
            if (const auto it = coal.native_l16_air_objects.find(obj_id);
                it != coal.native_l16_air_objects.end() &&
                (now_sec - it->second.last_seen_sec) < cfg_.track_expiry_sec &&
                it->second.value != 0u) {
                return ResolvedA10L16Origin{formatOctal5(it->second.value), it->second.value, obj_id};
            }
        }
        return std::nullopt;
    }

    TargetSorting buildA10SpiTargetSorting(const ResolvedA10L16Origin& origin,
                                           const GroundTrackEntry* existing,
                                           bool active) const {
        const bool correlate_j23 =
            cfg_.a10_spi_emit_j23_fallback || cfg_.a10_spi_l16_sorting_env != kTargetSortingEnvPoint;
        TargetSorting ts{};
        ts.mode = active ? kTargetSortingActiveMode : kTargetSortingClearMode;
        ts.environment = cfg_.a10_spi_l16_sorting_env;
        ts.identity = correlate_j23 ? kIdentHostile : kIdentPending;
        if (!correlate_j23) {
            ts.raw_target_tn_override = makeL16PointTn(origin.stn5 & 07777u, 0u);
        } else if (existing != nullptr) {
            ts.target_tn_octal5 = existing->track.track_tn_octal;
        }
        if (active && existing != nullptr) {
            ts.lat_deg = existing->track.lat_deg;
            ts.lon_deg = existing->track.lon_deg;
            ts.alt_ft = existing->track.alt_ft;
        }
        ts.sender_stn_octal5 = origin.stn_octal5;
        ts.sender_object_id = origin.object_id;
        ts.target_object_id =
            (cfg_.a10_spi_resolve_target_object && existing != nullptr)
                ? existing->resolved_target_object_id
                : 0u;
        return ts;
    }

    void enqueueMiniSpiClear(NodeState& node, const MiniSpi& spi) {
        if (spi.fighter_sadl_tn_octal4.empty()) return;
        MiniSpi cancel_spi{};
        cancel_spi.fighter_sadl_tn_octal4 = spi.fighter_sadl_tn_octal4;
        cancel_spi.lat_deg = spi.lat_deg;
        cancel_spi.lon_deg = spi.lon_deg;
        cancel_spi.action = kSadlMiniSpiActionCancel;
        cancel_spi.target_index = spi.target_index;
        pushBoundedClear(node.pending_mini_spi_clears, std::move(cancel_spi));
    }

    void expireNodeState(NodeState& node, double now_sec) {
        eraseTimedExpired(node.l16_pplis, now_sec, cfg_.track_expiry_sec);
        eraseTimedExpired(node.l16_air_tracks, now_sec, cfg_.track_expiry_sec);
        eraseExpired(node.mini_spis, [&](const MiniSpiEntry& e) {
            if ((now_sec - e.last_seen_sec) >= cfg_.mini_spi_expiry_sec) {
                if (e.sent_initial_create) enqueueMiniSpiClear(node, e.spi);
                return true;
            }
            return false;
        });
        eraseExpired(node.fighter_sender_to_mini_spi_tn, [&](std::uint32_t tn4) {
            return !node.mini_spis.contains(tn4);
        });
        eraseTimedExpired(node.sadl_pplis, now_sec, cfg_.track_expiry_sec);
        eraseTimedExpired(node.hostile_ground_markers, now_sec, cfg_.track_expiry_sec);
        if (!cfg_.bridge_friendly_ground_to_l16) {
            node.friendly_ground_groups.clear();
        } else {
            eraseTimedExpired(node.friendly_ground_groups, now_sec, cfg_.track_expiry_sec);
        }
        eraseTimedExpired(node.platform_specific_types, now_sec, cfg_.track_expiry_sec);
        eraseExpired(node.awacs_donors, [&](const AwacsDonorEntry& e) {
            return (now_sec - e.last_seen_sec) > cfg_.track_expiry_sec;
        });
        eraseTimedExpired(node.sender_id_to_l16_stn, now_sec,
                          std::max(60.0, 2.0 * cfg_.track_expiry_sec));
    }

    void recordAwacsDonor(NodeState& node, std::uint32_t sender_id, std::uint32_t stn5,
                          double now_sec) {
        if (sender_id == node.desc.object_id) node.is_awacs = true;
        auto& donor = node.awacs_donors[sender_id];
        donor.object_id = sender_id;
        if (stn5 != 0u) donor.stn5 = stn5;
        donor.last_seen_sec = now_sec;
    }

    std::uint32_t selectFlow5SenderId(const NodeState& node, double now_sec) const noexcept {
        if (node.is_awacs) return node.desc.object_id;
        std::uint32_t best_id = 0u;
        double best_seen = -std::numeric_limits<double>::infinity();
        for (const auto& [donor_id, donor] : node.awacs_donors) {
            if ((now_sec - donor.last_seen_sec) <= cfg_.track_expiry_sec &&
                (donor.last_seen_sec > best_seen ||
                 (donor.last_seen_sec == best_seen && (best_id == 0u || donor_id < best_id)))) {
                best_seen = donor.last_seen_sec;
                best_id = donor_id;
            }
        }
        return best_id != 0u ? best_id : node.desc.object_id;
    }

    bool isLockFieldActive(const AirTrack& track) const noexcept {
        if (cfg_.lock_field_index < 0 || cfg_.lock_field_index > 10) return true;
        if (!track.has_j91_fields) return false;
        const double field_val = track.j91_fields[static_cast<std::size_t>(cfg_.lock_field_index)];
        if (!std::isfinite(field_val)) return false;
        if (cfg_.lock_field_mask != 0u) {
            constexpr double kMaxUint32 = static_cast<double>(std::numeric_limits<std::uint32_t>::max());
            return field_val >= 0.0 && field_val <= kMaxUint32 &&
                   (static_cast<std::uint32_t>(field_val) & cfg_.lock_field_mask) != 0u;
        }
        return field_val != 0.0;
    }

    void maybeLogJ91Diagnostic(std::uint32_t sender_id, const AirTrack& track,
                               std::string_view csv, double now_sec) {
        if (!cfg_.log_j91_diagnostics || !diag_logger_) return;
        if (last_diag_log_sec_.has_value() &&
            (now_sec - *last_diag_log_sec_) < (kDiagLogMinIntervalSec - kCadenceEpsilonSec)) {
            return;
        }
        last_diag_log_sec_ = now_sec;
        std::string msg = formatStr("J91 sender=%u src_tn=%s trk_tn=%s csv=%.*s fields=[",
                                    sender_id, track.sender_tn_octal.c_str(),
                                    track.track_tn_octal.c_str(),
                                    static_cast<int>(csv.size()), csv.data());
        for (std::size_t i = 0; i < track.j91_fields.size(); ++i) {
            if (i != 0u) msg.push_back(',');
            msg += formatStr("%.6g", track.j91_fields[i]);
        }
        msg.push_back(']');
        diag_logger_(msg);
    }

    std::optional<std::uint32_t> resolveFighterSadlTn(
        CoalitionState& coal, const NodeState& node, std::uint32_t sender_id,
        std::optional<std::uint32_t> sender_stn5, double now_sec,
        bool sender_is_awacs = false) {
        if (sender_id != 0u) {
            if (const auto it = coal.native_sadl_air_objects.find(sender_id);
                it != coal.native_sadl_air_objects.end() &&
                (now_sec - it->second.last_seen_sec) < cfg_.track_expiry_sec) {
                return it->second.value;
            }
        }
        const bool allow_group_join = (!cfg_.prevent_sadl_group_join && !sender_is_awacs);
        if (sender_stn5.has_value()) {
            return coal.echo.mapL16ToSadlTn(*sender_stn5, false, now_sec, allow_group_join);
        }
        if (const auto it = node.sender_id_to_l16_stn.find(sender_id);
            it != node.sender_id_to_l16_stn.end()) {
            return coal.echo.mapL16ToSadlTn(it->second.value, false, now_sec, allow_group_join);
        }
        return coal.echo.allocFallbackSadlTn(sender_id, false, now_sec);
    }

    void upsertSadlTnSender(CoalitionState& coal, std::string_view raw_tn,
                            std::uint32_t sender_id, double now_sec) {
        if (auto it = coal.sadl_tn_to_sender_id.find(raw_tn);
            it != coal.sadl_tn_to_sender_id.end()) {
            it->second = TimedValue<std::uint32_t>{sender_id, now_sec};
        } else {
            coal.sadl_tn_to_sender_id.emplace(std::string(raw_tn),
                                             TimedValue<std::uint32_t>{sender_id, now_sec});
        }
    }

    void onLink16Message(std::uint32_t node_object_id, std::uint32_t sender_id,
                         std::string_view csv, double now_sec) {
        if (!cfg_.enable_bridge) {
            ++stats_.dropped_flow_disabled;
            return;
        }
        auto node_it = nodes_.find(node_object_id);
        if (node_it == nodes_.end() || !std::isfinite(now_sec)) return;
        checkAndResetForTimeRewind(now_sec);
        NodeState& node = node_it->second;
        ++stats_.rx_l16;

        if ((!cfg_.enable_feature1_l16_ppli_to_sadl && csv.starts_with("TADIL J,16,")) ||
            (!cfg_.enable_feature2_l16_tracks_to_sadl && csv.starts_with("TADIL J,23,")) ||
            (!cfg_.enable_feature3_l16_target_sorting_to_sadl && csv.starts_with("TADIL J,54,"))) {
            ++stats_.dropped_flow_disabled;
            return;
        }

        DecodedLink16 msg = codec_.decodeLink16(csv, sender_id);
        if (msg.kind == DecodedLink16::Kind::None) {
            if (csv.starts_with("TADIL J,91")) {
                const auto sender_info = entities_.lookupSender(sender_id, 0.0, 0.0);
                if (sender_info.has_value() && sender_info->coalition != node.desc.coalition) {
                    ++stats_.dropped_coalition;
                } else {
                    ++stats_.dropped_malformed_j91;
                }
            }
            return;
        }

        const double lat_deg = (msg.kind == DecodedLink16::Kind::Ppli) ? msg.ppli.lat_deg : 0.0;
        const double lon_deg = (msg.kind == DecodedLink16::Kind::Ppli) ? msg.ppli.lon_deg : 0.0;
        const auto sender_info = entities_.lookupSender(sender_id, lat_deg, lon_deg);
        if (!sender_info.has_value() || sender_info->coalition == kCoalitionNeutral ||
            sender_info->coalition != node.desc.coalition) {
            ++stats_.dropped_coalition;
            return;
        }

        CoalitionState& coal = coalitionState(node.desc.coalition);
        switch (msg.kind) {
            case DecodedLink16::Kind::Ppli:
                handleLink16Ppli(node, coal, sender_id, *sender_info, msg.ppli, now_sec);
                break;
            case DecodedLink16::Kind::PlatformStatus:
                handleLink16Status(node, coal, sender_id, *sender_info, msg.status, now_sec);
                break;
            case DecodedLink16::Kind::TargetSorting:
                handleLink16TargetSorting(node, coal, sender_id, msg.sorting, now_sec);
                break;
            case DecodedLink16::Kind::AirTrack:
                handleLink16AirTrack(node, coal, sender_id, *sender_info, std::move(msg.track), csv,
                                     now_sec);
                break;
            case DecodedLink16::Kind::None:
                break;
        }
    }

    void handleLink16Ppli(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                          const EntityInfo& sender_info, const AirPpli& ppli, double now_sec) {
        const auto stn5 = parseOctal(ppli.tn_octal, 5u);
        if (!stn5.has_value()) return;
        if (coal.echo.isEchoL16Stn(*stn5)) {
            ++stats_.dropped_echo;
            return;
        }
        if (sender_info.is_awacs) recordAwacsDonor(node, sender_id, *stn5, now_sec);

        const bool allow_group_join = (!cfg_.prevent_sadl_group_join && !sender_info.is_awacs);
        const auto sadl_tn4 = coal.echo.mapL16ToSadlTn(*stn5, false, now_sec, allow_group_join);
        if (!sadl_tn4.has_value()) return;

        const std::uint32_t effective_object_id = ppli.object_id != 0u ? ppli.object_id : sender_id;
        const bool sender_is_subject = (ppli.object_id == 0u || ppli.object_id == sender_id);
        if (sender_is_subject) {
            node.sender_id_to_l16_stn[sender_id] = TimedValue<std::uint32_t>{*stn5, now_sec};
        }
        node.sender_id_to_l16_stn[effective_object_id] = TimedValue<std::uint32_t>{*stn5, now_sec};

        auto rekeyForSender = [&](std::uint32_t obj_id) {
            const auto it = node.fighter_sender_to_mini_spi_tn.find(obj_id);
            if (it == node.fighter_sender_to_mini_spi_tn.end()) return;
            const std::uint32_t old_tn = it->second;
            node.fighter_sender_to_mini_spi_tn.erase(it);
            rekeyNodeMiniSpi(node, old_tn, *sadl_tn4);
        };
        rekeyForSender(effective_object_id);
        if (sender_is_subject && effective_object_id != sender_id) rekeyForSender(sender_id);

        if (effective_object_id != 0u) {
            coal.native_l16_air_objects[effective_object_id] = TimedValue<std::uint32_t>{*stn5, now_sec};
            forEachCoalitionNode(node.desc.coalition, [&](NodeState& n) {
                eraseExpired(n.sadl_pplis, [&](const SadlPpliEntry& e) {
                    return e.ppli.object_id == effective_object_id;
                });
            });
        }
        if (effective_object_id == node.desc.object_id) return;
        if (effective_object_id != 0u &&
            isFreshEntry(coal.native_sadl_air_objects, effective_object_id, now_sec, cfg_.track_expiry_sec)) {
            return;
        }

        int platform = (ppli.platform != 0) ? ppli.platform : kPlatFighter;
        if (const auto type_it = node.platform_specific_types.find(*stn5);
            type_it != node.platform_specific_types.end() &&
            (now_sec - type_it->second.last_seen_sec) < cfg_.track_expiry_sec) {
            platform = mapAirSpecificTypeToSadlPlatform(type_it->second.air_specific_type);
        }

        const bool is_new = !node.l16_pplis.contains(*stn5);
        auto& entry = node.l16_pplis[*stn5];
        if (is_new) {
            entry.first_seen_sec = now_sec;
            entry.hold_for_dual_stack_check =
                (!sender_info.is_player && (sender_info.has_link16 || sender_info.is_awacs));
        } else if (sender_info.is_player) {
            entry.hold_for_dual_stack_check = false;
        }
        entry.sadl_tn4 = *sadl_tn4;
        entry.ppli = {formatOctal4(*sadl_tn4), platform, ppli.lat_deg, ppli.lon_deg, ppli.alt_ft,
                      ppli.course_deg, ppli.speed_kt, sanitizeCallsignWithFallback(ppli.callsign, "FTR"),
                      effective_object_id, false};
        entry.is_awacs = sender_info.is_awacs;
        entry.last_seen_sec = now_sec;
    }

    void handleLink16Status(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                            const EntityInfo& sender_info, const PlatformStatus& status,
                            double now_sec) {
        const auto stn5 = parseOctal(status.stn_octal5, 5u);
        if (!stn5.has_value()) return;
        if (coal.echo.isEchoL16Stn(*stn5)) {
            ++stats_.dropped_echo;
            return;
        }
        node.platform_specific_types[*stn5] = PlatformTypeEntry{status.air_specific_type, now_sec};
        const auto mapped_it = node.sender_id_to_l16_stn.find(sender_id);
        const bool sender_owns_stn =
            mapped_it != node.sender_id_to_l16_stn.end() && mapped_it->second.value == *stn5;
        if (sender_info.is_awacs || (status.air_specific_type == kAirSpecificE3 && sender_owns_stn)) {
            recordAwacsDonor(node, sender_id, *stn5, now_sec);
        }
        if (const auto ppli_it = node.l16_pplis.find(*stn5); ppli_it != node.l16_pplis.end()) {
            ppli_it->second.ppli.platform = mapAirSpecificTypeToSadlPlatform(status.air_specific_type);
        }
    }

    void handleLink16TargetSorting(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                                   const TargetSorting& sorting, double now_sec) {
        const auto sender_stn5 = parseOctal(sorting.sender_stn_octal5, 5u);
        if (!sender_stn5.has_value()) return;
        if (coal.echo.isEchoL16Stn(*sender_stn5)) {
            ++stats_.dropped_echo;
            return;
        }
        const std::uint32_t effective_sender_id =
            (sorting.sender_object_id != 0u) ? sorting.sender_object_id : sender_id;
        const auto ppli_it = node.l16_pplis.find(*sender_stn5);
        const bool sender_is_awacs = (ppli_it != node.l16_pplis.end() && ppli_it->second.is_awacs);
        const auto fighter_tn4 =
            resolveFighterSadlTn(coal, node, effective_sender_id, sender_stn5, now_sec, sender_is_awacs);
        if (!fighter_tn4.has_value()) return;

        if (!sorting.isActive()) {
            if (const auto it = node.mini_spis.find(*fighter_tn4); it != node.mini_spis.end()) {
                if (it->second.sent_initial_create) enqueueMiniSpiClear(node, it->second.spi);
                node.mini_spis.erase(it);
            }
            return;
        }
        // Ignore routine unlocked Hornet RWS air radar tracks (mode=4, env=1, target_object_id!=0).
        if (sorting.environment == kTargetSortingEnvAir && sorting.target_object_id != 0u &&
            sorting.mode == kTargetSortingActiveMode) {
            return;
        }
        const bool is_ag_point =
            (sorting.environment != kTargetSortingEnvAir || sorting.target_object_id == 0u);
        auto& spi_entry = node.mini_spis[*fighter_tn4];
        if (!is_ag_point && spi_entry.from_target_sorting && spi_entry.is_ground_target_sorting &&
            (now_sec - spi_entry.last_seen_sec) < cfg_.mini_spi_expiry_sec) {
            return;
        }
        spi_entry.spi.fighter_sadl_tn_octal4 = formatOctal4(*fighter_tn4);
        spi_entry.spi.lat_deg = sorting.lat_deg;
        spi_entry.spi.lon_deg = sorting.lon_deg;
        spi_entry.spi.alt_ft = sorting.alt_ft;
        spi_entry.last_seen_sec = now_sec;
        spi_entry.from_target_sorting = true;
        spi_entry.is_ground_target_sorting = is_ag_point;
    }

    void handleLink16AirTrack(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                              const EntityInfo& sender_info, AirTrack track, std::string_view csv,
                              double now_sec) {
        if (track.is_j91_fighter_donor) {
            if (!track.has_j91_fields) {
                if (!validateJ91Ext0Csv(csv, track.j91_fields)) {
                    ++stats_.dropped_malformed_j91;
                    return;
                }
                track.has_j91_fields = true;
            } else if (!areAllFinite(track.j91_fields)) {
                ++stats_.dropped_malformed_j91;
                return;
            }
            maybeLogJ91Diagnostic(sender_id, track, csv, now_sec);
        }

        std::optional<std::uint32_t> sender_stn5;
        if (!track.sender_tn_octal.empty()) {
            sender_stn5 = parseOctal(track.sender_tn_octal, 5u);
            if (sender_stn5.has_value() && coal.echo.isEchoL16Stn(*sender_stn5)) {
                ++stats_.dropped_echo;
                return;
            }
        }
        const std::optional<std::uint32_t> track_tn5 =
            track.track_tn_octal.empty() ? std::nullopt : parseOctal(track.track_tn_octal, 5u);
        if (track_tn5.has_value() &&
            (coal.echo.isEchoL16TrackTn(*track_tn5) || coal.echo.isEchoL16Stn(*track_tn5))) {
            ++stats_.dropped_echo;
            return;
        }
        if ((!track.is_j91_fighter_donor && !track_tn5.has_value()) ||
            (track.is_j91_fighter_donor && !track_tn5.has_value() && track.object_id == 0u)) {
            return;
        }
        if (!isHostileOrUnknownIdentity(track.identity)) {
            ++stats_.dropped_friendly_track;
            return;
        }
        if (track.object_id != 0u) {
            if (track.object_id == node.desc.object_id) {
                ++stats_.dropped_friendly_track;
                return;
            }
            if (const auto target_info = entities_.lookupSender(track.object_id, track.lat_deg, track.lon_deg);
                target_info.has_value() && target_info->coalition == node.desc.coalition) {
                ++stats_.dropped_friendly_track;
                return;
            }
        }
        if (!track.is_j91_fighter_donor && sender_info.is_awacs) {
            recordAwacsDonor(node, sender_id, sender_stn5.value_or(0u), now_sec);
        }

        eraseTimedExpired(node.l16_air_tracks, now_sec, cfg_.track_expiry_sec);

        const bool is_j91 = track.is_j91_fighter_donor;
        const bool lock_active = is_j91 && isLockFieldActive(track);
        const double spi_lat = track.lat_deg;
        const double spi_lon = track.lon_deg;
        const double spi_alt = track.alt_ft;
        const auto fighter_tn4 =
            resolveFighterSadlTn(coal, node, sender_id, sender_stn5, now_sec, sender_info.is_awacs);

        const double max_range_nm = effectiveMaxAirTrackRangeNm();
        const bool has_node_pos = isValidGeoCoord(node.desc.lat_deg, node.desc.lon_deg);
        const double track_range_nm =
            approxDistanceNm(node.desc.lat_deg, node.desc.lon_deg, track.lat_deg, track.lon_deg);
        if (has_node_pos && max_range_nm > 0.0 && track_range_nm > max_range_nm) {
            ++stats_.dropped_range_gate;
            if (!(cfg_.j91_emits_mini_spi && lock_active && fighter_tn4.has_value())) return;
        } else {
            const std::uint64_t track_key =
                (track.object_id != 0u)
                    ? ((static_cast<std::uint64_t>(track.object_id) << 1) | 1ull)
                    : (static_cast<std::uint64_t>(*track_tn5) << 1);
            auto mappedSenderTn = [&]() -> std::string {
                if (fighter_tn4.has_value()) return formatOctal4(*fighter_tn4);
                const auto own_tn4 = bridgeOwnshipSadlTn(node.desc.slot);
                return own_tn4.has_value() ? formatOctal4(*own_tn4) : std::string{};
            };
            if (const auto existing_it = node.l16_air_tracks.find(track_key);
                existing_it != node.l16_air_tracks.end()) {
                auto& entry = existing_it->second;
                const bool existing_fresh = (now_sec - entry.last_seen_sec) < 10.0;
                const bool sender_is_awacs = !is_j91 && sender_info.is_awacs;
                if (const std::string src_tn = mappedSenderTn();
                    !src_tn.empty() &&
                    (entry.track.sender_tn_octal.empty() || !existing_fresh ||
                     (!entry.from_awacs && sender_is_awacs))) {
                    entry.track.sender_tn_octal = src_tn;
                    entry.from_awacs = sender_is_awacs;
                }
                if (!(existing_fresh &&
                      identityPriority(entry.track.identity) > identityPriority(track.identity))) {
                    entry.track.identity = track.identity;
                }
                if (!(track.air_specific_type == 0 && entry.track.air_specific_type != 0)) {
                    entry.track.air_specific_type = track.air_specific_type;
                    entry.track.platform = (track.platform != 0) ? track.platform : kPlatFighter;
                }
                entry.track.lat_deg = track.lat_deg;
                entry.track.lon_deg = track.lon_deg;
                entry.track.alt_ft = track.alt_ft;
                entry.track.course_deg = track.course_deg;
                entry.track.speed_kt = track.speed_kt;
                if (track.object_id != 0u) entry.track.object_id = track.object_id;
                if (track.has_j91_fields) {
                    entry.track.has_j91_fields = true;
                    entry.track.j91_fields = track.j91_fields;
                }
                entry.last_seen_sec = now_sec;
            } else {
                bool can_insert = (static_cast<int>(node.l16_air_tracks.size()) < effectiveMaxAirTracks());
                if (!can_insert && !node.l16_air_tracks.empty()) {
                    auto trackDist = [&](const AirTrack& t) {
                        return approxDistanceNm(node.desc.lat_deg, node.desc.lon_deg, t.lat_deg, t.lon_deg);
                    };
                    auto worst_it = std::min_element(
                        node.l16_air_tracks.begin(), node.l16_air_tracks.end(),
                        [&](const auto& a, const auto& b) {
                            const int pa = identityPriority(a.second.track.identity);
                            const int pb = identityPriority(b.second.track.identity);
                            if (pa != pb) return pa < pb;
                            return trackDist(a.second.track) > trackDist(b.second.track);
                        });
                    const int worst_pri = identityPriority(worst_it->second.track.identity);
                    const double worst_dist = trackDist(worst_it->second.track);
                    const int new_pri = identityPriority(track.identity);
                    if (new_pri > worst_pri ||
                        (new_pri == worst_pri && track_range_nm < worst_dist - 1.0)) {
                        node.l16_air_tracks.erase(worst_it);
                        ++stats_.evicted_low_priority_track;
                        can_insert = true;
                    }
                }
                if (!can_insert) {
                    ++stats_.dropped_air_track_cap;
                } else if (const auto sadl_track_tn4 =
                               track_tn5.has_value()
                                   ? coal.echo.mapL16ToSadlTn(*track_tn5, true, now_sec)
                                   : coal.echo.allocFallbackSadlTn(track.object_id, true, now_sec);
                           sadl_track_tn4.has_value()) {
                    auto& entry = node.l16_air_tracks[track_key];
                    entry.track = std::move(track);
                    entry.track.sender_tn_octal = mappedSenderTn();
                    entry.track.track_tn_octal = formatOctal4(*sadl_track_tn4);
                    if (entry.track.platform == 0) entry.track.platform = kPlatFighter;
                    entry.from_awacs = !is_j91 && sender_info.is_awacs;
                    entry.last_seen_sec = now_sec;
                }
            }
        }

        if (cfg_.j91_emits_mini_spi && lock_active && fighter_tn4.has_value()) {
            const auto own_stn_it = node.sender_id_to_l16_stn.find(sender_id);
            const bool has_distinct_sender_tn =
                sender_stn5.has_value() &&
                (own_stn_it == node.sender_id_to_l16_stn.end() || own_stn_it->second.value != *sender_stn5);
            auto& spi_entry = node.mini_spis[*fighter_tn4];
            const bool active_target_sorting =
                spi_entry.from_target_sorting &&
                (now_sec - spi_entry.last_seen_sec) < cfg_.mini_spi_expiry_sec;
            if (!active_target_sorting &&
                (spi_entry.spi.fighter_sadl_tn_octal4.empty() || now_sec >= spi_entry.last_seen_sec)) {
                spi_entry.spi.fighter_sadl_tn_octal4 = formatOctal4(*fighter_tn4);
                spi_entry.spi.lat_deg = spi_lat;
                spi_entry.spi.lon_deg = spi_lon;
                spi_entry.spi.alt_ft = spi_alt;
                spi_entry.last_seen_sec = now_sec;
                spi_entry.from_target_sorting = false;
            }
            if (!has_distinct_sender_tn && !sender_stn5.has_value() &&
                own_stn_it == node.sender_id_to_l16_stn.end()) {
                node.fighter_sender_to_mini_spi_tn[sender_id] = *fighter_tn4;
            }
        }
    }

    void onSadlMessage(std::uint32_t node_object_id, std::uint32_t sender_id,
                       std::string_view csv, double now_sec) {
        if (!cfg_.enable_bridge) {
            ++stats_.dropped_flow_disabled;
            return;
        }
        auto node_it = nodes_.find(node_object_id);
        if (node_it == nodes_.end() || !std::isfinite(now_sec)) return;
        checkAndResetForTimeRewind(now_sec);
        NodeState& node = node_it->second;
        ++stats_.rx_sadl;
        CoalitionState& coal = coalitionState(node.desc.coalition);

        // O(1) raw-prefix gate for K05.01 when Flow 5b is disabled/shed.
        if (csv.starts_with("K05.01,") && !isFlow5bEnabled()) {
            if (const auto src_tn4 = parseOctal(extractCsvCol1(csv), 4u);
                src_tn4.has_value() && !coal.echo.isEchoSadlTn(*src_tn4)) {
                coal.echo.recordNativeSadlTn(*src_tn4);
            }
            recordFlow5bDrop();
            return;
        }
        if ((!cfg_.enable_feature4_sadl_ppli_to_l16 && csv.starts_with("J2.2,")) ||
            (!cfg_.enable_feature5a_sadl_spi_to_l16 && csv.starts_with("J12.6,")) ||
            (!cfg_.enable_feature5a_hostile_ground_to_l16 &&
             (csv.starts_with("J3.5,") || csv.starts_with("J12.0,")))) {
            ++stats_.dropped_flow_disabled;
            return;
        }

        DecodedSadl msg = codec_.decodeSadl(csv, sender_id);
        if (msg.kind == DecodedSadl::Kind::None) return;

        double lat_deg = 0.0;
        double lon_deg = 0.0;
        std::string_view raw_src_tn;
        switch (msg.kind) {
            case DecodedSadl::Kind::AirPpli:
                lat_deg = msg.air_ppli.lat_deg;
                lon_deg = msg.air_ppli.lon_deg;
                raw_src_tn = msg.air_ppli.tn_octal;
                break;
            case DecodedSadl::Kind::GroundPpli:
                lat_deg = msg.ground_marker.lat_deg;
                lon_deg = msg.ground_marker.lon_deg;
                raw_src_tn = msg.ground_marker.source_tn_octal4;
                break;
            case DecodedSadl::Kind::HostileGroundOrSpi:
                raw_src_tn = msg.ground_marker.source_tn_octal4;
                break;
            case DecodedSadl::Kind::AirTrack:
                raw_src_tn = msg.air_track.sender_tn_octal;
                break;
            case DecodedSadl::Kind::None:
                return;
        }

        std::uint32_t query_sender_id = sender_id;
        if (query_sender_id == 0u && !raw_src_tn.empty() &&
            msg.kind != DecodedSadl::Kind::AirPpli) {
            if (const auto map_it = coal.sadl_tn_to_sender_id.find(raw_src_tn);
                map_it != coal.sadl_tn_to_sender_id.end()) {
                query_sender_id = map_it->second.value;
            }
        }

        const auto sender_info = entities_.lookupSender(query_sender_id, lat_deg, lon_deg);
        if (!sender_info.has_value() || sender_info->coalition == kCoalitionNeutral ||
            sender_info->coalition != node.desc.coalition) {
            ++stats_.dropped_coalition;
            return;
        }
        const std::uint32_t effective_sender_id =
            (sender_info->object_id != 0u) ? sender_info->object_id : query_sender_id;

        switch (msg.kind) {
            case DecodedSadl::Kind::AirPpli: {
                const auto src_tn4 = parseOctal(raw_src_tn, 4u);
                if (!raw_src_tn.empty() && effective_sender_id != 0u &&
                    !(src_tn4.has_value() && isOwnshipSadlTn(*src_tn4))) {
                    const bool native_non_l16 =
                        (effective_sender_id != node.desc.object_id &&
                         !nodes_.contains(effective_sender_id) &&
                         !sender_info->has_link16 && !sender_info->is_awacs);
                    if (native_non_l16 || !(src_tn4.has_value() && coal.echo.isEchoSadlTn(*src_tn4))) {
                        upsertSadlTnSender(coal, raw_src_tn, effective_sender_id, now_sec);
                    }
                }
                handleSadlAirPpli(node, coal, effective_sender_id, *sender_info, msg.air_ppli, now_sec);
                break;
            }
            case DecodedSadl::Kind::HostileGroundOrSpi:
                handleSadlGroundMarker(node, coal, effective_sender_id, *sender_info,
                                       msg.ground_marker, true, now_sec);
                break;
            case DecodedSadl::Kind::GroundPpli: {
                const auto src_tn4 = parseOctal(raw_src_tn, 4u);
                if (!raw_src_tn.empty() && effective_sender_id != 0u &&
                    !(src_tn4.has_value() && coal.echo.isEchoSadlTn(*src_tn4))) {
                    upsertSadlTnSender(coal, raw_src_tn, effective_sender_id, now_sec);
                }
                handleSadlGroundMarker(node, coal, effective_sender_id, *sender_info,
                                       msg.ground_marker, false, now_sec);
                break;
            }
            case DecodedSadl::Kind::AirTrack: {
                const auto src_tn4 = parseOctal(msg.air_track.sender_tn_octal, 4u);
                const auto trk_tn4 = parseOctal(msg.air_track.track_tn_octal, 4u);
                if ((src_tn4.has_value() && coal.echo.isEchoSadlTn(*src_tn4)) ||
                    (trk_tn4.has_value() && coal.echo.isEchoSadlTn(*trk_tn4))) {
                    ++stats_.dropped_echo;
                }
                break;
            }
            case DecodedSadl::Kind::None:
                break;
        }
    }

    void handleSadlAirPpli(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                           const EntityInfo& sender_info, const AirPpli& ppli, double now_sec) {
        if (const auto raw_tn4 = parseOctal(ppli.tn_octal, 4u); raw_tn4.has_value()) {
            maybeReclaimCollidingNativeSadlTn(coal, node, sender_id, sender_info, *raw_tn4, now_sec);
        }
        bool is_echo = false;
        const auto sadl_tn4 = resolveOrAllocSadlTn4(coal, ppli.tn_octal, now_sec, is_echo);
        if (is_echo) {
            ++stats_.dropped_echo;
            return;
        }
        if (!sadl_tn4.has_value()) return;

        const std::uint32_t effective_obj_id = (ppli.object_id != 0u) ? ppli.object_id : sender_id;
        if (effective_obj_id != 0u) {
            coal.native_sadl_air_objects[effective_obj_id] = TimedValue<std::uint32_t>{*sadl_tn4, now_sec};
            forEachCoalitionNode(node.desc.coalition, [&](NodeState& n) {
                eraseExpired(n.l16_pplis, [&](const L16PpliEntry& e) {
                    return e.ppli.object_id == effective_obj_id;
                });
            });
            const bool seen_l16_fresh =
                isFreshEntry(coal.native_l16_air_objects, effective_obj_id, now_sec, cfg_.track_expiry_sec);
            if (effective_obj_id == node.desc.object_id ||
                sender_info.has_link16 || sender_info.is_awacs || seen_l16_fresh) {
                coal.echo.recordNativeSadlTn(*sadl_tn4);
                node.sadl_pplis.erase(*sadl_tn4);
                return;
            }
        }

        coal.echo.recordNativeSadlTn(*sadl_tn4);
        coal.echo.recordNativeSadlFlightGroup(*sadl_tn4);

        // Remap any already-bridged Link-16 PPLI whose lower 6 bits collide with this A-10C's group.
        forEachCoalitionNode(node.desc.coalition, [&](NodeState& n) {
            for (auto& [stn5, l16_entry] : n.l16_pplis) {
                if (!cfg_.prevent_sadl_group_join && !l16_entry.is_awacs) continue;
                if (l16_entry.sadl_tn4 == 0u ||
                    !coal.echo.isNativeSadlFlightGroup(l16_entry.sadl_tn4)) {
                    continue;
                }
                const auto new_tn4 = coal.echo.remapSadlPpliOnGroupCollision(stn5, now_sec);
                if (new_tn4.has_value() && *new_tn4 != l16_entry.sadl_tn4) {
                    updateRemappedL16Ppli(n, l16_entry, *new_tn4);
                }
            }
        });

        const auto l16_stn5 = coal.echo.mapSadlToL16Stn(*sadl_tn4);
        if (!l16_stn5.has_value()) return;
        auto& entry = node.sadl_pplis[*sadl_tn4];
        entry.l16_stn5 = *l16_stn5;
        entry.ppli = {formatOctal5(*l16_stn5), (ppli.platform != 0) ? ppli.platform : kPlatAttack,
                      ppli.lat_deg, ppli.lon_deg, ppli.alt_ft, ppli.course_deg, ppli.speed_kt,
                      sanitizeCallsignWithFallback(ppli.callsign, "A10"), effective_obj_id, false};
        entry.last_seen_sec = now_sec;
    }

    void handleSadlGroundMarker(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                                const EntityInfo& sender_info, const GroundMarker& marker,
                                bool is_hostile, double now_sec) {
        const auto src_tn4 = marker.source_tn_octal4.empty()
                                 ? std::nullopt
                                 : parseOctal(marker.source_tn_octal4, 4u);
        const auto trk_tn4 = marker.track_tn_octal4.empty()
                                 ? std::nullopt
                                 : parseOctal(marker.track_tn_octal4, 4u);
        if (src_tn4.has_value()) {
            maybeReclaimCollidingNativeSadlTn(coal, node, sender_id, sender_info, *src_tn4, now_sec);
        }
        if ((src_tn4.has_value() && coal.echo.isEchoSadlTn(*src_tn4)) ||
            (trk_tn4.has_value() && coal.echo.isEchoSadlTn(*trk_tn4))) {
            ++stats_.dropped_echo;
            return;
        }
        if (src_tn4.has_value()) coal.echo.recordNativeSadlTn(*src_tn4);

        if (is_hostile) {
            if ((marker.is_spi && !cfg_.enable_feature5a_sadl_spi_to_l16) ||
                (!marker.is_spi && !cfg_.enable_feature5a_hostile_ground_to_l16)) {
                ++stats_.dropped_flow_disabled;
                return;
            }
            bool src_echo = false;
            const auto mapped_src_tn4 =
                marker.source_tn_octal4.empty()
                    ? std::nullopt
                    : resolveOrAllocSadlTn4(coal, marker.source_tn_octal4, now_sec, src_echo);
            if (src_echo) {
                ++stats_.dropped_echo;
                return;
            }
            const std::uint64_t src_part =
                static_cast<std::uint64_t>(mapped_src_tn4.value_or(src_tn4.value_or(sender_id)));
            const std::uint64_t stable_key =
                kHostileStableKeyBit | (src_part << 16) | static_cast<std::uint64_t>(trk_tn4.value_or(0u));

            if (marker.spi_cleared) {
                const auto existing_it = node.hostile_ground_markers.find(stable_key);
                const GroundTrackEntry* existing_ptr =
                    (existing_it != node.hostile_ground_markers.end()) ? &existing_it->second : nullptr;
                const std::uint32_t src_tn_for_origin =
                    mapped_src_tn4.value_or(existing_ptr ? existing_ptr->source_sadl_tn4 : 0u);
                if (const auto origin = resolveA10L16OriginForMarker(
                        node, coal, src_tn_for_origin, sender_id, now_sec)) {
                    pushBoundedClear(node.pending_target_sorting_clears,
                                     buildA10SpiTargetSorting(*origin, existing_ptr, false));
                }
                if (existing_it != node.hostile_ground_markers.end()) {
                    node.hostile_ground_markers.erase(existing_it);
                }
                return;
            }
            const auto track_tn5 = coal.echo.allocGroundL16TrackTn(stable_key, now_sec);
            if (!track_tn5.has_value()) return;
            auto& entry = node.hostile_ground_markers[stable_key];
            populateGroundTrack(entry, *track_tn5, sender_id, kIdentHostile, marker, now_sec);
            entry.source_sadl_tn4 = mapped_src_tn4.value_or(0u);
            entry.is_spi = marker.is_spi;
            entry.resolved_target_object_id =
                (marker.is_spi && cfg_.a10_spi_resolve_target_object)
                    ? entities_.lookupTargetObjectNear(node.desc.coalition, marker.lat_deg,
                                                       marker.lon_deg, marker.alt_ft)
                    : 0u;
            // Leave J,23 track.object_id at 0 so FA-18C SA never drops 0 kt ground tracks;
            // TADIL J,54 still carries entry.resolved_target_object_id via buildA10SpiTargetSorting().
            entry.track.object_id = 0u;
            return;
        }

        if (!isFlow5bEnabled()) {
            recordFlow5bDrop();
            return;
        }
        eraseTimedExpired(node.friendly_ground_groups, now_sec, cfg_.track_expiry_sec);
        const std::uint64_t group_key =
            (sender_info.group_key != 0u) ? sender_info.group_key : static_cast<std::uint64_t>(sender_id);
        if (const auto existing = node.friendly_ground_groups.find(group_key);
            existing != node.friendly_ground_groups.end()) {
            if (existing->second.lead_sender_id == sender_id) {
                existing->second.track.lat_deg = marker.lat_deg;
                existing->second.track.lon_deg = marker.lon_deg;
                existing->second.track.alt_ft = marker.alt_ft;
                existing->second.track.platform = marker.platform;
                existing->second.last_seen_sec = now_sec;
            }
            return;
        }
        if (static_cast<int>(node.friendly_ground_groups.size()) >= cfg_.max_friendly_ground_groups) {
            ++stats_.dropped_group_cap;
            return;
        }
        const auto track_tn5 = coal.echo.allocGroundL16TrackTn(group_key & ~kHostileStableKeyBit, now_sec);
        if (!track_tn5.has_value()) return;
        GroundTrackEntry entry;
        populateGroundTrack(entry, *track_tn5, sender_id, kIdentFriend, marker, now_sec);
        entry.track.object_id = sender_id;
        node.friendly_ground_groups.emplace(group_key, std::move(entry));
    }

    void step(double now_sec) {
        if (!std::isfinite(now_sec)) return;
        checkAndResetForTimeRewind(now_sec);
        last_step_sec_ = now_sec;
        if (!cfg_.enable_bridge) return;
        updateLoadTier(now_sec);

        std::array<NodeState*, kMaxBridgeSlots> red_nodes{};
        std::array<NodeState*, kMaxBridgeSlots> blue_nodes{};
        std::size_t red_count = 0u;
        std::size_t blue_count = 0u;
        for (auto& [id, node] : nodes_) {
            (void)id;
            if (node.desc.coalition == kCoalitionRed && red_count < red_nodes.size()) {
                red_nodes[red_count++] = &node;
            } else if (node.desc.coalition == kCoalitionBlue && blue_count < blue_nodes.size()) {
                blue_nodes[blue_count++] = &node;
            }
        }

        auto stepCoalition = [&](int cid, NodeState** list, std::size_t count) {
            if (count == 0u) return;
            CoalitionState& coal = coalitionState(cid);
            reclaimCoalitionLeases(coal, now_sec);
            int coal_budget = refillTokenBucket(coal.coal_tokens, coal.last_coal_refill_sec, now_sec,
                                                static_cast<double>(cfg_.coalition_max_tx_msgs_per_sec),
                                                cfg_.coalition_max_tx_burst_per_tick);
            const std::size_t start_idx = coal.rr_node_offset % count;
            coal.rr_node_offset = (start_idx + 1u) % count;
            for (std::size_t i = 0u; i < count; ++i) {
                stepNode(*list[(start_idx + i) % count], coal, coal_budget, now_sec);
            }
        };
        stepCoalition(kCoalitionRed, red_nodes.data(), red_count);
        stepCoalition(kCoalitionBlue, blue_nodes.data(), blue_count);
    }

    void stepNode(NodeState& node, CoalitionState& coal, int& coal_budget, double now_sec) {
        if (node.first_added_sec < 0.0) node.first_added_sec = now_sec;
        const auto self_info = entities_.lookupSender(node.desc.object_id, 0.0, 0.0);
        if (!node.is_awacs && self_info.has_value() &&
            self_info->coalition == node.desc.coalition && self_info->is_awacs) {
            node.is_awacs = true;
        }

        expireNodeState(node, now_sec);
        int budget = refillTokenBucket(node.tokens, node.last_token_refill_sec, now_sec,
                                       static_cast<double>(cfg_.max_tx_msgs_per_sec),
                                       cfg_.max_tx_burst_per_tick);
        const std::uint32_t flow5_sender_id = selectFlow5SenderId(node, now_sec);
        constexpr double kNeverSent = -std::numeric_limits<double>::infinity();

        const bool own_sadl_native_fresh =
            isFreshEntry(coal.native_sadl_air_objects, node.desc.object_id, now_sec, cfg_.track_expiry_sec);
        const bool dual_stack_awacs_hold =
            self_info.has_value() && self_info->coalition == node.desc.coalition &&
            !self_info->is_player && self_info->is_awacs && self_info->has_link16 &&
            (now_sec - node.first_added_sec) < (kOwnshipSadlHoldSec - kCadenceEpsilonSec);
        const bool emit_l16_donor_heartbeat =
            !node.is_awacs && node.desc.l16_owned && self_info.has_value() &&
            self_info->coalition == node.desc.coalition &&
            !self_info->is_awacs &&
            flow5_sender_id == node.desc.object_id;

        const double crit_scale = cadenceScaleForTier(true);
        const double non_crit_scale = cadenceScaleForTier(false);
        const bool allow_flow5b = isFlow5bEnabled();
        const bool a10_spi_correlate_j23 =
            cfg_.a10_spi_emit_j23_fallback || cfg_.a10_spi_l16_sorting_env != kTargetSortingEnvPoint;

        auto& candidates = scratch_candidates_;
        candidates.clear();
        auto tryPush = [&](TxPriority pri, CandidateKind kind, std::optional<double>* stamp,
                           double cadence, std::uint64_t key, TxChannel ch,
                           std::uint32_t sid, const void* item) {
            if (stamp == nullptr) {
                candidates.push_back(TxCandidate{pri, kind, kNeverSent, key, ch, sid, item, nullptr});
            } else if (isDue(*stamp, now_sec, cadence)) {
                candidates.push_back(TxCandidate{pri, kind, stamp->value_or(kNeverSent), key, ch, sid, item, stamp});
            }
        };

        if (!(own_sadl_native_fresh || dual_stack_awacs_hold)) {
            tryPush(TxPriority::Heartbeat, CandidateKind::Heartbeat, &node.last_heartbeat_tx_sec,
                    cfg_.heartbeat_cadence_sec * crit_scale, node.desc.object_id,
                    TxChannel::Sadl, node.desc.object_id, nullptr);
        }
        if (emit_l16_donor_heartbeat) {
            tryPush(TxPriority::Heartbeat, CandidateKind::L16DonorHeartbeat, &node.last_l16_heartbeat_tx_sec,
                    cfg_.heartbeat_cadence_sec * crit_scale, node.desc.object_id,
                    TxChannel::Link16, node.desc.object_id, nullptr);
            tryPush(TxPriority::Heartbeat, CandidateKind::L16DonorStatus, &node.last_l16_donor_status_tx_sec,
                    cfg_.status_cadence_sec * non_crit_scale, node.desc.object_id,
                    TxChannel::Link16, node.desc.object_id, nullptr);
        }
        if (cfg_.enable_feature1_l16_ppli_to_sadl) {
            for (auto& [stn5, entry] : node.l16_pplis) {
                if (entry.hold_for_dual_stack_check &&
                    (now_sec - entry.first_seen_sec) < (kDualStackHoldSec - kCadenceEpsilonSec)) {
                    continue;
                }
                tryPush(TxPriority::Ppli, CandidateKind::Flow1SadlPpli, &entry.last_tx_sec,
                        cfg_.ppli_cadence_sec * non_crit_scale, stn5,
                        TxChannel::Sadl, node.desc.object_id, &entry);
            }
        }
        if (cfg_.enable_feature4_sadl_ppli_to_l16) {
            for (auto& [sadl_tn4, entry] : node.sadl_pplis) {
                const std::uint32_t sid =
                    (entry.ppli.object_id != 0u) ? entry.ppli.object_id : node.desc.object_id;
                tryPush(TxPriority::Ppli, CandidateKind::Flow4L16Ppli, &entry.last_ppli_tx_sec,
                        cfg_.ppli_cadence_sec * non_crit_scale, sadl_tn4, TxChannel::Link16, sid, &entry);
                tryPush(TxPriority::Ppli, CandidateKind::Flow4L16Status, &entry.last_status_tx_sec,
                        cfg_.status_cadence_sec * non_crit_scale, sadl_tn4, TxChannel::Link16, sid, &entry);
                if (emit_l16_donor_heartbeat) {
                    tryPush(TxPriority::Ppli, CandidateKind::Flow4L16SurvTrack, &entry.last_surv_tx_sec,
                            cfg_.ppli_cadence_sec * non_crit_scale, sadl_tn4,
                            TxChannel::Link16, node.desc.object_id, &entry);
                }
            }
        }
        if (cfg_.enable_feature3_l16_target_sorting_to_sadl) {
            for (std::size_t i = 0u; i < node.pending_mini_spi_clears.size(); ++i) {
                tryPush(TxPriority::MiniSpiAndHostileGround, CandidateKind::Flow3MiniSpiClear, nullptr,
                        0.0, i, TxChannel::Sadl, node.desc.object_id, &node.pending_mini_spi_clears[i]);
            }
            for (auto& [fighter_tn4, entry] : node.mini_spis) {
                bool held_by_ppli = false;
                for (const auto& [stn5, l16_entry] : node.l16_pplis) {
                    (void)stn5;
                    if (l16_entry.sadl_tn4 == fighter_tn4 && l16_entry.hold_for_dual_stack_check &&
                        (now_sec - l16_entry.first_seen_sec) < (kDualStackHoldSec - kCadenceEpsilonSec)) {
                        held_by_ppli = true;
                        break;
                    }
                }
                if (!held_by_ppli) {
                    tryPush(TxPriority::MiniSpiAndHostileGround, CandidateKind::Flow3MiniSpi, &entry.last_tx_sec,
                            cfg_.mini_spi_cadence_sec * crit_scale, fighter_tn4,
                            TxChannel::Sadl, node.desc.object_id, &entry);
                }
            }
        }
        if (cfg_.enable_feature5a_sadl_spi_to_l16) {
            for (std::size_t i = 0u; i < node.pending_target_sorting_clears.size(); ++i) {
                const auto& clear_ts = node.pending_target_sorting_clears[i];
                const std::uint32_t sid =
                    (clear_ts.sender_object_id != 0u) ? clear_ts.sender_object_id : flow5_sender_id;
                tryPush(TxPriority::MiniSpiAndHostileGround, CandidateKind::Flow5aTargetSortingClear, nullptr,
                        0.0, i, TxChannel::Link16, sid, &clear_ts);
            }
        }
        for (auto& [stable_key, entry] : node.hostile_ground_markers) {
            const bool want_j23 =
                (!entry.is_spi && cfg_.enable_feature5a_hostile_ground_to_l16) ||
                (entry.is_spi && cfg_.enable_feature5a_sadl_spi_to_l16 && a10_spi_correlate_j23);
            if (want_j23) {
                tryPush(TxPriority::MiniSpiAndHostileGround, CandidateKind::Flow5aHostileGround,
                        &entry.last_tx_sec, cfg_.hostile_ground_cadence_sec * non_crit_scale,
                        stable_key, TxChannel::Link16, flow5_sender_id, &entry);
            }
            if (entry.is_spi && cfg_.enable_feature5a_sadl_spi_to_l16) {
                if (const auto origin = resolveA10L16OriginForMarker(
                        node, coal, entry.source_sadl_tn4, entry.lead_sender_id, now_sec);
                    origin.has_value()) {
                    tryPush(TxPriority::MiniSpiAndHostileGround, CandidateKind::Flow5aTargetSorting,
                            &entry.last_sorting_tx_sec, cfg_.hostile_ground_cadence_sec * crit_scale,
                            stable_key, TxChannel::Link16,
                            (origin->object_id != 0u) ? origin->object_id : flow5_sender_id, &entry);
                }
            }
        }
        if (cfg_.enable_feature2_l16_tracks_to_sadl) {
            for (auto& [track_key, entry] : node.l16_air_tracks) {
                tryPush(TxPriority::AirContact, CandidateKind::Flow2SadlAirTrack, &entry.last_tx_sec,
                        cfg_.air_contact_cadence_sec * non_crit_scale, track_key,
                        TxChannel::Sadl, node.desc.object_id, &entry);
            }
        }
        if (allow_flow5b) {
            for (auto& [group_key, entry] : node.friendly_ground_groups) {
                tryPush(TxPriority::FriendlyGround, CandidateKind::Flow5bFriendlyGround, &entry.last_tx_sec,
                        cfg_.friendly_ground_cadence_sec * non_crit_scale, group_key,
                        TxChannel::Link16, flow5_sender_id, &entry);
            }
        }

        std::sort(candidates.begin(), candidates.end(), [](const TxCandidate& a, const TxCandidate& b) {
            if (a.priority != b.priority) return static_cast<int>(a.priority) < static_cast<int>(b.priority);
            if (a.sort_last_tx_sec != b.sort_last_tx_sec) return a.sort_last_tx_sec < b.sort_last_tx_sec;
            if (a.kind != b.kind) return static_cast<int>(a.kind) < static_cast<int>(b.kind);
            return a.key < b.key;
        });

        const auto own_sadl_tn = bridgeOwnshipSadlTn(node.desc.slot);
        const auto own_l16_stn = bridgeOwnshipL16Stn(node.desc.slot);
        std::uint16_t sent_clear_mask = 0u;
        std::uint16_t sent_mini_spi_clear_mask = 0u;
        auto markClear = [](std::uint16_t& mask, const std::string& csv_out, std::uint64_t idx) {
            if (!csv_out.empty() && idx < kMaxPendingSortingClears) {
                mask |= static_cast<std::uint16_t>(1u << idx);
            }
        };

        for (const auto& cand : candidates) {
            if (budget <= 0 || coal_budget <= 0) {
                ++stats_.dropped_tx_budget;
                continue;
            }
            std::string csv;
            switch (cand.kind) {
                case CandidateKind::Heartbeat: {
                    if (!own_sadl_tn.has_value()) continue;
                    const std::string own_tn4 = formatOctal4(*own_sadl_tn);
                    if (node.desc.is_air) {
                        csv = codec_.encodeSadlAirPpli(makeOwnshipAirPpli(node.desc, own_tn4, false));
                    } else {
                        GroundMarker marker{own_tn4, own_tn4, false, false, false, kPlatUnknown,
                                            node.desc.lat_deg, node.desc.lon_deg, node.desc.alt_ft,
                                            node.desc.course_deg, node.desc.speed_kt};
                        csv = codec_.encodeSadlGroundPpli(marker);
                    }
                    break;
                }
                case CandidateKind::L16DonorHeartbeat:
                    if (!own_l16_stn.has_value()) continue;
                    csv = codec_.encodeL16AirPpli(
                        makeOwnshipAirPpli(node.desc, formatOctal5(*own_l16_stn), true));
                    break;
                case CandidateKind::L16DonorStatus:
                case CandidateKind::Flow4L16Status: {
                    std::string stn;
                    int specific_type = kAirSpecificE3;
                    if (cand.kind == CandidateKind::L16DonorStatus) {
                        if (!own_l16_stn.has_value()) continue;
                        stn = formatOctal5(*own_l16_stn);
                    } else {
                        stn = static_cast<const SadlPpliEntry*>(cand.item)->ppli.tn_octal;
                        specific_type = kAirSpecificA10;
                    }
                    csv = codec_.encodeL16PlatformStatus({std::move(stn), kDefaultA10FuelPercent, specific_type});
                    break;
                }
                case CandidateKind::Flow1SadlPpli:
                    csv = codec_.encodeSadlAirPpli(static_cast<const L16PpliEntry*>(cand.item)->ppli);
                    break;
                case CandidateKind::Flow4L16Ppli:
                    csv = codec_.encodeL16AirPpli(static_cast<const SadlPpliEntry*>(cand.item)->ppli);
                    break;
                case CandidateKind::Flow4L16SurvTrack: {
                    const auto& e = *static_cast<const SadlPpliEntry*>(cand.item);
                    if (e.l16_stn5 == 0u) continue;
                    const auto& p = e.ppli;
                    AirTrack trk{};
                    trk.track_tn_octal = p.tn_octal;
                    trk.identity = kIdentFriend;
                    trk.platform = p.platform;
                    trk.air_specific_type = kAirSpecificA10;
                    trk.lat_deg = p.lat_deg;
                    trk.lon_deg = p.lon_deg;
                    trk.alt_ft = p.alt_ft;
                    trk.course_deg = p.course_deg;
                    trk.speed_kt = p.speed_kt;
                    trk.object_id = p.object_id;
                    csv = codec_.encodeL16AirTrack(trk, e.l16_stn5, kAirSpecificA10);
                    break;
                }
                case CandidateKind::Flow3MiniSpi: {
                    auto& e = *const_cast<MiniSpiEntry*>(static_cast<const MiniSpiEntry*>(cand.item));
                    MiniSpi out_spi = e.spi;
                    out_spi.action = e.sent_initial_create ? kSadlMiniSpiActionUpdate : kSadlMiniSpiActionCreate;
                    out_spi.target_index = 1;
                    csv = codec_.encodeSadlMiniSpi(out_spi);
                    if (!csv.empty()) e.sent_initial_create = true;
                    break;
                }
                case CandidateKind::Flow3MiniSpiClear:
                    csv = codec_.encodeSadlMiniSpi(*static_cast<const MiniSpi*>(cand.item));
                    markClear(sent_mini_spi_clear_mask, csv, cand.key);
                    break;
                case CandidateKind::Flow5aTargetSortingClear:
                    csv = codec_.encodeL16TargetSorting(*static_cast<const TargetSorting*>(cand.item));
                    markClear(sent_clear_mask, csv, cand.key);
                    break;
                case CandidateKind::Flow5aHostileGround:
                case CandidateKind::Flow5bFriendlyGround: {
                    const auto& g = *static_cast<const GroundTrackEntry*>(cand.item);
                    csv = codec_.encodeL16AirTrack(g.track, g.track_tn5, 0);
                    break;
                }
                case CandidateKind::Flow5aTargetSorting: {
                    const auto& g = *static_cast<const GroundTrackEntry*>(cand.item);
                    const auto origin = resolveA10L16OriginForMarker(
                        node, coal, g.source_sadl_tn4, g.lead_sender_id, now_sec);
                    if (!origin.has_value()) continue;
                    csv = codec_.encodeL16TargetSorting(buildA10SpiTargetSorting(*origin, &g, true));
                    break;
                }
                case CandidateKind::Flow2SadlAirTrack:
                    csv = codec_.encodeSadlAirTrack(static_cast<const L16AirTrackEntry*>(cand.item)->track);
                    break;
            }
            if (csv.empty()) continue;
            if (cand.stamp_on_tx != nullptr) *cand.stamp_on_tx = now_sec;
            TxEnvelope env{cand.priority, cand.channel, cand.sender_id, std::move(csv)};
            sink_.send(node.desc.object_id, env);
            node.tokens = std::max(0.0, node.tokens - 1.0);
            coal.coal_tokens = std::max(0.0, coal.coal_tokens - 1.0);
            --budget;
            --coal_budget;
            if (env.channel == TxChannel::Sadl) {
                ++stats_.tx_sadl;
            } else {
                ++stats_.tx_l16;
            }
        }

        eraseMarkedIndices(node.pending_target_sorting_clears, sent_clear_mask);
        eraseMarkedIndices(node.pending_mini_spi_clears, sent_mini_spi_clear_mask);
    }

    BridgeConfig cfg_;
    IDatalinkCodec& codec_;
    IEntityLookup& entities_;
    ITxSink& sink_;
    LogFn diag_logger_;
    std::unordered_map<int, CoalitionState> coalitions_;
    std::map<std::uint32_t, NodeState> nodes_;
    std::vector<TxCandidate> scratch_candidates_;
    BridgeStats stats_;
    std::optional<double> last_step_sec_;
    std::optional<double> last_diag_log_sec_;
    std::optional<double> last_tier_change_sec_;
    int load_tier_ = 0;
    std::uint32_t active_players_ = 0u;
    double ewma_step_us_ = 0.0;
};

BridgeCore::BridgeCore(BridgeConfig cfg, IDatalinkCodec& codec, IEntityLookup& entities,
                       ITxSink& sink)
    : impl_(std::make_unique<Impl>(std::move(cfg), codec, entities, sink)) {}
BridgeCore::~BridgeCore() = default;
void BridgeCore::reset() { impl_->reset(); }
void BridgeCore::configure(const BridgeConfig& cfg) { impl_->configure(cfg); }
void BridgeCore::setDiagnosticLogger(LogFn fn) { impl_->setDiagnosticLogger(std::move(fn)); }
void BridgeCore::setRuntimeTelemetry(std::uint32_t active_players,
                                     std::uint64_t last_step_us) noexcept {
    impl_->setRuntimeTelemetry(active_players, last_step_us);
}
void BridgeCore::recordDeadUnitDrop() noexcept { ++impl_->stats_.dropped_dead_unit; }
void BridgeCore::recordDedupedMultiBacn() noexcept { ++impl_->stats_.deduped_multi_bacn; }
void BridgeCore::addOrUpdateNode(const NodeDescriptor& desc) { impl_->addOrUpdateNode(desc); }
void BridgeCore::removeNode(std::uint32_t object_id) { impl_->removeNode(object_id); }
void BridgeCore::onLink16Message(std::uint32_t node_object_id, std::uint32_t sender_id,
                                 std::string_view csv, double now_sec) {
    impl_->onLink16Message(node_object_id, sender_id, csv, now_sec);
}
void BridgeCore::onSadlMessage(std::uint32_t node_object_id, std::uint32_t sender_id,
                               std::string_view csv, double now_sec) {
    impl_->onSadlMessage(node_object_id, sender_id, csv, now_sec);
}
void BridgeCore::step(double now_sec) { impl_->step(now_sec); }
const BridgeStats& BridgeCore::stats() const noexcept { return impl_->stats_; }
int BridgeCore::currentLoadTier() const noexcept { return impl_->load_tier_; }

}  // namespace dcs_bridge
