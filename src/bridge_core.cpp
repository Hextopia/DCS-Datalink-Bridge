#include "bridge_core.hpp"
#include "csv_utils.hpp"
#include "octal_mapper.hpp"
#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <limits>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dcs_bridge {
namespace {
using u32 = std::uint32_t;
using u64 = std::uint64_t;
constexpr double kCadenceEpsilonSec = 1e-9, kTokenEpsilon = 1e-9, kTimeRewindEpsilonSec = 1e-6;
constexpr double kDiagLogMinIntervalSec = 2.0, kDualStackHoldSec = 2.5, kOwnshipSadlHoldSec = 3.0;
constexpr double kLeaseReclaimIntervalSec = 10.0, kTierHysteresisSec = 5.0;
constexpr double kDegToRad = 0.01745329251994329577, kEarthRadiusNm = 3440.065;
constexpr std::size_t kMaxPendingSortingClears = 16u;
constexpr int kDefaultA10FuelPercent = 100;
constexpr u64 kHostileStableKeyBit = 1ull << 63, kHostileSpiKeyBit = 0x8000ull;
double approxDistanceNm(double lat1, double lon1, double lat2, double lon2) noexcept {
    if (!std::isfinite(lat1) || !std::isfinite(lon1) || !std::isfinite(lat2) || !std::isfinite(lon2))
        return 0.0;
    const double dlat = (lat2 - lat1) * kDegToRad;
    const double dlon = (lon2 - lon1) * kDegToRad * std::cos(0.5 * (lat1 + lat2) * kDegToRad);
    return kEarthRadiusNm * std::sqrt(dlat * dlat + dlon * dlon);
}
std::string_view extractCsvCol1(std::string_view csv) noexcept {
    const std::size_t first = csv.find(',');
    if (first == std::string_view::npos) return {};
    const std::size_t second = csv.find(',', first + 1u);
    return (second == std::string_view::npos) ? csv.substr(first + 1u)
                                              : csv.substr(first + 1u, second - first - 1u);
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
bool isDue(const std::optional<double>& last_tx, double now_sec, double cadence_sec) noexcept {
    return !last_tx.has_value() || (now_sec - *last_tx) >= (cadence_sec - kCadenceEpsilonSec);
}
bool areAllFinite(const std::array<double, 11>& values) noexcept {
    for (double v : values) if (!std::isfinite(v)) return false;
    return true;
}
template <typename Map, typename Pred>
void eraseExpired(Map& map, Pred&& should_erase) {
    for (auto it = map.begin(); it != map.end();)
        it = should_erase(it->second) ? map.erase(it) : std::next(it);
}
template <typename Map>
void eraseTimedExpired(Map& map, double now_sec, double ttl_sec) {
    eraseExpired(map, [&](const auto& e) { return (now_sec - e.last_seen_sec) >= ttl_sec; });
}
int refillTokenBucket(double& tokens, std::optional<double>& last_refill, double now_sec,
                      double rate_per_sec, int burst_cap) noexcept {
    const double cap = static_cast<double>(burst_cap);
    tokens = !last_refill.has_value()
                 ? cap
                 : std::min(cap, tokens + std::max(0.0, now_sec - *last_refill) * rate_per_sec);
    last_refill = now_sec;
    return std::min(static_cast<int>(std::floor(tokens + kTokenEpsilon)), burst_cap);
}
template <typename Map, typename Key>
bool isFreshEntry(const Map& map, const Key& key, double now_sec, double ttl_sec) noexcept {
    const auto it = map.find(key);
    return it != map.end() && (now_sec - it->second.last_seen_sec) < ttl_sec;
}
template <typename T>
void pushBoundedClear(std::vector<T>& vec, T item) {
    if (vec.size() >= kMaxPendingSortingClears) vec.erase(vec.begin());
    vec.push_back(std::move(item));
}
template <typename T>
void eraseMarkedIndices(std::vector<T>& vec, std::uint16_t mask) {
    for (int idx = static_cast<int>(kMaxPendingSortingClears) - 1; mask != 0u && idx >= 0; --idx) {
        if ((mask & (1u << idx)) != 0u && static_cast<std::size_t>(idx) < vec.size())
            vec.erase(vec.begin() + idx);
    }
}
AirPpli makeOwnshipAirPpli(const NodeDescriptor& desc, const std::string& callsign,
                           const std::string& tn_octal, bool is_c2) {
    return AirPpli{tn_octal, kPlatFighter, desc.lat_deg, desc.lon_deg, desc.alt_ft,
                   desc.course_deg, desc.speed_kt, callsign, desc.object_id, is_c2};
}
void assignPpliKinematics(AirPpli& dst, const AirPpli& src, int platform,
                          std::string_view fallback_cs, u32 obj_id) {
    dst.platform = platform;
    dst.lat_deg = src.lat_deg;
    dst.lon_deg = src.lon_deg;
    dst.alt_ft = src.alt_ft;
    dst.course_deg = src.course_deg;
    dst.speed_kt = src.speed_kt;
    dst.callsign = sanitizeCallsignWithFallback(src.callsign, fallback_cs);
    dst.object_id = obj_id;
    dst.is_c2 = false;
}
}  // namespace

struct BridgeCore::Impl {
    enum class CandidateKind : int {
        Heartbeat = 0, L16DonorHeartbeat, L16DonorStatus, Flow1SadlPpli,
        Flow4L16Ppli, Flow4L16Status, Flow4L16SurvTrack, Flow3MiniSpi, Flow3MiniSpiClear,
        Flow5aTargetSortingClear, Flow5aHostileGround, Flow5aTargetSorting,
        Flow2SadlAirTrack, Flow5bFriendlyGround,
    };
    struct CandMeta { TxPriority priority; TxChannel channel; };
    static constexpr std::array<CandMeta, 14> kCandMeta = {{
        {TxPriority::Heartbeat, TxChannel::Sadl},
        {TxPriority::Heartbeat, TxChannel::Link16},
        {TxPriority::Heartbeat, TxChannel::Link16},
        {TxPriority::Ppli, TxChannel::Sadl},
        {TxPriority::Ppli, TxChannel::Link16},
        {TxPriority::Ppli, TxChannel::Link16},
        {TxPriority::Ppli, TxChannel::Link16},
        {TxPriority::MiniSpiAndHostileGround, TxChannel::Sadl},
        {TxPriority::MiniSpiAndHostileGround, TxChannel::Sadl},
        {TxPriority::MiniSpiAndHostileGround, TxChannel::Link16},
        {TxPriority::MiniSpiAndHostileGround, TxChannel::Link16},
        {TxPriority::MiniSpiAndHostileGround, TxChannel::Link16},
        {TxPriority::AirContact, TxChannel::Sadl},
        {TxPriority::FriendlyGround, TxChannel::Link16},
    }};
    static constexpr CandMeta candMeta(CandidateKind kind) noexcept {
        return kCandMeta[static_cast<std::size_t>(kind)];
    }
    struct TxCandidate {
        CandidateKind kind = CandidateKind::Heartbeat;
        double sort_last_tx_sec = 0.0;
        u64 key = 0u;
        u32 sender_id = 0u, origin_stn5 = 0u, origin_object_id = 0u;
        const void* item = nullptr;
        std::optional<double>* stamp_on_tx = nullptr;
    };
    template <typename V> struct TimedValue { V value{}; double last_seen_sec = 0.0; };
    struct L16PpliEntry {
        AirPpli ppli;
        u32 sadl_tn4 = 0u;
        double first_seen_sec = 0.0, last_seen_sec = 0.0;
        std::optional<double> last_tx_sec;
        bool hold_for_dual_stack_check = false, is_awacs = false;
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
        bool from_target_sorting = false, is_ground_target_sorting = false, sent_initial_create = false;
    };
    struct SadlPpliEntry {
        AirPpli ppli;
        u32 l16_stn5 = 0u;
        double last_seen_sec = 0.0;
        std::optional<double> last_ppli_tx_sec, last_status_tx_sec, last_surv_tx_sec;
    };
    struct GroundTrackEntry {
        AirTrack track;
        u32 track_tn5 = 0u, lead_sender_id = 0u, resolved_target_object_id = 0u, source_sadl_tn4 = 0u;
        bool is_spi = false;
        double last_seen_sec = 0.0;
        std::optional<double> last_tx_sec, last_sorting_tx_sec;
    };
    struct CoalitionState {
        CoalitionEchoRegistry echo;
        std::unordered_map<u32, TimedValue<u32>> native_sadl_air_objects;
        std::unordered_map<u32, TimedValue<u32>> native_l16_air_objects;
        std::unordered_map<u64, TimedValue<u32>> sadl_tn_to_sender_id;
        double coal_tokens = 0.0;
        std::optional<double> last_coal_refill_sec, last_reclaim_sec;
        std::size_t rr_node_offset = 0u;
    };
    struct NodeState {
        NodeDescriptor desc;
        std::string own_sadl_str, own_l16_str, sanitized_callsign;
        bool is_awacs = false;
        double first_added_sec = -1.0, tokens = 0.0;
        std::optional<double> last_heartbeat_tx_sec, last_l16_heartbeat_tx_sec;
        std::optional<double> last_l16_donor_status_tx_sec, last_token_refill_sec;
        std::unordered_map<u32, L16PpliEntry> l16_pplis;
        std::unordered_map<u64, L16AirTrackEntry> l16_air_tracks;
        std::unordered_map<u32, MiniSpiEntry> mini_spis;
        std::unordered_map<u32, u32> fighter_sender_to_mini_spi_tn;
        std::unordered_map<u32, SadlPpliEntry> sadl_pplis;
        std::unordered_map<u64, GroundTrackEntry> hostile_ground_markers;
        std::unordered_map<u64, GroundTrackEntry> friendly_ground_groups;
        std::unordered_map<u32, TimedValue<int>> platform_specific_types;
        std::unordered_map<u32, double> awacs_donors;
        std::vector<TargetSorting> pending_target_sorting_clears;
        std::vector<MiniSpi> pending_mini_spi_clears;
        void clearDynamicState(double initial_tokens) noexcept {
            NodeState fresh;
            fresh.desc = std::move(desc);
            fresh.own_sadl_str = std::move(own_sadl_str);
            fresh.own_l16_str = std::move(own_l16_str);
            fresh.sanitized_callsign = std::move(sanitized_callsign);
            fresh.tokens = initial_tokens;
            *this = std::move(fresh);
        }
    };
    struct ResolvedA10L16Origin { u32 stn5 = 0u, object_id = 0u; };
    Impl(BridgeConfig cfg, IDatalinkCodec& codec, IEntityLookup& entities, ITxSink& sink)
        : cfg_(std::move(cfg)), codec_(codec), entities_(entities), sink_(sink) {
        normalizeConfig(cfg_);
    }
    CoalitionState& coalitionState(int coalition) noexcept {
        return coalitions_[static_cast<std::size_t>(coalition == kCoalitionBlue ? 1u : 0u)];
    }
    template <typename Fn>
    void forEachCoalitionNode(int coalition, Fn&& fn) {
        for (auto& [nid, n] : nodes_) {
            (void)nid;
            if (n.desc.coalition == coalition) fn(n);
        }
    }
    void purgeCrossBusPpli(int coalition, u32 obj_id, bool erase_sadl) {
        if (obj_id == 0u) return;
        forEachCoalitionNode(coalition, [&](NodeState& n) {
            if (erase_sadl) {
                eraseExpired(n.sadl_pplis, [&](const auto& e) { return e.ppli.object_id == obj_id; });
            } else {
                eraseExpired(n.l16_pplis, [&](const auto& e) { return e.ppli.object_id == obj_id; });
            }
        });
    }
    std::optional<EntityInfo> lookupCoalitionSender(u32 sender_id, double lat,
                                                    double lon, int node_coalition) {
        const auto info = entities_.lookupSender(sender_id, lat, lon);
        if (!info.has_value() || info->coalition == kCoalitionNeutral ||
            info->coalition != node_coalition) {
            ++stats_.dropped_coalition;
            return std::nullopt;
        }
        return info;
    }
    static void populateGroundTrack(GroundTrackEntry& entry, u32 tn5,
                                    u32 sender_id, const GroundMarker& m, int ident, double now_sec) {
        if (entry.track_tn5 != tn5) {
            entry.track_tn5 = tn5;
            entry.track.track_tn_octal = formatOctal5(tn5);
        }
        entry.lead_sender_id = sender_id;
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
    void reset() {
        coalitions_ = {};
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
            node.tokens = std::min(node.tokens, cap);
            if (!cfg_.bridge_friendly_ground_to_l16) node.friendly_ground_groups.clear();
        }
        for (auto& coal : coalitions_) coal.coal_tokens = std::min(coal.coal_tokens, coal_cap);
    }
    void addOrUpdateNode(const NodeDescriptor& desc) {
        if (desc.coalition == kCoalitionNeutral) { ++stats_.dropped_neutral; return; }
        if (desc.coalition != kCoalitionRed && desc.coalition != kCoalitionBlue) {
            ++stats_.dropped_coalition;
            return;
        }
        const auto own_sadl = bridgeOwnshipSadlTn(desc.slot);
        const auto own_l16 = bridgeOwnshipL16Stn(desc.slot);
        if (!own_sadl.has_value() || !own_l16.has_value()) return;
        const double init_tokens = static_cast<double>(cfg_.max_tx_burst_per_tick);
        auto [it, inserted] = nodes_.try_emplace(desc.object_id);
        auto& st = it->second;
        if (inserted) st.tokens = init_tokens;
        else if (st.desc.coalition != desc.coalition) st.clearDynamicState(init_tokens);
        if (inserted || st.desc.slot != desc.slot) {
            st.own_sadl_str = formatOctal4(*own_sadl);
            st.own_l16_str = formatOctal5(*own_l16);
        }
        if (inserted || st.desc.callsign != desc.callsign)
            st.sanitized_callsign = sanitizeCallsign(desc.callsign);
        st.desc = desc;
        stats_.active_nodes = static_cast<u64>(nodes_.size());
    }
    void checkAndResetForTimeRewind(double now_sec) {
        if (!last_step_sec_.has_value() || now_sec + kTimeRewindEpsilonSec >= *last_step_sec_) return;
        coalitions_ = {};
        const double init_tokens = static_cast<double>(cfg_.max_tx_burst_per_tick);
        for (auto& [id, node] : nodes_) node.clearDynamicState(init_tokens);
        last_diag_log_sec_.reset();
        last_tier_change_sec_.reset();
        load_tier_ = 0;
        stats_.load_tier = 0u;
        ewma_step_us_ = 0.0;
        last_step_sec_ = now_sec;
    }
    NodeState* resolveRxNode(u32 node_object_id, double now_sec) {
        if (!cfg_.enable_bridge) { ++stats_.dropped_flow_disabled; return nullptr; }
        const auto node_it = nodes_.find(node_object_id);
        if (node_it == nodes_.end() || !std::isfinite(now_sec)) return nullptr;
        checkAndResetForTimeRewind(now_sec);
        return &node_it->second;
    }
    void updateLoadTier(double now_sec) {
        if (!cfg_.adaptive_load_shedding) { load_tier_ = 0; stats_.load_tier = 0u; return; }
        const auto hit = [&](int thr, int budget_us) {
            return (thr > 0 && active_players_ >= static_cast<u32>(thr)) ||
                   ewma_step_us_ >= static_cast<double>(budget_us);
        };
        const int target = hit(cfg_.degrade_tier2_player_threshold, cfg_.step_budget_crit_us) ? 2
                         : hit(cfg_.degrade_tier1_player_threshold, cfg_.step_budget_warn_us) ? 1
                                                                                              : 0;
        int next = load_tier_;
        if (target > load_tier_) {
            next = target;
            last_tier_change_sec_ = now_sec;
        } else if (target < load_tier_ && (!last_tier_change_sec_.has_value() ||
                    (now_sec - *last_tier_change_sec_) >= kTierHysteresisSec)) {
            next = load_tier_ - 1;
            last_tier_change_sec_ = now_sec;
        }
        if (next == load_tier_) return;
        if (diag_logger_) {
            diag_logger_(formatStr("Load tier changed %d -> %d (players=%u ewma_step_us=%llu)",
                                   load_tier_, next, active_players_,
                                   static_cast<unsigned long long>(ewma_step_us_)));
        }
        load_tier_ = next;
        stats_.load_tier = static_cast<u64>(load_tier_);
    }
    bool isFlow5bEnabled() const noexcept {
        if (!cfg_.bridge_friendly_ground_to_l16 || (cfg_.adaptive_load_shedding && load_tier_ >= 1))
            return false;
        return cfg_.prune_feature5b_player_threshold <= 0 ||
               active_players_ < static_cast<u32>(cfg_.prune_feature5b_player_threshold);
    }
    void recordFlow5bDrop() noexcept {
        if (cfg_.bridge_friendly_ground_to_l16) ++stats_.shed_load_tier;
        else ++stats_.dropped_flow_disabled;
    }
    double cadenceScaleForTier(bool critical) const noexcept {
        if (load_tier_ <= 0) return 1.0;
        if (load_tier_ == 1) return critical ? 1.0 : 1.75;
        return critical ? 1.25 : 3.0;
    }
    void reclaimCoalitionLeases(CoalitionState& coal, double now_sec) {
        if (coal.last_reclaim_sec.has_value() &&
            (now_sec - *coal.last_reclaim_sec) < kLeaseReclaimIntervalSec) return;
        coal.last_reclaim_sec = now_sec;
        const double lease_ttl = std::max(60.0, 2.0 * cfg_.track_expiry_sec);
        stats_.reclaimed_tns += coal.echo.reclaimStaleLeases(now_sec, lease_ttl);
        eraseTimedExpired(coal.sadl_tn_to_sender_id, now_sec, lease_ttl);
        eraseTimedExpired(coal.native_sadl_air_objects, now_sec, lease_ttl);
        eraseTimedExpired(coal.native_l16_air_objects, now_sec, lease_ttl);
    }
    void enqueueMiniSpiClear(NodeState& node, const MiniSpi& spi) {
        if (spi.fighter_sadl_tn_octal4.empty()) return;
        pushBoundedClear(node.pending_mini_spi_clears,
                         MiniSpi{spi.fighter_sadl_tn_octal4, spi.lat_deg, spi.lon_deg, 0.0,
                                 kSadlMiniSpiActionCancel, spi.target_index});
    }
    void rekeyNodeMiniSpi(NodeState& node, u32 old_tn4, u32 new_tn4) {
        if (old_tn4 == new_tn4) return;
        for (auto& [obj_id, mapped_tn] : node.fighter_sender_to_mini_spi_tn)
            if (mapped_tn == old_tn4) mapped_tn = new_tn4;
        const auto spi_it = node.mini_spis.find(old_tn4);
        if (spi_it == node.mini_spis.end()) return;
        MiniSpiEntry moved = std::move(spi_it->second);
        node.mini_spis.erase(spi_it);
        if (moved.sent_initial_create) enqueueMiniSpiClear(node, moved.spi);
        moved.spi.fighter_sadl_tn_octal4 = formatOctal4(new_tn4);
        moved.sent_initial_create = false;
        moved.last_tx_sec.reset();
        const auto ex = node.mini_spis.find(new_tn4);
        if (ex == node.mini_spis.end() || moved.last_seen_sec >= ex->second.last_seen_sec)
            node.mini_spis[new_tn4] = std::move(moved);
    }
    void updateRemappedL16Ppli(NodeState& n, L16PpliEntry& entry, u32 new_tn4) {
        const u32 old_tn4 = entry.sadl_tn4;
        if (old_tn4 == new_tn4) return;
        entry.sadl_tn4 = new_tn4;
        entry.ppli.tn_octal = formatOctal4(new_tn4);
        const std::string old_key = formatOctal4(old_tn4), new_key = formatOctal4(new_tn4);
        rekeyNodeMiniSpi(n, old_tn4, new_tn4);
        for (auto& [tkey, e] : n.l16_air_tracks)
            if (e.track.sender_tn_octal == old_key) e.track.sender_tn_octal = new_key;
    }
    void remapBridgedSadlTnInCoalition(int coalition, u32 displaced_tn4, double now_sec) {
        CoalitionState& coal = coalitionState(coalition);
        const std::string old_key = formatOctal4(displaced_tn4);
        forEachCoalitionNode(coalition, [&](NodeState& n) {
            for (auto& [stn5, l16_entry] : n.l16_pplis) {
                if (l16_entry.sadl_tn4 != displaced_tn4) continue;
                const bool allow_join = (!cfg_.prevent_sadl_group_join && !l16_entry.is_awacs);
                if (const auto nt = coal.echo.mapL16ToSadlTn(stn5, false, now_sec, allow_join);
                    nt.has_value() && *nt != displaced_tn4) updateRemappedL16Ppli(n, l16_entry, *nt);
            }
            for (auto& [tkey, trk_entry] : n.l16_air_tracks) {
                if (trk_entry.track.track_tn_octal != old_key) continue;
                if (const auto nt = coal.echo.mapL16ToSadlTn(
                        static_cast<u32>(tkey >> 1), true, now_sec);
                    nt.has_value() && *nt != displaced_tn4) {
                    trk_entry.track.track_tn_octal = formatOctal4(*nt);
                }
            }
        });
    }
    void remapCollidingL16PplisForGroup(int coalition, double now_sec) {
        CoalitionState& coal = coalitionState(coalition);
        forEachCoalitionNode(coalition, [&](NodeState& n) {
            for (auto& [stn5, e] : n.l16_pplis) {
                if ((!cfg_.prevent_sadl_group_join && !e.is_awacs) || e.sadl_tn4 == 0u ||
                    !coal.echo.isNativeSadlFlightGroup(e.sadl_tn4)) {
                    continue;
                }
                if (const auto nt = coal.echo.remapSadlPpliOnGroupCollision(stn5, now_sec);
                    nt.has_value() && *nt != e.sadl_tn4) {
                    updateRemappedL16Ppli(n, e, *nt);
                }
            }
        });
    }
    void maybeReclaimCollidingNativeSadlTn(CoalitionState& coal, const NodeState& node,
                                           u32 sender_id, const EntityInfo& sender_info,
                                           u32 tn4, double now_sec) {
        const bool native_non_l16 =
            sender_id != 0u && sender_id != node.desc.object_id && !nodes_.contains(sender_id) &&
            !sender_info.has_link16 && !sender_info.is_awacs;
        if (native_non_l16 && tn4 != 0u && !isOwnshipSadlTn(tn4) && coal.echo.isEchoSadlTn(tn4) &&
            coal.echo.claimNativeSadlTn(tn4)) {
            remapBridgedSadlTnInCoalition(node.desc.coalition, tn4, now_sec);
        }
    }
    std::optional<u32> resolveOrAllocSadlTn4(CoalitionState& coal, std::string_view raw_tn,
                                                       double now_sec, bool& out_is_echo) {
        out_is_echo = false;
        if (const auto tn4 = parseOctal(raw_tn, 4u); tn4.has_value()) {
            if (coal.echo.isEchoSadlTn(*tn4)) {
                out_is_echo = true;
                return std::nullopt;
            }
            return tn4;
        }
        return isValidSadlId(raw_tn) ? coal.echo.resolveOrAllocNativeSadlTn(raw_tn, now_sec)
                                     : std::nullopt;
    }
    std::optional<ResolvedA10L16Origin> resolveA10L16OriginForMarker(
        const NodeState& node, const CoalitionState& coal,
        u32 source_sadl_tn4, u32 sender_id, double now_sec) const {
        if (source_sadl_tn4 != 0u) {
            if (const auto it = node.sadl_pplis.find(source_sadl_tn4);
                it != node.sadl_pplis.end() && it->second.l16_stn5 != 0u) {
                return ResolvedA10L16Origin{it->second.l16_stn5, it->second.ppli.object_id};
            }
        }
        if (sender_id != 0u) {
            for (const auto& [tn4, entry] : node.sadl_pplis) {
                (void)tn4;
                if (entry.ppli.object_id == sender_id && entry.l16_stn5 != 0u)
                    return ResolvedA10L16Origin{entry.l16_stn5, entry.ppli.object_id};
            }
        }
        u32 obj_id = sender_id;
        if (obj_id == 0u && source_sadl_tn4 != 0u) {
            if (const auto it = coal.sadl_tn_to_sender_id.find(
                    packSadlId(formatOctal4(source_sadl_tn4)));
                it != coal.sadl_tn_to_sender_id.end()) {
                obj_id = it->second.value;
            }
        }
        if (obj_id != 0u) {
            if (const auto it = coal.native_l16_air_objects.find(obj_id);
                it != coal.native_l16_air_objects.end() && it->second.value != 0u &&
                (now_sec - it->second.last_seen_sec) < cfg_.track_expiry_sec) {
                return ResolvedA10L16Origin{it->second.value, obj_id};
            }
        }
        return std::nullopt;
    }
    TargetSorting buildA10SpiTargetSorting(const ResolvedA10L16Origin& origin,
                                           const GroundTrackEntry* existing, bool active) const {
        const bool corr = cfg_.a10_spi_emit_j23_fallback ||
                          cfg_.a10_spi_l16_sorting_env != kTargetSortingEnvPoint;
        TargetSorting ts{};
        ts.mode = active ? kTargetSortingActiveMode : kTargetSortingClearMode;
        ts.environment = cfg_.a10_spi_l16_sorting_env;
        ts.identity = corr ? kIdentHostile : kIdentPending;
        if (!corr) ts.raw_target_tn_override = makeL16PointTn(origin.stn5 & 07777u, 0u);
        else if (existing != nullptr) ts.target_tn_octal5 = existing->track.track_tn_octal;
        if (active && existing != nullptr) {
            ts.lat_deg = existing->track.lat_deg;
            ts.lon_deg = existing->track.lon_deg;
            ts.alt_ft = existing->track.alt_ft;
        }
        ts.sender_stn_octal5 = formatOctal5(origin.stn5);
        ts.sender_object_id = origin.object_id;
        ts.target_object_id = (cfg_.a10_spi_resolve_target_object && existing != nullptr)
                                  ? existing->resolved_target_object_id : 0u;
        return ts;
    }
    void expireNodeState(NodeState& node, double now_sec) {
        eraseTimedExpired(node.l16_pplis, now_sec, cfg_.track_expiry_sec);
        eraseTimedExpired(node.l16_air_tracks, now_sec, cfg_.track_expiry_sec);
        eraseExpired(node.mini_spis, [&](const MiniSpiEntry& e) {
            if ((now_sec - e.last_seen_sec) < cfg_.mini_spi_expiry_sec) return false;
            if (e.sent_initial_create) enqueueMiniSpiClear(node, e.spi);
            return true;
        });
        eraseExpired(node.fighter_sender_to_mini_spi_tn,
                     [&](u32 tn4) { return !node.mini_spis.contains(tn4); });
        eraseTimedExpired(node.sadl_pplis, now_sec, cfg_.track_expiry_sec);
        eraseTimedExpired(node.hostile_ground_markers, now_sec, cfg_.track_expiry_sec);
        if (!cfg_.bridge_friendly_ground_to_l16) node.friendly_ground_groups.clear();
        else eraseTimedExpired(node.friendly_ground_groups, now_sec, cfg_.track_expiry_sec);
        eraseTimedExpired(node.platform_specific_types, now_sec, cfg_.track_expiry_sec);
        eraseExpired(node.awacs_donors,
                     [&](double seen) { return (now_sec - seen) > cfg_.track_expiry_sec; });
    }
    void recordAwacsDonor(NodeState& node, u32 sender_id, double now_sec) {
        if (sender_id == node.desc.object_id) node.is_awacs = true;
        node.awacs_donors[sender_id] = now_sec;
    }
    u32 selectFlow5SenderId(const NodeState& node, double now_sec) const noexcept {
        if (node.is_awacs) return node.desc.object_id;
        u32 best_id = 0u;
        double best_seen = -std::numeric_limits<double>::infinity();
        for (const auto& [donor_id, last_seen] : node.awacs_donors) {
            if ((now_sec - last_seen) <= cfg_.track_expiry_sec && (last_seen > best_seen ||
                 (last_seen == best_seen && (best_id == 0u || donor_id < best_id)))) {
                best_seen = last_seen;
                best_id = donor_id;
            }
        }
        return best_id != 0u ? best_id : node.desc.object_id;
    }
    bool isLockFieldActive(const AirTrack& track) const noexcept {
        if (cfg_.lock_field_index < 0 || cfg_.lock_field_index > 10) return true;
        if (!track.has_j91_fields) return false;
        const double v = track.j91_fields[static_cast<std::size_t>(cfg_.lock_field_index)];
        if (!std::isfinite(v)) return false;
        if (cfg_.lock_field_mask == 0u) return v != 0.0;
        constexpr double kMaxU32 = static_cast<double>(std::numeric_limits<u32>::max());
        return v >= 0.0 && v <= kMaxU32 && (static_cast<u32>(v) & cfg_.lock_field_mask) != 0u;
    }
    void maybeLogJ91Diagnostic(u32 sender_id, const AirTrack& track,
                               std::string_view csv, double now_sec) {
        if (!cfg_.log_j91_diagnostics || !diag_logger_) return;
        if (last_diag_log_sec_.has_value() &&
            (now_sec - *last_diag_log_sec_) < (kDiagLogMinIntervalSec - kCadenceEpsilonSec)) return;
        last_diag_log_sec_ = now_sec;
        std::string msg = formatStr("J91 sender=%u src_tn=%s trk_tn=%s csv=%.*s fields=[",
                                    sender_id, track.sender_tn_octal.c_str(),
                                    track.track_tn_octal.c_str(),
                                    static_cast<int>(csv.size()), csv.data());
        for (std::size_t i = 0u; i < track.j91_fields.size(); ++i) {
            if (i != 0u) msg.push_back(',');
            msg += formatStr("%.6g", track.j91_fields[i]);
        }
        msg.push_back(']');
        diag_logger_(msg);
    }
    std::optional<u32> resolveFighterSadlTn(
        CoalitionState& coal, u32 sender_id, std::optional<u32> sender_stn5,
        double now_sec, bool sender_is_awacs = false) {
        if (sender_id != 0u) {
            if (const auto it = coal.native_sadl_air_objects.find(sender_id);
                it != coal.native_sadl_air_objects.end() &&
                (now_sec - it->second.last_seen_sec) < cfg_.track_expiry_sec) return it->second.value;
        }
        const bool allow_join = (!cfg_.prevent_sadl_group_join && !sender_is_awacs);
        if (sender_stn5.has_value())
            return coal.echo.mapL16ToSadlTn(*sender_stn5, false, now_sec, allow_join);
        if (const auto it = coal.native_l16_air_objects.find(sender_id);
            it != coal.native_l16_air_objects.end() &&
            (now_sec - it->second.last_seen_sec) < cfg_.track_expiry_sec) {
            return coal.echo.mapL16ToSadlTn(it->second.value, false, now_sec, allow_join);
        }
        return coal.echo.allocFallbackSadlTn(sender_id, false, now_sec);
    }
    void onLink16Message(u32 node_object_id, u32 sender_id, std::string_view csv, double now_sec) {
        NodeState* node_ptr = resolveRxNode(node_object_id, now_sec);
        if (node_ptr == nullptr) return;
        NodeState& node = *node_ptr;
        ++stats_.rx_l16;
        const bool want_j91 = cfg_.enable_feature2_l16_tracks_to_sadl ||
            (cfg_.enable_feature3_l16_target_sorting_to_sadl && cfg_.j91_emits_mini_spi);
        if ((!cfg_.enable_feature1_l16_ppli_to_sadl && csv.starts_with("TADIL J,16,")) ||
            (!cfg_.enable_feature2_l16_tracks_to_sadl && csv.starts_with("TADIL J,23,")) ||
            (!cfg_.enable_feature3_l16_target_sorting_to_sadl && csv.starts_with("TADIL J,54,")) ||
            (!want_j91 && csv.starts_with("TADIL J,91,"))) {
            ++stats_.dropped_flow_disabled;
            return;
        }
        DecodedLink16 msg = codec_.decodeLink16(csv, sender_id);
        if (msg.kind == DecodedLink16::Kind::None) {
            if (csv.starts_with("TADIL J,91")) {
                const auto si = entities_.lookupSender(sender_id, 0.0, 0.0);
                if (si.has_value() && si->coalition != node.desc.coalition) ++stats_.dropped_coalition;
                else ++stats_.dropped_malformed_j91;
            }
            return;
        }
        const double lat = (msg.kind == DecodedLink16::Kind::Ppli) ? msg.ppli.lat_deg : 0.0;
        const double lon = (msg.kind == DecodedLink16::Kind::Ppli) ? msg.ppli.lon_deg : 0.0;
        const auto sender_info = lookupCoalitionSender(sender_id, lat, lon, node.desc.coalition);
        if (!sender_info.has_value()) return;
        const u32 eff_sid = (sender_id != 0u) ? sender_id : sender_info->object_id;
        CoalitionState& coal = coalitionState(node.desc.coalition);
        switch (msg.kind) {
            case DecodedLink16::Kind::Ppli:
                handleLink16Ppli(node, coal, eff_sid, *sender_info, msg.ppli, now_sec);
                break;
            case DecodedLink16::Kind::PlatformStatus:
                handleLink16Status(node, coal, eff_sid, *sender_info, msg.status, now_sec);
                break;
            case DecodedLink16::Kind::TargetSorting:
                handleLink16TargetSorting(node, coal, eff_sid, msg.sorting, now_sec);
                break;
            case DecodedLink16::Kind::AirTrack:
                handleLink16AirTrack(node, coal, eff_sid, *sender_info,
                                     std::move(msg.track), csv, now_sec);
                break;
            case DecodedLink16::Kind::None:
                break;
        }
    }
    void handleLink16Ppli(NodeState& node, CoalitionState& coal, u32 sender_id,
                          const EntityInfo& sender_info, const AirPpli& ppli, double now_sec) {
        const auto stn5 = parseOctal(ppli.tn_octal, 5u);
        if (!stn5.has_value()) return;
        if (coal.echo.isEchoL16Stn(*stn5)) { ++stats_.dropped_echo; return; }
        if (sender_info.is_awacs) recordAwacsDonor(node, sender_id, now_sec);
        const bool allow_join = (!cfg_.prevent_sadl_group_join && !sender_info.is_awacs);
        const auto sadl_tn4 = coal.echo.mapL16ToSadlTn(*stn5, false, now_sec, allow_join);
        if (!sadl_tn4.has_value()) return;
        const u32 eff_obj_id = ppli.object_id != 0u ? ppli.object_id : sender_id;
        const bool sender_is_subject = (ppli.object_id == 0u || ppli.object_id == sender_id);
        if (sender_is_subject && sender_id != 0u)
            coal.native_l16_air_objects[sender_id] = TimedValue<u32>{*stn5, now_sec};
        auto rekeyForSender = [&](u32 obj_id) {
            if (const auto it = node.fighter_sender_to_mini_spi_tn.find(obj_id);
                it != node.fighter_sender_to_mini_spi_tn.end()) {
                const u32 old_tn = it->second;
                node.fighter_sender_to_mini_spi_tn.erase(it);
                rekeyNodeMiniSpi(node, old_tn, *sadl_tn4);
            }
        };
        rekeyForSender(eff_obj_id);
        if (sender_is_subject && eff_obj_id != sender_id) rekeyForSender(sender_id);
        if (eff_obj_id != 0u) {
            coal.native_l16_air_objects[eff_obj_id] = TimedValue<u32>{*stn5, now_sec};
            purgeCrossBusPpli(node.desc.coalition, eff_obj_id, true);
        }
        if (eff_obj_id == node.desc.object_id || (eff_obj_id != 0u &&
             isFreshEntry(coal.native_sadl_air_objects, eff_obj_id, now_sec,
                          cfg_.track_expiry_sec))) return;
        int platform = (ppli.platform != 0) ? ppli.platform : kPlatFighter;
        if (const auto ti = node.platform_specific_types.find(*stn5);
            ti != node.platform_specific_types.end() &&
            (now_sec - ti->second.last_seen_sec) < cfg_.track_expiry_sec) {
            platform = mapAirSpecificTypeToSadlPlatform(ti->second.value);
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
        if (is_new || entry.sadl_tn4 != *sadl_tn4) {
            entry.sadl_tn4 = *sadl_tn4;
            entry.ppli.tn_octal = formatOctal4(*sadl_tn4);
        }
        assignPpliKinematics(entry.ppli, ppli, platform, "FTR", eff_obj_id);
        entry.is_awacs = sender_info.is_awacs;
        entry.last_seen_sec = now_sec;
    }
    void handleLink16Status(NodeState& node, CoalitionState& coal, u32 sender_id,
                            const EntityInfo& sender_info, const PlatformStatus& status,
                            double now_sec) {
        const auto stn5 = parseOctal(status.stn_octal5, 5u);
        if (!stn5.has_value()) return;
        if (coal.echo.isEchoL16Stn(*stn5)) { ++stats_.dropped_echo; return; }
        node.platform_specific_types[*stn5] = TimedValue<int>{status.air_specific_type, now_sec};
        const auto mapped_it = coal.native_l16_air_objects.find(sender_id);
        const bool owns_stn =
            mapped_it != coal.native_l16_air_objects.end() && mapped_it->second.value == *stn5;
        if (sender_info.is_awacs || (status.air_specific_type == kAirSpecificE3 && owns_stn))
            recordAwacsDonor(node, sender_id, now_sec);
        if (const auto pi = node.l16_pplis.find(*stn5); pi != node.l16_pplis.end()) {
            pi->second.ppli.platform = mapAirSpecificTypeToSadlPlatform(status.air_specific_type);
        }
    }
    void handleLink16TargetSorting(NodeState& node, CoalitionState& coal, u32 sender_id,
                                   const TargetSorting& sorting, double now_sec) {
        const auto sender_stn5 = parseOctal(sorting.sender_stn_octal5, 5u);
        if (!sender_stn5.has_value()) return;
        if (coal.echo.isEchoL16Stn(*sender_stn5)) { ++stats_.dropped_echo; return; }
        const u32 eff_sid = (sorting.sender_object_id != 0u) ? sorting.sender_object_id : sender_id;
        const auto pi = node.l16_pplis.find(*sender_stn5);
        const bool is_awacs = (pi != node.l16_pplis.end() && pi->second.is_awacs);
        const auto fighter_tn4 = resolveFighterSadlTn(coal, eff_sid, sender_stn5, now_sec, is_awacs);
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
            sorting.mode == kTargetSortingActiveMode) return;
        const bool is_ag =
            (sorting.environment != kTargetSortingEnvAir || sorting.target_object_id == 0u);
        auto& e = node.mini_spis[*fighter_tn4];
        if (!is_ag && e.from_target_sorting && e.is_ground_target_sorting &&
            (now_sec - e.last_seen_sec) < cfg_.mini_spi_expiry_sec) return;
        if (e.spi.fighter_sadl_tn_octal4.empty()) {
            e.spi.fighter_sadl_tn_octal4 = formatOctal4(*fighter_tn4);
        }
        e.spi.lat_deg = sorting.lat_deg;
        e.spi.lon_deg = sorting.lon_deg;
        e.spi.alt_ft = sorting.alt_ft;
        e.last_seen_sec = now_sec;
        e.from_target_sorting = true;
        e.is_ground_target_sorting = is_ag;
    }
    bool evictWorstAirTrackIfBetter(NodeState& node, int new_pri, double new_range_nm) {
        if (node.l16_air_tracks.empty()) return false;
        auto worst_it = node.l16_air_tracks.end();
        int worst_pri = std::numeric_limits<int>::max();
        double worst_dist = -1.0;
        for (auto it = node.l16_air_tracks.begin(); it != node.l16_air_tracks.end(); ++it) {
            const int pri = identityPriority(it->second.track.identity);
            const double dist = approxDistanceNm(node.desc.lat_deg, node.desc.lon_deg,
                                                 it->second.track.lat_deg, it->second.track.lon_deg);
            if (worst_it == node.l16_air_tracks.end() || pri < worst_pri ||
                (pri == worst_pri && dist > worst_dist)) {
                worst_it = it;
                worst_pri = pri;
                worst_dist = dist;
            }
        }
        if (new_pri > worst_pri || (new_pri == worst_pri && new_range_nm < worst_dist - 1.0)) {
            node.l16_air_tracks.erase(worst_it);
            ++stats_.evicted_low_priority_track;
            return true;
        }
        return false;
    }
    void handleLink16AirTrack(NodeState& node, CoalitionState& coal, u32 sender_id,
                              const EntityInfo& sender_info, AirTrack track, std::string_view csv,
                              double now_sec) {
        if (track.is_j91_fighter_donor) {
            const bool ok = track.has_j91_fields ? areAllFinite(track.j91_fields)
                                                 : validateJ91Ext0Csv(csv, track.j91_fields);
            if (!ok) { ++stats_.dropped_malformed_j91; return; }
            track.has_j91_fields = true;
            maybeLogJ91Diagnostic(sender_id, track, csv, now_sec);
        }
        std::optional<u32> sender_stn5;
        if (!track.sender_tn_octal.empty()) {
            sender_stn5 = parseOctal(track.sender_tn_octal, 5u);
            if (sender_stn5.has_value() && coal.echo.isEchoL16Stn(*sender_stn5)) {
                ++stats_.dropped_echo;
                return;
            }
        }
        const auto track_tn5 =
            track.track_tn_octal.empty() ? std::nullopt : parseOctal(track.track_tn_octal, 5u);
        if (track_tn5.has_value() &&
            (coal.echo.isEchoL16TrackTn(*track_tn5) || coal.echo.isEchoL16Stn(*track_tn5))) {
            ++stats_.dropped_echo;
            return;
        }
        if (!track_tn5.has_value() && (!track.is_j91_fighter_donor || track.object_id == 0u)) return;
        if (!isHostileOrUnknownIdentity(track.identity)) { ++stats_.dropped_friendly_track; return; }
        if (track.object_id != 0u) {
            const auto ti = entities_.lookupSender(track.object_id, track.lat_deg, track.lon_deg);
            if (track.object_id == node.desc.object_id ||
                (ti.has_value() && ti->coalition == node.desc.coalition)) {
                ++stats_.dropped_friendly_track;
                return;
            }
        }
        if (!track.is_j91_fighter_donor && sender_info.is_awacs) {
            recordAwacsDonor(node, sender_id, now_sec);
        }
        const bool is_j91 = track.is_j91_fighter_donor;
        const bool lock_active = is_j91 && isLockFieldActive(track);
        const double spi_lat = track.lat_deg, spi_lon = track.lon_deg, spi_alt = track.alt_ft;
        const auto fighter_tn4 =
            resolveFighterSadlTn(coal, sender_id, sender_stn5, now_sec, sender_info.is_awacs);
        if (cfg_.enable_feature2_l16_tracks_to_sadl) {
            const double max_range_nm = (cfg_.max_air_track_range_nm <= 0.0) ? 0.0
                : (load_tier_ >= 2) ? (cfg_.max_air_track_range_nm * 0.65)
                                    : cfg_.max_air_track_range_nm;
            const double range_nm =
                approxDistanceNm(node.desc.lat_deg, node.desc.lon_deg, track.lat_deg, track.lon_deg);
            if (isValidGeoCoord(node.desc.lat_deg, node.desc.lon_deg) && max_range_nm > 0.0 &&
                range_nm > max_range_nm) {
                ++stats_.dropped_range_gate;
                if (!(cfg_.j91_emits_mini_spi && lock_active && fighter_tn4.has_value())) return;
            } else {
                const u64 track_key = (track.object_id != 0u)
                    ? ((static_cast<u64>(track.object_id) << 1) | 1ull)
                    : (static_cast<u64>(*track_tn5) << 1);
                const std::string src_tn =
                    fighter_tn4.has_value() ? formatOctal4(*fighter_tn4) : node.own_sadl_str;
                const bool sender_awacs = !is_j91 && sender_info.is_awacs;
                if (const auto ex_it = node.l16_air_tracks.find(track_key);
                    ex_it != node.l16_air_tracks.end()) {
                    auto& e = ex_it->second;
                    const bool fresh = (now_sec - e.last_seen_sec) < 10.0;
                    if (!src_tn.empty() && (e.track.sender_tn_octal.empty() || !fresh ||
                                            (!e.from_awacs && sender_awacs))) {
                        e.track.sender_tn_octal = src_tn;
                        e.from_awacs = sender_awacs;
                    }
                    if (!fresh ||
                        identityPriority(e.track.identity) <= identityPriority(track.identity)) {
                        e.track.identity = track.identity;
                    }
                    if (track.air_specific_type != 0 || e.track.air_specific_type == 0) {
                        e.track.air_specific_type = track.air_specific_type;
                        e.track.platform = (track.platform != 0) ? track.platform : kPlatFighter;
                    }
                    e.track.lat_deg = track.lat_deg;
                    e.track.lon_deg = track.lon_deg;
                    e.track.alt_ft = track.alt_ft;
                    e.track.course_deg = track.course_deg;
                    e.track.speed_kt = track.speed_kt;
                    if (track.object_id != 0u) e.track.object_id = track.object_id;
                    e.last_seen_sec = now_sec;
                } else {
                    const int max_tracks = (load_tier_ >= 2) ? std::max(4, cfg_.max_air_tracks / 2)
                                                             : cfg_.max_air_tracks;
                    if (static_cast<int>(node.l16_air_tracks.size()) >= max_tracks) {
                        eraseTimedExpired(node.l16_air_tracks, now_sec, cfg_.track_expiry_sec);
                    }
                    const int cap = max_tracks;
                    const bool can_insert = static_cast<int>(node.l16_air_tracks.size()) < cap ||
                        evictWorstAirTrackIfBetter(node, identityPriority(track.identity), range_nm);
                    if (!can_insert) {
                        ++stats_.dropped_air_track_cap;
                    } else if (const auto sadl_tn = track_tn5.has_value()
                                   ? coal.echo.mapL16ToSadlTn(*track_tn5, true, now_sec)
                                   : coal.echo.allocFallbackSadlTn(track.object_id, true, now_sec);
                               sadl_tn.has_value()) {
                        track.has_j91_fields = false;
                        track.j91_fields = {};
                        auto& e = node.l16_air_tracks[track_key];
                        e.track = std::move(track);
                        e.track.sender_tn_octal = src_tn;
                        e.track.track_tn_octal = formatOctal4(*sadl_tn);
                        if (e.track.platform == 0) e.track.platform = kPlatFighter;
                        e.from_awacs = sender_awacs;
                        e.last_seen_sec = now_sec;
                    }
                }
            }
        }
        if (cfg_.j91_emits_mini_spi && lock_active && fighter_tn4.has_value()) {
            const auto own_it = coal.native_l16_air_objects.find(sender_id);
            const bool has_own_stn = own_it != coal.native_l16_air_objects.end() &&
                (now_sec - own_it->second.last_seen_sec) < cfg_.track_expiry_sec;
            auto& spi = node.mini_spis[*fighter_tn4];
            const bool active_ts =
                spi.from_target_sorting && (now_sec - spi.last_seen_sec) < cfg_.mini_spi_expiry_sec;
            if (!active_ts && (spi.spi.fighter_sadl_tn_octal4.empty() || now_sec >= spi.last_seen_sec)) {
                if (spi.spi.fighter_sadl_tn_octal4.empty()) {
                    spi.spi.fighter_sadl_tn_octal4 = formatOctal4(*fighter_tn4);
                }
                spi.spi.lat_deg = spi_lat;
                spi.spi.lon_deg = spi_lon;
                spi.spi.alt_ft = spi_alt;
                spi.last_seen_sec = now_sec;
                spi.from_target_sorting = false;
            }
            if (!sender_stn5.has_value() && !has_own_stn) {
                node.fighter_sender_to_mini_spi_tn[sender_id] = *fighter_tn4;
            }
        }
    }
    void onSadlMessage(u32 node_object_id, u32 sender_id, std::string_view csv, double now_sec) {
        NodeState* node_ptr = resolveRxNode(node_object_id, now_sec);
        if (node_ptr == nullptr) return;
        NodeState& node = *node_ptr;
        ++stats_.rx_sadl;
        CoalitionState& coal = coalitionState(node.desc.coalition);
        if (csv.starts_with("K05.01,") && !isFlow5bEnabled()) {
            if (const auto tn4 = parseOctal(extractCsvCol1(csv), 4u);
                tn4.has_value() && !coal.echo.isEchoSadlTn(*tn4)) {
                coal.echo.recordNativeSadlTn(*tn4);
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
        auto resolveSender = [&](double lat, double lon, std::string_view raw_src_tn,
                                 bool use_cache) -> std::optional<EntityInfo> {
            u32 query_sid = sender_id;
            const u64 packed_src = packSadlId(raw_src_tn);
            if (use_cache && query_sid == 0u && packed_src != 0ull) {
                if (const auto it = coal.sadl_tn_to_sender_id.find(packed_src);
                    it != coal.sadl_tn_to_sender_id.end()) query_sid = it->second.value;
            }
            return lookupCoalitionSender(query_sid, lat, lon, node.desc.coalition);
        };
        auto recordSadlSender = [&](std::string_view raw_src_tn, u32 eff_sid,
                                    const EntityInfo& info, bool check_ownship) {
            const u64 packed = packSadlId(raw_src_tn);
            const auto src_tn4 = parseOctal(raw_src_tn, 4u);
            if (packed == 0ull || eff_sid == 0u ||
                (check_ownship && src_tn4.has_value() && isOwnshipSadlTn(*src_tn4))) return;
            const bool native_non_l16 = check_ownship && eff_sid != node.desc.object_id &&
                !nodes_.contains(eff_sid) && !info.has_link16 && !info.is_awacs;
            if (native_non_l16 || !(src_tn4.has_value() && coal.echo.isEchoSadlTn(*src_tn4))) {
                coal.sadl_tn_to_sender_id[packed] = TimedValue<u32>{eff_sid, now_sec};
            }
        };
        auto effSid = [&](const EntityInfo& info) {
            return (info.object_id != 0u) ? info.object_id : sender_id;
        };
        switch (msg.kind) {
            case DecodedSadl::Kind::AirPpli: {
                const auto& p = msg.air_ppli;
                const auto info = resolveSender(p.lat_deg, p.lon_deg, p.tn_octal, false);
                if (!info.has_value()) return;
                const u32 esid = effSid(*info);
                recordSadlSender(p.tn_octal, esid, *info, true);
                handleSadlAirPpli(node, coal, esid, *info, p, now_sec);
                break;
            }
            case DecodedSadl::Kind::HostileGroundOrSpi: {
                const auto& m = msg.ground_marker;
                const auto info = resolveSender(0.0, 0.0, m.source_tn_octal4, true);
                if (!info.has_value()) return;
                handleSadlGroundMarker(node, coal, effSid(*info), *info, m, true, now_sec);
                break;
            }
            case DecodedSadl::Kind::GroundPpli: {
                const auto& m = msg.ground_marker;
                const auto info = resolveSender(m.lat_deg, m.lon_deg, m.source_tn_octal4, true);
                if (!info.has_value()) return;
                const u32 esid = effSid(*info);
                recordSadlSender(m.source_tn_octal4, esid, *info, false);
                handleSadlGroundMarker(node, coal, esid, *info, m, false, now_sec);
                break;
            }
            case DecodedSadl::Kind::AirTrack: {
                if (!resolveSender(0.0, 0.0, msg.air_track.sender_tn_octal, true).has_value()) return;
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
    void handleSadlAirPpli(NodeState& node, CoalitionState& coal, u32 sender_id,
                           const EntityInfo& sender_info, const AirPpli& ppli, double now_sec) {
        if (const auto raw = parseOctal(ppli.tn_octal, 4u); raw.has_value()) {
            maybeReclaimCollidingNativeSadlTn(coal, node, sender_id, sender_info, *raw, now_sec);
        }
        bool is_echo = false;
        const auto sadl_tn4 = resolveOrAllocSadlTn4(coal, ppli.tn_octal, now_sec, is_echo);
        if (is_echo) { ++stats_.dropped_echo; return; }
        if (!sadl_tn4.has_value()) return;
        const u32 eff_obj_id = (ppli.object_id != 0u) ? ppli.object_id : sender_id;
        if (eff_obj_id != 0u) {
            coal.native_sadl_air_objects[eff_obj_id] = TimedValue<u32>{*sadl_tn4, now_sec};
            purgeCrossBusPpli(node.desc.coalition, eff_obj_id, false);
            if (eff_obj_id == node.desc.object_id || sender_info.has_link16 || sender_info.is_awacs ||
                isFreshEntry(coal.native_l16_air_objects, eff_obj_id, now_sec, cfg_.track_expiry_sec)) {
                coal.echo.recordNativeSadlTn(*sadl_tn4);
                node.sadl_pplis.erase(*sadl_tn4);
                return;
            }
        }
        coal.echo.recordNativeSadlTn(*sadl_tn4);
        coal.echo.recordNativeSadlFlightGroup(*sadl_tn4);
        remapCollidingL16PplisForGroup(node.desc.coalition, now_sec);
        const auto l16_stn5 = coal.echo.mapSadlToL16Stn(*sadl_tn4);
        if (!l16_stn5.has_value()) return;
        auto& entry = node.sadl_pplis[*sadl_tn4];
        if (entry.l16_stn5 != *l16_stn5) {
            entry.l16_stn5 = *l16_stn5;
            entry.ppli.tn_octal = formatOctal5(*l16_stn5);
        }
        assignPpliKinematics(entry.ppli, ppli, (ppli.platform != 0) ? ppli.platform : kPlatAttack,
                             "A10", eff_obj_id);
        entry.last_seen_sec = now_sec;
    }
    void handleSadlGroundMarker(NodeState& node, CoalitionState& coal, u32 sender_id,
                                const EntityInfo& sender_info, const GroundMarker& marker,
                                bool is_hostile, double now_sec) {
        const auto src_tn4 =
            marker.source_tn_octal4.empty() ? std::nullopt : parseOctal(marker.source_tn_octal4, 4u);
        const auto trk_tn4 =
            marker.track_tn_octal4.empty() ? std::nullopt : parseOctal(marker.track_tn_octal4, 4u);
        if (src_tn4.has_value()) {
            maybeReclaimCollidingNativeSadlTn(coal, node, sender_id, sender_info, *src_tn4, now_sec);
        }
        if ((src_tn4.has_value() && coal.echo.isEchoSadlTn(*src_tn4)) ||
            (trk_tn4.has_value() && coal.echo.isEchoSadlTn(*trk_tn4))) { ++stats_.dropped_echo; return; }
        if (src_tn4.has_value()) coal.echo.recordNativeSadlTn(*src_tn4);
        if (is_hostile) {
            if ((marker.is_spi && !cfg_.enable_feature5a_sadl_spi_to_l16) ||
                (!marker.is_spi && !cfg_.enable_feature5a_hostile_ground_to_l16)) {
                ++stats_.dropped_flow_disabled;
                return;
            }
            bool src_echo = false;
            const auto mapped_src = marker.source_tn_octal4.empty()
                ? std::nullopt : resolveOrAllocSadlTn4(coal, marker.source_tn_octal4, now_sec, src_echo);
            if (src_echo) { ++stats_.dropped_echo; return; }
            const u64 src_part = mapped_src.value_or(src_tn4.value_or(sender_id));
            const u64 spi_bit = (marker.is_spi || marker.spi_cleared) ? kHostileSpiKeyBit : 0ull;
            const u64 stable_key =
                kHostileStableKeyBit | (src_part << 16) | spi_bit | trk_tn4.value_or(0u);
            if (marker.spi_cleared) {
                const auto it = node.hostile_ground_markers.find(stable_key);
                const GroundTrackEntry* ex =
                    it != node.hostile_ground_markers.end() ? &it->second : nullptr;
                if (const auto origin = resolveA10L16OriginForMarker(
                        node, coal, mapped_src.value_or(ex ? ex->source_sadl_tn4 : 0u),
                        sender_id, now_sec)) {
                    pushBoundedClear(node.pending_target_sorting_clears,
                                     buildA10SpiTargetSorting(*origin, ex, false));
                }
                if (it != node.hostile_ground_markers.end()) node.hostile_ground_markers.erase(it);
                return;
            }
            const auto track_tn5 = coal.echo.allocGroundL16TrackTn(stable_key, now_sec);
            if (!track_tn5.has_value()) return;
            auto& entry = node.hostile_ground_markers[stable_key];
            populateGroundTrack(entry, *track_tn5, sender_id, marker, kIdentHostile, now_sec);
            entry.source_sadl_tn4 = mapped_src.value_or(0u);
            entry.is_spi = marker.is_spi;
            entry.resolved_target_object_id = (marker.is_spi && cfg_.a10_spi_resolve_target_object)
                ? entities_.lookupTargetObjectNear(node.desc.coalition, marker.lat_deg,
                                                   marker.lon_deg, marker.alt_ft) : 0u;
            // Keep J,23 track.object_id at 0 so FA-18C SA keeps 0 kt tracks; J,54 retains resolved ID.
            entry.track.object_id = 0u;
            return;
        }
        if (!isFlow5bEnabled()) { recordFlow5bDrop(); return; }
        const u64 gkey = sender_info.group_key != 0u ? sender_info.group_key : sender_id;
        if (const auto ex = node.friendly_ground_groups.find(gkey);
            ex != node.friendly_ground_groups.end()) {
            if (ex->second.lead_sender_id == sender_id) {
                populateGroundTrack(ex->second, ex->second.track_tn5, sender_id, marker,
                                    kIdentFriend, now_sec);
            }
            return;
        }
        const int cap = cfg_.max_friendly_ground_groups;
        if (static_cast<int>(node.friendly_ground_groups.size()) >= cap) {
            eraseTimedExpired(node.friendly_ground_groups, now_sec, cfg_.track_expiry_sec);
        }
        if (static_cast<int>(node.friendly_ground_groups.size()) >= cap) {
            ++stats_.dropped_group_cap;
            return;
        }
        const auto tn5 = coal.echo.allocGroundL16TrackTn(gkey & ~kHostileStableKeyBit, now_sec);
        if (!tn5.has_value()) return;
        GroundTrackEntry entry;
        populateGroundTrack(entry, *tn5, sender_id, marker, kIdentFriend, now_sec);
        entry.track.object_id = sender_id;
        node.friendly_ground_groups.emplace(gkey, std::move(entry));
    }
    void step(double now_sec) {
        if (!std::isfinite(now_sec)) return;
        checkAndResetForTimeRewind(now_sec);
        last_step_sec_ = now_sec;
        if (!cfg_.enable_bridge) return;
        updateLoadTier(now_sec);
        std::array<NodeState*, kMaxBridgeSlots> red{}, blue{};
        std::size_t red_n = 0u, blue_n = 0u;
        for (auto& [id, node] : nodes_) {
            if (node.desc.coalition == kCoalitionRed && red_n < red.size()) red[red_n++] = &node;
            else if (node.desc.coalition == kCoalitionBlue && blue_n < blue.size())
                blue[blue_n++] = &node;
        }
        auto runCoal = [&](int cid, NodeState** list, std::size_t count) {
            if (count == 0u) return;
            CoalitionState& coal = coalitionState(cid);
            reclaimCoalitionLeases(coal, now_sec);
            int coal_budget = refillTokenBucket(coal.coal_tokens, coal.last_coal_refill_sec, now_sec,
                cfg_.coalition_max_tx_msgs_per_sec, cfg_.coalition_max_tx_burst_per_tick);
            const std::size_t start = coal.rr_node_offset % count;
            coal.rr_node_offset = (start + 1u) % count;
            for (std::size_t i = 0u; i < count; ++i)
                stepNode(*list[(start + i) % count], coal, coal_budget, now_sec);
        };
        runCoal(kCoalitionRed, red.data(), red_n);
        runCoal(kCoalitionBlue, blue.data(), blue_n);
    }
    void stepNode(NodeState& node, CoalitionState& coal, int& coal_budget, double now_sec) {
        if (node.first_added_sec < 0.0) node.first_added_sec = now_sec;
        const auto self_info = entities_.lookupSender(node.desc.object_id, 0.0, 0.0);
        if (!node.is_awacs && self_info.has_value() &&
            self_info->coalition == node.desc.coalition && self_info->is_awacs) node.is_awacs = true;
        expireNodeState(node, now_sec);
        int budget = refillTokenBucket(node.tokens, node.last_token_refill_sec, now_sec,
                                       cfg_.max_tx_msgs_per_sec, cfg_.max_tx_burst_per_tick);
        const u32 f5_sid = selectFlow5SenderId(node, now_sec);
        constexpr double kNever = -std::numeric_limits<double>::infinity();
        const bool own_sadl_fresh = isFreshEntry(
            coal.native_sadl_air_objects, node.desc.object_id, now_sec, cfg_.track_expiry_sec);
        const bool awacs_hold = self_info.has_value() && self_info->coalition == node.desc.coalition &&
            !self_info->is_player && self_info->is_awacs && self_info->has_link16 &&
            (now_sec - node.first_added_sec) < (kOwnshipSadlHoldSec - kCadenceEpsilonSec);
        const bool emit_donor_hb = !node.is_awacs && node.desc.l16_owned && self_info.has_value() &&
            self_info->coalition == node.desc.coalition && !self_info->is_awacs &&
            f5_sid == node.desc.object_id;
        const double crit_s = cadenceScaleForTier(true), non_crit_s = cadenceScaleForTier(false);
        const bool corr_j23 = cfg_.a10_spi_emit_j23_fallback ||
                              cfg_.a10_spi_l16_sorting_env != kTargetSortingEnvPoint;
        auto& cands = scratch_candidates_;
        cands.clear();
        auto push = [&](CandidateKind kind, std::optional<double>* stamp, double cadence,
                        u64 key, u32 sid, const void* item, u32 ostn = 0u, u32 oobj = 0u) {
            if (stamp != nullptr && !isDue(*stamp, now_sec, cadence)) return;
            const double sort_tx = stamp ? stamp->value_or(kNever) : kNever;
            cands.push_back(TxCandidate{kind, sort_tx, key, sid, ostn, oobj, item, stamp});
        };
        using CK = CandidateKind;
        const auto& c = cfg_;
        const double hb_c = c.heartbeat_cadence_sec * crit_s;
        const double pp_c = c.ppli_cadence_sec * non_crit_s;
        const double st_c = c.status_cadence_sec * non_crit_s;
        const double ar_c = c.air_contact_cadence_sec * non_crit_s;
        const double hg_c = c.hostile_ground_cadence_sec * non_crit_s;
        const double fg_c = c.friendly_ground_cadence_sec * non_crit_s;
        const u32 nid = node.desc.object_id;
        if (!(own_sadl_fresh || awacs_hold))
            push(CK::Heartbeat, &node.last_heartbeat_tx_sec, hb_c, nid, nid, nullptr);
        if (emit_donor_hb) {
            push(CK::L16DonorHeartbeat, &node.last_l16_heartbeat_tx_sec, hb_c, nid, nid, nullptr);
            push(CK::L16DonorStatus, &node.last_l16_donor_status_tx_sec, st_c, nid, nid, nullptr);
        }
        std::bitset<4096> held_sadl_tns{};
        for (auto& [stn5, e] : node.l16_pplis) {
            if (e.hold_for_dual_stack_check &&
                (now_sec - e.first_seen_sec) < (kDualStackHoldSec - kCadenceEpsilonSec)) {
                if (e.sadl_tn4 < 4096u) held_sadl_tns.set(e.sadl_tn4);
                continue;
            }
            if (c.enable_feature1_l16_ppli_to_sadl)
                push(CK::Flow1SadlPpli, &e.last_tx_sec, pp_c, stn5, nid, &e);
        }
        if (c.enable_feature4_sadl_ppli_to_l16) {
            for (auto& [tn4, e] : node.sadl_pplis) {
                const u32 sid = e.ppli.object_id != 0u ? e.ppli.object_id : nid;
                push(CK::Flow4L16Ppli, &e.last_ppli_tx_sec, pp_c, tn4, sid, &e);
                push(CK::Flow4L16Status, &e.last_status_tx_sec, st_c, tn4, sid, &e);
                if (emit_donor_hb) push(CK::Flow4L16SurvTrack, &e.last_surv_tx_sec, pp_c, tn4, nid, &e);
            }
        }
        if (c.enable_feature3_l16_target_sorting_to_sadl) {
            for (std::size_t i = 0u; i < node.pending_mini_spi_clears.size(); ++i)
                push(CK::Flow3MiniSpiClear, nullptr, 0.0, i, nid, &node.pending_mini_spi_clears[i]);
            for (auto& [tn4, e] : node.mini_spis) {
                if (tn4 < 4096u && held_sadl_tns.test(tn4)) continue;
                push(CK::Flow3MiniSpi, &e.last_tx_sec, c.mini_spi_cadence_sec * crit_s, tn4, nid, &e);
            }
        }
        if (c.enable_feature5a_sadl_spi_to_l16) {
            for (std::size_t i = 0u; i < node.pending_target_sorting_clears.size(); ++i) {
                const auto& ts = node.pending_target_sorting_clears[i];
                push(CK::Flow5aTargetSortingClear, nullptr, 0.0, i,
                     ts.sender_object_id != 0u ? ts.sender_object_id : f5_sid, &ts);
            }
        }
        for (auto& [key, e] : node.hostile_ground_markers) {
            if ((!e.is_spi && c.enable_feature5a_hostile_ground_to_l16) ||
                (e.is_spi && c.enable_feature5a_sadl_spi_to_l16 && corr_j23))
                push(CK::Flow5aHostileGround, &e.last_tx_sec, hg_c, key, f5_sid, &e);
            const double sort_cad = c.hostile_ground_cadence_sec * crit_s;
            if (e.is_spi && c.enable_feature5a_sadl_spi_to_l16 &&
                isDue(e.last_sorting_tx_sec, now_sec, sort_cad)) {
                if (const auto origin = resolveA10L16OriginForMarker(
                        node, coal, e.source_sadl_tn4, e.lead_sender_id, now_sec)) {
                    push(CK::Flow5aTargetSorting, &e.last_sorting_tx_sec, sort_cad,
                         key, origin->object_id != 0u ? origin->object_id : f5_sid,
                         &e, origin->stn5, origin->object_id);
                }
            }
        }
        if (c.enable_feature2_l16_tracks_to_sadl) {
            for (auto& [key, e] : node.l16_air_tracks)
                push(CK::Flow2SadlAirTrack, &e.last_tx_sec, ar_c, key, nid, &e);
        }
        if (isFlow5bEnabled()) {
            for (auto& [key, e] : node.friendly_ground_groups)
                push(CK::Flow5bFriendlyGround, &e.last_tx_sec, fg_c, key, f5_sid, &e);
        }
        std::sort(cands.begin(), cands.end(), [](const TxCandidate& a, const TxCandidate& b) {
            const int pa = static_cast<int>(candMeta(a.kind).priority);
            const int pb = static_cast<int>(candMeta(b.kind).priority);
            if (pa != pb) return pa < pb;
            if (a.sort_last_tx_sec != b.sort_last_tx_sec) return a.sort_last_tx_sec < b.sort_last_tx_sec;
            if (a.kind != b.kind) return static_cast<int>(a.kind) < static_cast<int>(b.kind);
            return a.key < b.key;
        });
        std::uint16_t clear_mask = 0u, mini_clear_mask = 0u;
        auto markClear = [](std::uint16_t& mask, const std::string& out, u64 idx) {
            if (!out.empty() && idx < kMaxPendingSortingClears) {
                mask |= static_cast<std::uint16_t>(1u << idx);
            }
        };
        for (const auto& cand : cands) {
            if (budget <= 0 || coal_budget <= 0) { ++stats_.dropped_tx_budget; continue; }
            std::string csv = encodeCandidate(node, cand, clear_mask, mini_clear_mask, markClear);
            if (csv.empty()) continue;
            if (cand.stamp_on_tx != nullptr) *cand.stamp_on_tx = now_sec;
            const CandMeta meta = candMeta(cand.kind);
            TxEnvelope env{meta.priority, meta.channel, cand.sender_id, std::move(csv)};
            sink_.send(nid, env);
            node.tokens = std::max(0.0, node.tokens - 1.0);
            coal.coal_tokens = std::max(0.0, coal.coal_tokens - 1.0);
            --budget;
            --coal_budget;
            if (meta.channel == TxChannel::Sadl) ++stats_.tx_sadl;
            else ++stats_.tx_l16;
        }
        eraseMarkedIndices(node.pending_target_sorting_clears, clear_mask);
        eraseMarkedIndices(node.pending_mini_spi_clears, mini_clear_mask);
    }
    template <typename MarkFn>
    std::string encodeCandidate(const NodeState& node, const TxCandidate& cand,
                                std::uint16_t& clear_mask, std::uint16_t& mini_clear_mask,
                                MarkFn&& markClear) {
        using CK = CandidateKind;
        switch (cand.kind) {
            case CK::Heartbeat:
                return node.desc.is_air
                    ? codec_.encodeSadlAirPpli(makeOwnshipAirPpli(
                          node.desc, node.sanitized_callsign, node.own_sadl_str, false))
                    : codec_.encodeSadlGroundPpli(GroundMarker{
                          node.own_sadl_str, node.own_sadl_str, false, false, false, kPlatUnknown,
                          node.desc.lat_deg, node.desc.lon_deg, node.desc.alt_ft,
                          node.desc.course_deg, node.desc.speed_kt});
            case CK::L16DonorHeartbeat:
                return codec_.encodeL16AirPpli(makeOwnshipAirPpli(
                    node.desc, node.sanitized_callsign, node.own_l16_str, true));
            case CK::L16DonorStatus:
                return codec_.encodeL16PlatformStatus(
                    {node.own_l16_str, kDefaultA10FuelPercent, kAirSpecificE3});
            case CK::Flow4L16Status:
                return codec_.encodeL16PlatformStatus(
                    {static_cast<const SadlPpliEntry*>(cand.item)->ppli.tn_octal,
                     kDefaultA10FuelPercent, kAirSpecificA10});
            case CK::Flow1SadlPpli:
                return codec_.encodeSadlAirPpli(static_cast<const L16PpliEntry*>(cand.item)->ppli);
            case CK::Flow4L16Ppli:
                return codec_.encodeL16AirPpli(static_cast<const SadlPpliEntry*>(cand.item)->ppli);
            case CK::Flow4L16SurvTrack: {
                const auto& e = *static_cast<const SadlPpliEntry*>(cand.item);
                if (e.l16_stn5 == 0u) return {};
                const auto& p = e.ppli;
                return codec_.encodeL16AirTrack(
                    AirTrack{{}, p.tn_octal, kIdentFriend, p.platform, kAirSpecificA10, p.lat_deg,
                             p.lon_deg, p.alt_ft, p.course_deg, p.speed_kt, p.object_id},
                    e.l16_stn5, kAirSpecificA10);
            }
            case CK::Flow3MiniSpi: {
                auto& e = *const_cast<MiniSpiEntry*>(static_cast<const MiniSpiEntry*>(cand.item));
                MiniSpi out = e.spi;
                out.action = e.sent_initial_create ? kSadlMiniSpiActionUpdate : kSadlMiniSpiActionCreate;
                out.target_index = 1;
                std::string csv = codec_.encodeSadlMiniSpi(out);
                if (!csv.empty()) e.sent_initial_create = true;
                return csv;
            }
            case CK::Flow3MiniSpiClear: {
                std::string csv = codec_.encodeSadlMiniSpi(*static_cast<const MiniSpi*>(cand.item));
                markClear(mini_clear_mask, csv, cand.key);
                return csv;
            }
            case CK::Flow5aTargetSortingClear: {
                const auto& ts = *static_cast<const TargetSorting*>(cand.item);
                std::string csv = codec_.encodeL16TargetSorting(ts);
                markClear(clear_mask, csv, cand.key);
                return csv;
            }
            case CK::Flow5aHostileGround:
            case CK::Flow5bFriendlyGround: {
                const auto& g = *static_cast<const GroundTrackEntry*>(cand.item);
                return codec_.encodeL16AirTrack(g.track, g.track_tn5, 0);
            }
            case CK::Flow5aTargetSorting:
                return codec_.encodeL16TargetSorting(buildA10SpiTargetSorting(
                    {cand.origin_stn5, cand.origin_object_id},
                    static_cast<const GroundTrackEntry*>(cand.item), true));
            case CK::Flow2SadlAirTrack:
                return codec_.encodeSadlAirTrack(static_cast<const L16AirTrackEntry*>(cand.item)->track);
        }
        return {};
    }
    BridgeConfig cfg_;
    IDatalinkCodec& codec_;
    IEntityLookup& entities_;
    ITxSink& sink_;
    LogFn diag_logger_;
    std::array<CoalitionState, 2> coalitions_{};
    std::map<u32, NodeState> nodes_;
    std::vector<TxCandidate> scratch_candidates_;
    BridgeStats stats_{};
    std::optional<double> last_step_sec_, last_diag_log_sec_, last_tier_change_sec_;
    int load_tier_ = 0;
    u32 active_players_ = 0u;
    double ewma_step_us_ = 0.0;
};
BridgeCore::BridgeCore(BridgeConfig cfg, IDatalinkCodec& codec, IEntityLookup& entities, ITxSink& sink)
    : impl_(std::make_unique<Impl>(std::move(cfg), codec, entities, sink)) {}
BridgeCore::~BridgeCore() = default;
void BridgeCore::reset() { impl_->reset(); }
void BridgeCore::configure(const BridgeConfig& cfg) { impl_->configure(cfg); }
void BridgeCore::setDiagnosticLogger(LogFn fn) { impl_->diag_logger_ = std::move(fn); }
void BridgeCore::setRuntimeTelemetry(std::uint32_t players, std::uint64_t step_us) noexcept {
    impl_->active_players_ = players;
    impl_->stats_.active_players = players;
    impl_->stats_.last_step_us = step_us;
    impl_->stats_.max_step_us = std::max(impl_->stats_.max_step_us, step_us);
    const double s = static_cast<double>(step_us);
    impl_->ewma_step_us_ = impl_->ewma_step_us_ <= 0.0 ? s : (0.7 * impl_->ewma_step_us_ + 0.3 * s);
}
void BridgeCore::recordDeadUnitDrop() noexcept { ++impl_->stats_.dropped_dead_unit; }
void BridgeCore::recordDedupedMultiBacn() noexcept { ++impl_->stats_.deduped_multi_bacn; }
void BridgeCore::addOrUpdateNode(const NodeDescriptor& desc) { impl_->addOrUpdateNode(desc); }
void BridgeCore::removeNode(std::uint32_t object_id) {
    impl_->nodes_.erase(object_id);
    impl_->stats_.active_nodes = impl_->nodes_.size();
}
void BridgeCore::onLink16Message(std::uint32_t node_id, std::uint32_t sender_id,
                                 std::string_view csv, double now_sec) {
    impl_->onLink16Message(node_id, sender_id, csv, now_sec);
}
void BridgeCore::onSadlMessage(std::uint32_t node_id, std::uint32_t sender_id,
                               std::string_view csv, double now_sec) {
    impl_->onSadlMessage(node_id, sender_id, csv, now_sec);
}
void BridgeCore::step(double now_sec) { impl_->step(now_sec); }
const BridgeStats& BridgeCore::stats() const noexcept { return impl_->stats_; }
int BridgeCore::currentLoadTier() const noexcept { return impl_->load_tier_; }
}  // namespace dcs_bridge
