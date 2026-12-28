#include "bridge_core.hpp"

#include "j91_validator.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <sstream>
#include <utility>
#include <vector>

namespace dcs_bridge {
namespace {

constexpr double kCadenceEpsilonSec = 1e-9;
constexpr double kTokenEpsilon = 1e-9;
constexpr double kDiagLogMinIntervalSec = 2.0;
constexpr double kDualStackHoldSec = 2.5;
constexpr std::size_t kMaxPendingSortingClears = 16u;
constexpr int kDefaultA10FuelPercent = 100;
constexpr std::uint64_t kHostileStableKeyBit = 1ull << 63;
constexpr std::uint32_t kFallbackSadlTnMin = 04001u;
constexpr std::uint32_t kFallbackSadlTnMax = 06777u;
constexpr std::uint32_t kFallbackSadlPoolSize = kFallbackSadlTnMax - kFallbackSadlTnMin + 1u;
constexpr std::uint32_t kNonOctalSadlTnMin = 03001u;
constexpr std::uint32_t kNonOctalSadlTnMax = 03777u;
constexpr std::uint32_t kNonOctalSadlPoolSize = kNonOctalSadlTnMax - kNonOctalSadlTnMin + 1u;

int identityPriority(int ident) noexcept {
    switch (ident) {
        case kIdentHostile:
            return 4;
        case kIdentSuspect:
            return 3;
        case kIdentPending:
            return 2;
        case kIdentUnknown:
            return 1;
        default:
            return 0;
    }
}

bool isDue(const std::optional<double>& last_tx_sec, double now_sec, double cadence_sec) noexcept {
    return !last_tx_sec.has_value() || (now_sec - *last_tx_sec) >= (cadence_sec - kCadenceEpsilonSec);
}

bool areAllFinite(const std::array<double, 11>& values) noexcept {
    for (double v : values) {
        if (!std::isfinite(v)) {
            return false;
        }
    }
    return true;
}

template <typename Map, typename Pred>
void eraseExpired(Map& map, Pred&& should_erase) {
    for (auto it = map.begin(); it != map.end();) {
        if (should_erase(it->second)) {
            it = map.erase(it);
        } else {
            ++it;
        }
    }
}

enum class CandidateKind : int {
    Heartbeat = 0,
    L16DonorHeartbeat = 1,
    L16DonorStatus = 2,
    Flow1SadlPpli = 3,
    Flow4L16Ppli = 4,
    Flow4L16Status = 5,
    Flow4L16SurvTrack = 6,
    Flow3MiniSpi = 7,
    Flow5aTargetSortingClear = 8,
    Flow5aHostileGround = 9,
    Flow5aTargetSorting = 10,
    Flow2SadlAirTrack = 11,
    Flow5bFriendlyGround = 12,
};

struct TxCandidate {
    TxPriority priority = TxPriority::Heartbeat;
    CandidateKind kind = CandidateKind::Heartbeat;
    double sort_last_tx_sec = -std::numeric_limits<double>::infinity();
    std::uint64_t key = 0;
    std::string str_key;
    TxChannel channel = TxChannel::Sadl;
    std::uint32_t sender_id = 0;
};

}  // namespace

void BridgeCore::NodeState::clearDynamicState(double initial_tokens) noexcept {
    is_awacs = false;
    last_heartbeat_tx_sec.reset();
    last_l16_heartbeat_tx_sec.reset();
    last_l16_donor_status_tx_sec.reset();
    tokens = initial_tokens;
    last_token_refill_sec.reset();

    l16_pplis.clear();
    l16_air_tracks.clear();
    mini_spis.clear();
    fighter_sender_to_mini_spi_key.clear();
    sadl_pplis.clear();
    hostile_ground_markers.clear();
    friendly_ground_groups.clear();
    platform_specific_types.clear();
    sender_id_to_l16_stn.clear();
    awacs_donors.clear();
    pending_target_sorting_clears.clear();
}

BridgeCore::BridgeCore(BridgeConfig cfg, IDatalinkCodec& codec, IEntityLookup& entities,
                       ITxSink& sink)
    : cfg_(std::move(cfg)), codec_(codec), entities_(entities), sink_(sink) {
    normalizeConfig(cfg_);
}

void BridgeCore::reset() {
    coalitions_.clear();
    nodes_.clear();
    stats_ = BridgeStats{};
    has_last_step_ = false;
    last_step_sec_ = 0.0;
    has_last_diag_log_ = false;
    last_diag_log_sec_ = 0.0;
}

void BridgeCore::configure(const BridgeConfig& cfg) {
    cfg_ = cfg;
    normalizeConfig(cfg_);
    const double cap = static_cast<double>(cfg_.max_tx_burst_per_tick);
    for (auto& [id, node] : nodes_) {
        (void)id;
        if (node.tokens > cap) {
            node.tokens = cap;
        }
    }
}

void BridgeCore::setDiagnosticLogger(LogFn fn) {
    diag_logger_ = std::move(fn);
}

void BridgeCore::addOrUpdateNode(const NodeDescriptor& desc) {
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

    auto it = nodes_.find(desc.object_id);
    if (it == nodes_.end()) {
        NodeState state;
        state.desc = desc;
        state.tokens = static_cast<double>(cfg_.max_tx_burst_per_tick);
        nodes_.emplace(desc.object_id, std::move(state));
    } else {
        if (it->second.desc.coalition != desc.coalition) {
            it->second.clearDynamicState(static_cast<double>(cfg_.max_tx_burst_per_tick));
        }
        it->second.desc = desc;
    }
    stats_.active_nodes = static_cast<std::uint64_t>(nodes_.size());
}

void BridgeCore::removeNode(std::uint32_t object_id) {
    nodes_.erase(object_id);
    stats_.active_nodes = static_cast<std::uint64_t>(nodes_.size());
}

void BridgeCore::checkAndResetForTimeRewind(double now_sec) {
    if (has_last_step_ && now_sec < last_step_sec_) {
        resetForTimeRewind();
        last_step_sec_ = now_sec;
    }
}

void BridgeCore::resetForTimeRewind() {
    coalitions_.clear();
    const double initial_tokens = static_cast<double>(cfg_.max_tx_burst_per_tick);
    for (auto& [id, node] : nodes_) {
        (void)id;
        node.clearDynamicState(initial_tokens);
    }
    has_last_diag_log_ = false;
    last_diag_log_sec_ = 0.0;
}

BridgeCore::CoalitionState& BridgeCore::coalitionState(int coalition) {
    return coalitions_[coalition];
}

std::optional<std::uint32_t> BridgeCore::allocFallbackSadlTn(
    CoalitionState& coal, std::unordered_map<std::uint32_t, std::uint32_t>& map,
    std::uint32_t decimal_id) {
    if (const auto it = map.find(decimal_id); it != map.end()) {
        return it->second;
    }

    std::uint32_t candidate = coal.next_fallback_sadl_tn;
    if (candidate < kFallbackSadlTnMin || candidate > kFallbackSadlTnMax) {
        candidate = kFallbackSadlTnMax;
    }
    for (std::uint32_t i = 0u; i < kFallbackSadlPoolSize; ++i) {
        const std::uint32_t next = (candidate == kFallbackSadlTnMin)
                                       ? kFallbackSadlTnMax
                                       : (candidate - 1u);
        if (!coal.native_sadl_tns.contains(candidate) && !coal.echo.isEchoSadlTn(candidate)) {
            coal.next_fallback_sadl_tn = next;
            coal.echo.recordBridgedSadlTn(candidate);
            map.emplace(decimal_id, candidate);
            return candidate;
        }
        candidate = next;
    }
    return std::nullopt;
}

std::optional<std::uint32_t> BridgeCore::resolveOrAllocSadlTn4(CoalitionState& coal,
                                                               std::string_view raw_tn,
                                                               bool& out_is_echo) {
    out_is_echo = false;
    std::optional<std::uint32_t> sadl_tn4 = parseOctal(raw_tn, 4u);
    if (sadl_tn4.has_value()) {
        if (coal.echo.isEchoSadlTn(*sadl_tn4)) {
            out_is_echo = true;
            return std::nullopt;
        }
        return sadl_tn4;
    }
    if (!isValidSadlId(raw_tn)) {
        return std::nullopt;
    }
    const std::string key(raw_tn);
    if (const auto it = coal.non_octal_sadl_tns.find(key);
        it != coal.non_octal_sadl_tns.end()) {
        return it->second;
    }
    std::uint32_t candidate = coal.next_non_octal_sadl_tn;
    if (candidate < kNonOctalSadlTnMin || candidate > kNonOctalSadlTnMax) {
        candidate = kNonOctalSadlTnMin;
    }
    for (std::uint32_t i = 0u; i < kNonOctalSadlPoolSize; ++i) {
        const std::uint32_t next = (candidate == kNonOctalSadlTnMax)
                                       ? kNonOctalSadlTnMin
                                       : (candidate + 1u);
        if (!coal.native_sadl_tns.contains(candidate) &&
            !coal.echo.isEchoSadlTn(candidate)) {
            coal.next_non_octal_sadl_tn = next;
            coal.non_octal_sadl_tns.emplace(key, candidate);
            return candidate;
        }
        candidate = next;
    }
    return std::nullopt;
}

const BridgeCore::SadlPpliEntry* BridgeCore::findA10PpliForMarker(
    const NodeState& node, std::uint32_t source_sadl_tn4,
    std::uint32_t sender_id) const noexcept {
    if (source_sadl_tn4 != 0u) {
        if (const auto it = node.sadl_pplis.find(source_sadl_tn4);
            it != node.sadl_pplis.end()) {
            return &it->second;
        }
    }
    if (sender_id != 0u) {
        for (const auto& [tn4, entry] : node.sadl_pplis) {
            (void)tn4;
            if (entry.ppli.object_id == sender_id) {
                return &entry;
            }
        }
    }
    return nullptr;
}

void BridgeCore::expireNodeState(NodeState& node, double now_sec) {
    eraseExpired(node.l16_pplis, [&](const L16PpliEntry& e) {
        return (now_sec - e.last_seen_sec) >= cfg_.track_expiry_sec;
    });
    eraseExpired(node.l16_air_tracks, [&](const L16AirTrackEntry& e) {
        return (now_sec - e.last_seen_sec) >= cfg_.track_expiry_sec;
    });
    eraseExpired(node.mini_spis, [&](const MiniSpiEntry& e) {
        return (now_sec - e.last_seen_sec) >= cfg_.mini_spi_expiry_sec;
    });
    for (auto it = node.fighter_sender_to_mini_spi_key.begin();
         it != node.fighter_sender_to_mini_spi_key.end();) {
        if (!node.mini_spis.contains(it->second)) {
            it = node.fighter_sender_to_mini_spi_key.erase(it);
        } else {
            ++it;
        }
    }
    eraseExpired(node.sadl_pplis, [&](const SadlPpliEntry& e) {
        return (now_sec - e.last_seen_sec) >= cfg_.track_expiry_sec;
    });
    eraseExpired(node.hostile_ground_markers, [&](const GroundTrackEntry& e) {
        return (now_sec - e.last_seen_sec) >= cfg_.track_expiry_sec;
    });
    eraseExpired(node.friendly_ground_groups, [&](const GroundTrackEntry& e) {
        return (now_sec - e.last_seen_sec) >= cfg_.track_expiry_sec;
    });
    eraseExpired(node.platform_specific_types, [&](const PlatformTypeEntry& e) {
        return (now_sec - e.last_seen_sec) >= cfg_.track_expiry_sec;
    });
    eraseExpired(node.awacs_donors, [&](const AwacsDonorEntry& e) {
        return (now_sec - e.last_seen_sec) > cfg_.track_expiry_sec;
    });
}

void BridgeCore::recordAwacsDonor(NodeState& node, std::uint32_t sender_id, std::uint32_t stn5,
                                  double now_sec) {
    if (sender_id == node.desc.object_id) {
        node.is_awacs = true;
    }
    auto& donor = node.awacs_donors[sender_id];
    donor.object_id = sender_id;
    if (stn5 != 0u) {
        donor.stn5 = stn5;
    }
    donor.last_seen_sec = now_sec;
}

std::uint32_t BridgeCore::selectFlow5SenderId(const NodeState& node,
                                              double now_sec) const noexcept {
    if (node.is_awacs) {
        return node.desc.object_id;
    }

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

bool BridgeCore::isLockFieldActive(const AirTrack& track) const noexcept {
    if (cfg_.lock_field_index < 0 || cfg_.lock_field_index > 10) {
        return true;
    }
    if (!track.has_j91_fields) {
        return false;
    }

    const double field_val = track.j91_fields[static_cast<std::size_t>(cfg_.lock_field_index)];
    if (!std::isfinite(field_val)) {
        return false;
    }
    if (cfg_.lock_field_mask != 0u) {
        constexpr double kMaxUint32 = static_cast<double>(std::numeric_limits<std::uint32_t>::max());
        if (field_val < 0.0 || field_val > kMaxUint32) {
            return false;
        }
        return (static_cast<std::uint32_t>(field_val) & cfg_.lock_field_mask) != 0u;
    }
    return field_val != 0.0;
}

void BridgeCore::maybeLogJ91Diagnostic(std::uint32_t sender_id, const AirTrack& track,
                                       std::string_view csv, double now_sec) {
    if (!cfg_.log_j91_diagnostics || !diag_logger_) {
        return;
    }
    if (has_last_diag_log_ && (now_sec - last_diag_log_sec_) < (kDiagLogMinIntervalSec - kCadenceEpsilonSec)) {
        return;
    }

    has_last_diag_log_ = true;
    last_diag_log_sec_ = now_sec;

    std::ostringstream oss;
    oss << "[DatalinkBridge] J91 sender=" << sender_id
        << " src_tn=" << track.sender_tn_octal
        << " trk_tn=" << track.track_tn_octal
        << " csv=" << csv
        << " fields=[";
    for (std::size_t i = 0; i < track.j91_fields.size(); ++i) {
        if (i != 0u) {
            oss << ',';
        }
        oss << track.j91_fields[i];
    }
    oss << ']';
    diag_logger_(oss.str());
}

std::optional<std::uint32_t> BridgeCore::resolveFighterSadlTn(
    CoalitionState& coal, const NodeState& node, std::uint32_t sender_id,
    std::optional<std::uint32_t> sender_stn5) {
    if (sender_stn5.has_value()) {
        return coal.echo.mapL16ToSadlTn(*sender_stn5, false);
    }
    if (const auto it = node.sender_id_to_l16_stn.find(sender_id);
        it != node.sender_id_to_l16_stn.end()) {
        return coal.echo.mapL16ToSadlTn(it->second, false);
    }
    return allocFallbackSadlTn(coal, coal.fallback_sender_sadl_tns, sender_id);
}

void BridgeCore::onLink16Message(std::uint32_t node_object_id, std::uint32_t sender_id,
                                 std::string_view csv, double now_sec) {
    auto node_it = nodes_.find(node_object_id);
    if (node_it == nodes_.end() || !std::isfinite(now_sec)) {
        return;
    }
    checkAndResetForTimeRewind(now_sec);
    NodeState& node = node_it->second;
    ++stats_.rx_l16;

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

    double lat_deg = 0.0;
    double lon_deg = 0.0;
    switch (msg.kind) {
        case DecodedLink16::Kind::Ppli:
            lat_deg = msg.ppli.lat_deg;
            lon_deg = msg.ppli.lon_deg;
            break;
        case DecodedLink16::Kind::AirTrack:
        case DecodedLink16::Kind::PlatformStatus:
        case DecodedLink16::Kind::TargetSorting:
            // Target coordinates belong to the target, NOT the sender!
            break;
        case DecodedLink16::Kind::None:
            return;
    }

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

void BridgeCore::handleLink16Ppli(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                                  const EntityInfo& sender_info, const AirPpli& ppli,
                                  double now_sec) {
    const auto stn5 = parseOctal(ppli.tn_octal, 5u);
    if (!stn5.has_value()) {
        return;
    }
    if (coal.echo.isEchoL16Stn(*stn5)) {
        ++stats_.dropped_echo;
        return;
    }
    if (sender_info.is_awacs) {
        recordAwacsDonor(node, sender_id, *stn5, now_sec);
    }

    const auto sadl_tn4 = coal.echo.mapL16ToSadlTn(*stn5, false);
    if (!sadl_tn4.has_value()) {
        return;
    }

    const std::uint32_t effective_object_id = ppli.object_id != 0u ? ppli.object_id : sender_id;
    const bool sender_is_subject = (ppli.object_id == 0u || ppli.object_id == sender_id);
    if (sender_is_subject) {
        node.sender_id_to_l16_stn[sender_id] = *stn5;
    }
    node.sender_id_to_l16_stn[effective_object_id] = *stn5;
    const std::string mapped_tn4 = formatOctal4(*sadl_tn4);
    auto rekeyMiniSpi = [&](std::uint32_t obj_id) {
        const auto key_it = node.fighter_sender_to_mini_spi_key.find(obj_id);
        if (key_it == node.fighter_sender_to_mini_spi_key.end()) {
            return;
        }
        const std::string old_key = key_it->second;
        node.fighter_sender_to_mini_spi_key.erase(key_it);
        if (old_key == mapped_tn4) {
            return;
        }
        const auto old_it = node.mini_spis.find(old_key);
        if (old_it == node.mini_spis.end()) {
            return;
        }
        MiniSpiEntry moved = std::move(old_it->second);
        moved.spi.fighter_sadl_tn_octal4 = mapped_tn4;
        node.mini_spis.erase(old_it);

        const auto existing_it = node.mini_spis.find(mapped_tn4);
        if (existing_it == node.mini_spis.end() ||
            moved.last_seen_sec >= existing_it->second.last_seen_sec) {
            node.mini_spis[mapped_tn4] = std::move(moved);
        }
    };
    rekeyMiniSpi(effective_object_id);
    if (sender_is_subject && effective_object_id != sender_id) {
        rekeyMiniSpi(sender_id);
    }

    // Suppress duplicate ownship J2.2 PPLI (node already emits its 77xx heartbeat)
    // and dual-stack AI aircraft that already transmit native SADL J2.2.
    if (effective_object_id != 0u) {
        coal.native_l16_air_objects[effective_object_id] = now_sec;
        for (auto& [nid, n] : nodes_) {
            (void)nid;
            if (n.desc.coalition != node.desc.coalition) {
                continue;
            }
            eraseExpired(n.sadl_pplis, [&](const SadlPpliEntry& e) {
                return e.ppli.object_id == effective_object_id;
            });
        }
    }

    if (effective_object_id == node.desc.object_id) {
        return;
    }
    if (effective_object_id != 0u) {
        if (const auto sadl_it = coal.native_sadl_air_objects.find(effective_object_id);
            sadl_it != coal.native_sadl_air_objects.end() &&
            (now_sec - sadl_it->second) < cfg_.track_expiry_sec) {
            return;
        }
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
    entry.ppli.tn_octal = mapped_tn4;
    entry.ppli.platform = platform;
    entry.ppli.lat_deg = ppli.lat_deg;
    entry.ppli.lon_deg = ppli.lon_deg;
    entry.ppli.alt_ft = ppli.alt_ft;
    entry.ppli.course_deg = ppli.course_deg;
    entry.ppli.speed_kt = ppli.speed_kt;
    entry.ppli.callsign = sanitizeCallsign(ppli.callsign);
    entry.ppli.object_id = effective_object_id;
    entry.last_seen_sec = now_sec;
}

void BridgeCore::handleLink16Status(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                                    const EntityInfo& sender_info, const PlatformStatus& status,
                                    double now_sec) {
    const auto stn5 = parseOctal(status.stn_octal5, 5u);
    if (!stn5.has_value()) {
        return;
    }
    if (coal.echo.isEchoL16Stn(*stn5)) {
        ++stats_.dropped_echo;
        return;
    }

    node.platform_specific_types[*stn5] = PlatformTypeEntry{status.air_specific_type, now_sec};
    const auto mapped_it = node.sender_id_to_l16_stn.find(sender_id);
    const bool sender_owns_stn =
        mapped_it != node.sender_id_to_l16_stn.end() && mapped_it->second == *stn5;
    if (sender_info.is_awacs || (status.air_specific_type == kAirSpecificE3 && sender_owns_stn)) {
        recordAwacsDonor(node, sender_id, *stn5, now_sec);
    }
    if (const auto ppli_it = node.l16_pplis.find(*stn5); ppli_it != node.l16_pplis.end()) {
        ppli_it->second.ppli.platform = mapAirSpecificTypeToSadlPlatform(status.air_specific_type);
    }
}

void BridgeCore::handleLink16TargetSorting(NodeState& node, CoalitionState& coal,
                                           std::uint32_t sender_id, const TargetSorting& sorting,
                                           double now_sec) {
    const auto sender_stn5 = parseOctal(sorting.sender_stn_octal5, 5u);
    if (!sender_stn5.has_value()) {
        return;
    }
    if (coal.echo.isEchoL16Stn(*sender_stn5)) {
        ++stats_.dropped_echo;
        return;
    }
    const std::uint32_t effective_sender_id =
        (sorting.sender_object_id != 0u) ? sorting.sender_object_id : sender_id;
    const auto fighter_tn4 =
        resolveFighterSadlTn(coal, node, effective_sender_id, sender_stn5);
    if (!fighter_tn4.has_value()) {
        return;
    }

    const std::string fighter_key = formatOctal4(*fighter_tn4);
    if (!sorting.active) {
        node.mini_spis.erase(fighter_key);
        return;
    }

    auto& spi_entry = node.mini_spis[fighter_key];
    spi_entry.spi.fighter_sadl_tn_octal4 = fighter_key;
    spi_entry.spi.lat_deg = sorting.lat_deg;
    spi_entry.spi.lon_deg = sorting.lon_deg;
    spi_entry.spi.alt_ft = sorting.alt_ft;
    spi_entry.last_seen_sec = now_sec;
    spi_entry.from_target_sorting = true;
}

void BridgeCore::handleLink16AirTrack(NodeState& node, CoalitionState& coal,
                                      std::uint32_t sender_id, const EntityInfo& sender_info,
                                      AirTrack track, std::string_view csv, double now_sec) {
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
    if (!track.is_j91_fighter_donor && !track_tn5.has_value()) {
        return;
    }
    if (track.is_j91_fighter_donor && !track_tn5.has_value() && track.object_id == 0u) {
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
        const auto target_info =
            entities_.lookupSender(track.object_id, track.lat_deg, track.lon_deg);
        if (target_info.has_value() && target_info->coalition == node.desc.coalition) {
            ++stats_.dropped_friendly_track;
            return;
        }
    }

    if (!track.is_j91_fighter_donor && sender_info.is_awacs) {
        recordAwacsDonor(node, sender_id, sender_stn5.value_or(0u), now_sec);
    }

    eraseExpired(node.l16_air_tracks, [&](const L16AirTrackEntry& e) {
        return (now_sec - e.last_seen_sec) >= cfg_.track_expiry_sec;
    });

    const bool is_j91 = track.is_j91_fighter_donor;
    const bool lock_active = is_j91 && isLockFieldActive(track);
    const double spi_lat = track.lat_deg;
    const double spi_lon = track.lon_deg;
    const double spi_alt = track.alt_ft;
    const auto fighter_tn4 = resolveFighterSadlTn(coal, node, sender_id, sender_stn5);

    const std::uint64_t track_key =
        (track.object_id != 0u)
            ? ((static_cast<std::uint64_t>(track.object_id) << 1) | 1ull)
            : (static_cast<std::uint64_t>(*track_tn5) << 1);
    const auto existing_it = node.l16_air_tracks.find(track_key);
    if (existing_it != node.l16_air_tracks.end()) {
        auto& entry = existing_it->second;
        const bool existing_fresh = (now_sec - entry.last_seen_sec) < 10.0;
        const bool keep_identity =
            existing_fresh && identityPriority(entry.track.identity) > identityPriority(track.identity);
        const bool keep_type =
            (track.air_specific_type == 0 && entry.track.air_specific_type != 0);

        std::string mapped_sender_tn4;
        if (fighter_tn4.has_value()) {
            mapped_sender_tn4 = formatOctal4(*fighter_tn4);
        } else if (const auto own_tn4 = bridgeOwnshipSadlTn(node.desc.slot);
                   own_tn4.has_value()) {
            mapped_sender_tn4 = formatOctal4(*own_tn4);
        }

        const bool sender_is_awacs = !is_j91 && sender_info.is_awacs;
        if (!mapped_sender_tn4.empty() && (!entry.from_awacs || sender_is_awacs)) {
            entry.track.sender_tn_octal = mapped_sender_tn4;
            entry.from_awacs = sender_is_awacs;
        }
        if (!keep_identity) {
            entry.track.identity = track.identity;
        }
        if (!keep_type) {
            entry.track.air_specific_type = track.air_specific_type;
            entry.track.platform = (track.platform != 0) ? track.platform : kPlatFighter;
        }
        entry.track.lat_deg = track.lat_deg;
        entry.track.lon_deg = track.lon_deg;
        entry.track.alt_ft = track.alt_ft;
        entry.track.course_deg = track.course_deg;
        entry.track.speed_kt = track.speed_kt;
        if (track.object_id != 0u) {
            entry.track.object_id = track.object_id;
        }
        if (track.has_j91_fields) {
            entry.track.has_j91_fields = true;
            entry.track.j91_fields = track.j91_fields;
        }
        entry.last_seen_sec = now_sec;
    } else if (static_cast<int>(node.l16_air_tracks.size()) >= cfg_.max_air_tracks) {
        ++stats_.dropped_air_track_cap;
    } else {
        const auto sadl_track_tn4 =
            track_tn5.has_value()
                ? coal.echo.mapL16ToSadlTn(*track_tn5, true)
                : allocFallbackSadlTn(coal, coal.fallback_track_sadl_tns, track.object_id);
        if (sadl_track_tn4.has_value()) {
            std::string mapped_sender_tn4;
            if (fighter_tn4.has_value()) {
                mapped_sender_tn4 = formatOctal4(*fighter_tn4);
            } else if (const auto own_tn4 = bridgeOwnshipSadlTn(node.desc.slot);
                       own_tn4.has_value()) {
                mapped_sender_tn4 = formatOctal4(*own_tn4);
            }

            auto& entry = node.l16_air_tracks[track_key];
            entry.track = std::move(track);
            entry.track.sender_tn_octal = mapped_sender_tn4;
            entry.track.track_tn_octal = formatOctal4(*sadl_track_tn4);
            if (entry.track.platform == 0) {
                entry.track.platform = kPlatFighter;
            }
            entry.from_awacs = !is_j91 && sender_info.is_awacs;
            entry.last_seen_sec = now_sec;
        }
    }

    if (cfg_.j91_emits_mini_spi && lock_active && fighter_tn4.has_value()) {
        const std::string fighter_key = formatOctal4(*fighter_tn4);
        const auto own_stn_it = node.sender_id_to_l16_stn.find(sender_id);
        const bool has_distinct_sender_tn =
            sender_stn5.has_value() &&
            (own_stn_it == node.sender_id_to_l16_stn.end() || own_stn_it->second != *sender_stn5);
        auto& spi_entry = node.mini_spis[fighter_key];
        const bool active_target_sorting =
            spi_entry.from_target_sorting &&
            (now_sec - spi_entry.last_seen_sec) < cfg_.mini_spi_expiry_sec;
        if (!active_target_sorting &&
            (spi_entry.spi.fighter_sadl_tn_octal4.empty() || now_sec >= spi_entry.last_seen_sec)) {
            spi_entry.spi.fighter_sadl_tn_octal4 = fighter_key;
            spi_entry.spi.lat_deg = spi_lat;
            spi_entry.spi.lon_deg = spi_lon;
            spi_entry.spi.alt_ft = spi_alt;
            spi_entry.last_seen_sec = now_sec;
            spi_entry.from_target_sorting = false;
        }
        // Only record sender->key when a direct fighter used fallback TN before its J,16 arrived.
        if (!has_distinct_sender_tn && !sender_stn5.has_value() &&
            own_stn_it == node.sender_id_to_l16_stn.end()) {
            node.fighter_sender_to_mini_spi_key[sender_id] = fighter_key;
        }
    }
}

void BridgeCore::onSadlMessage(std::uint32_t node_object_id, std::uint32_t sender_id,
                               std::string_view csv, double now_sec) {
    auto node_it = nodes_.find(node_object_id);
    if (node_it == nodes_.end() || !std::isfinite(now_sec)) {
        return;
    }
    checkAndResetForTimeRewind(now_sec);
    NodeState& node = node_it->second;
    ++stats_.rx_sadl;

    DecodedSadl msg = codec_.decodeSadl(csv, sender_id);
    if (msg.kind == DecodedSadl::Kind::None) {
        return;
    }

    double lat_deg = 0.0;
    double lon_deg = 0.0;
    std::string raw_src_tn;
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
            // SPI/target coordinates belong to the target, NOT the A-10C sender!
            break;
        case DecodedSadl::Kind::AirTrack:
            raw_src_tn = msg.air_track.sender_tn_octal;
            break;
        case DecodedSadl::Kind::None:
            return;
    }

    CoalitionState& coal = coalitionState(node.desc.coalition);
    std::uint32_t query_sender_id = sender_id;
    if (query_sender_id == 0u && !raw_src_tn.empty() &&
        (msg.kind == DecodedSadl::Kind::HostileGroundOrSpi ||
         msg.kind == DecodedSadl::Kind::AirTrack)) {
        if (const auto map_it = coal.sadl_tn_to_sender_id.find(raw_src_tn);
            map_it != coal.sadl_tn_to_sender_id.end()) {
            query_sender_id = map_it->second;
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
                !(src_tn4.has_value() && coal.echo.isEchoSadlTn(*src_tn4))) {
                coal.sadl_tn_to_sender_id[raw_src_tn] = effective_sender_id;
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
                coal.sadl_tn_to_sender_id[raw_src_tn] = effective_sender_id;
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

void BridgeCore::handleSadlAirPpli(NodeState& node, CoalitionState& coal, std::uint32_t sender_id,
                                   const EntityInfo& sender_info, const AirPpli& ppli,
                                   double now_sec) {
    bool is_echo = false;
    const auto sadl_tn4 = resolveOrAllocSadlTn4(coal, ppli.tn_octal, is_echo);
    if (is_echo) {
        ++stats_.dropped_echo;
        return;
    }
    if (!sadl_tn4.has_value()) {
        return;
    }

    const std::uint32_t effective_obj_id =
        (ppli.object_id != 0u) ? ppli.object_id : sender_id;
    if (effective_obj_id != 0u) {
        coal.native_sadl_air_objects[effective_obj_id] = now_sec;
        for (auto& [nid, n] : nodes_) {
            (void)nid;
            if (n.desc.coalition != node.desc.coalition) {
                continue;
            }
            eraseExpired(n.l16_pplis, [&](const L16PpliEntry& e) {
                return e.ppli.object_id == effective_obj_id;
            });
        }

        bool seen_l16_fresh = false;
        if (const auto l16_it = coal.native_l16_air_objects.find(effective_obj_id);
            l16_it != coal.native_l16_air_objects.end() &&
            (now_sec - l16_it->second) < cfg_.track_expiry_sec) {
            seen_l16_fresh = true;
        }
        const bool dual_stack_l16 =
            (effective_obj_id == node.desc.object_id) ||
            sender_info.has_link16 || sender_info.is_awacs || seen_l16_fresh;
        if (dual_stack_l16) {
            coal.native_sadl_tns.insert(*sadl_tn4);
            coal.echo.recordNativeSadlTn(*sadl_tn4);
            node.sadl_pplis.erase(*sadl_tn4);
            return;
        }
    }

    coal.native_sadl_tns.insert(*sadl_tn4);
    coal.echo.recordNativeSadlTn(*sadl_tn4);
    coal.echo.recordNativeSadlFlightGroup(*sadl_tn4);

    // Remap any already-bridged Link-16 PPLI whose lower 6 bits collide with this A-10C's group.
    for (auto& [nid, n] : nodes_) {
        (void)nid;
        if (n.desc.coalition != node.desc.coalition) {
            continue;
        }
        for (auto& [stn5, l16_entry] : n.l16_pplis) {
            const auto cur_tn4 = parseOctal(l16_entry.ppli.tn_octal, 4u);
            if (!cur_tn4.has_value() || !coal.echo.isNativeSadlFlightGroup(*cur_tn4)) {
                continue;
            }
            const auto new_tn4 = coal.echo.remapSadlPpliOnGroupCollision(stn5);
            if (!new_tn4.has_value() || *new_tn4 == *cur_tn4) {
                continue;
            }
            const std::string old_key = formatOctal4(*cur_tn4);
            const std::string new_key = formatOctal4(*new_tn4);
            l16_entry.ppli.tn_octal = new_key;
            if (const auto spi_it = n.mini_spis.find(old_key); spi_it != n.mini_spis.end()) {
                MiniSpiEntry moved = std::move(spi_it->second);
                moved.spi.fighter_sadl_tn_octal4 = new_key;
                n.mini_spis.erase(spi_it);
                n.mini_spis[new_key] = std::move(moved);
            }
        }
    }

    const auto l16_stn5 = coal.echo.mapSadlToL16Stn(*sadl_tn4);
    if (!l16_stn5.has_value()) {
        return;
    }

    auto& entry = node.sadl_pplis[*sadl_tn4];
    entry.ppli.tn_octal = formatOctal5(*l16_stn5);
    entry.ppli.platform = (ppli.platform != 0) ? ppli.platform : kPlatAttack;
    entry.ppli.lat_deg = ppli.lat_deg;
    entry.ppli.lon_deg = ppli.lon_deg;
    entry.ppli.alt_ft = ppli.alt_ft;
    entry.ppli.course_deg = ppli.course_deg;
    entry.ppli.speed_kt = ppli.speed_kt;
    entry.ppli.callsign = sanitizeCallsign(ppli.callsign);
    entry.ppli.object_id = effective_obj_id;
    entry.last_seen_sec = now_sec;
}

void BridgeCore::handleSadlGroundMarker(NodeState& node, CoalitionState& coal,
                                        std::uint32_t sender_id, const EntityInfo& sender_info,
                                        const GroundMarker& marker, bool is_hostile,
                                        double now_sec) {
    const auto src_tn4 = marker.source_tn_octal4.empty()
                             ? std::nullopt
                             : parseOctal(marker.source_tn_octal4, 4u);
    const auto trk_tn4 = marker.track_tn_octal4.empty()
                             ? std::nullopt
                             : parseOctal(marker.track_tn_octal4, 4u);
    if ((src_tn4.has_value() && coal.echo.isEchoSadlTn(*src_tn4)) ||
        (trk_tn4.has_value() && coal.echo.isEchoSadlTn(*trk_tn4))) {
        ++stats_.dropped_echo;
        return;
    }

    if (src_tn4.has_value()) {
        coal.native_sadl_tns.insert(*src_tn4);
        coal.echo.recordNativeSadlTn(*src_tn4);
    }

    if (is_hostile) {
        bool src_echo = false;
        const auto mapped_src_tn4 = marker.source_tn_octal4.empty()
                                        ? std::nullopt
                                        : resolveOrAllocSadlTn4(coal, marker.source_tn_octal4, src_echo);
        if (src_echo) {
            ++stats_.dropped_echo;
            return;
        }
        const std::uint64_t src_part =
            static_cast<std::uint64_t>(mapped_src_tn4.value_or(src_tn4.value_or(sender_id)));
        const std::uint64_t trk_part = static_cast<std::uint64_t>(trk_tn4.value_or(0u));
        const std::uint64_t stable_key = kHostileStableKeyBit | (src_part << 16) | trk_part;

        if (marker.spi_cleared) {
            if (const SadlPpliEntry* a10_ppli =
                    findA10PpliForMarker(node, mapped_src_tn4.value_or(0u), sender_id)) {
                TargetSorting clear_ts{};
                clear_ts.active = false;
                clear_ts.environment = 3;
                clear_ts.identity = kIdentHostile;
                clear_ts.sender_stn_octal5 = a10_ppli->ppli.tn_octal;
                clear_ts.sender_object_id = a10_ppli->ppli.object_id;
                if (node.pending_target_sorting_clears.size() >= kMaxPendingSortingClears) {
                    node.pending_target_sorting_clears.erase(
                        node.pending_target_sorting_clears.begin());
                }
                node.pending_target_sorting_clears.push_back(std::move(clear_ts));
            }
            node.hostile_ground_markers.erase(stable_key);
            return;
        }

        const auto track_tn5 = coal.echo.allocGroundL16TrackTn(stable_key);
        if (!track_tn5.has_value()) {
            return;
        }

        auto& entry = node.hostile_ground_markers[stable_key];
        entry.track_tn5 = *track_tn5;
        entry.lead_sender_id = sender_id;
        entry.source_sadl_tn = marker.source_tn_octal4;
        entry.source_sadl_tn4 = mapped_src_tn4.value_or(0u);
        entry.is_spi = marker.is_spi;
        entry.track.track_tn_octal = formatOctal5(*track_tn5);
        entry.track.identity = kIdentHostile;
        entry.track.platform = marker.platform;
        entry.track.air_specific_type = 0;
        entry.track.lat_deg = marker.lat_deg;
        entry.track.lon_deg = marker.lon_deg;
        entry.track.alt_ft = marker.alt_ft;
        entry.track.course_deg = 0.0;
        entry.track.speed_kt = 0.0;
        // Synthetic target marker: never attach the friendly A-10C's own ObjectID.
        entry.track.object_id = 0u;
        entry.last_seen_sec = now_sec;
        return;
    }

    eraseExpired(node.friendly_ground_groups, [&](const GroundTrackEntry& e) {
        return (now_sec - e.last_seen_sec) >= cfg_.track_expiry_sec;
    });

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

    const std::uint64_t stable_key = group_key & ~kHostileStableKeyBit;
    const auto track_tn5 = coal.echo.allocGroundL16TrackTn(stable_key);
    if (!track_tn5.has_value()) {
        return;
    }

    GroundTrackEntry entry;
    entry.track_tn5 = *track_tn5;
    entry.lead_sender_id = sender_id;
    entry.track.track_tn_octal = formatOctal5(*track_tn5);
    entry.track.identity = kIdentFriend;
    entry.track.platform = marker.platform;
    entry.track.air_specific_type = 0;
    entry.track.lat_deg = marker.lat_deg;
    entry.track.lon_deg = marker.lon_deg;
    entry.track.alt_ft = marker.alt_ft;
    entry.track.course_deg = 0.0;
    entry.track.speed_kt = 0.0;
    entry.track.object_id = sender_id;
    entry.last_seen_sec = now_sec;
    node.friendly_ground_groups.emplace(group_key, std::move(entry));
}

void BridgeCore::step(double now_sec) {
    if (!std::isfinite(now_sec)) {
        return;
    }
    checkAndResetForTimeRewind(now_sec);
    has_last_step_ = true;
    last_step_sec_ = now_sec;

    for (auto& [id, node] : nodes_) {
        (void)id;
        stepNode(node, now_sec);
    }
}

void BridgeCore::stepNode(NodeState& node, double now_sec) {
    const auto self_info = entities_.lookupSender(node.desc.object_id, 0.0, 0.0);
    if (!node.is_awacs && self_info.has_value() &&
        self_info->coalition == node.desc.coalition && self_info->is_awacs) {
        node.is_awacs = true;
    }

    expireNodeState(node, now_sec);
    CoalitionState& coal = coalitionState(node.desc.coalition);

    const double cap = static_cast<double>(cfg_.max_tx_burst_per_tick);
    if (!node.last_token_refill_sec.has_value()) {
        node.last_token_refill_sec = now_sec;
        node.tokens = cap;
    } else {
        const double dt = std::max(0.0, now_sec - *node.last_token_refill_sec);
        node.tokens = std::min(cap, node.tokens + dt * static_cast<double>(cfg_.max_tx_msgs_per_sec));
        node.last_token_refill_sec = now_sec;
    }
    int budget = std::min(static_cast<int>(std::floor(node.tokens + kTokenEpsilon)),
                          cfg_.max_tx_burst_per_tick);

    const std::uint32_t flow5_sender_id = selectFlow5SenderId(node, now_sec);
    constexpr double kNeverSent = -std::numeric_limits<double>::infinity();

    bool own_sadl_native_fresh = false;
    if (const auto it = coal.native_sadl_air_objects.find(node.desc.object_id);
        it != coal.native_sadl_air_objects.end() &&
        (now_sec - it->second) < cfg_.track_expiry_sec) {
        own_sadl_native_fresh = true;
    }
    const bool suppress_sadl_heartbeat =
        own_sadl_native_fresh ||
        (self_info.has_value() && self_info->coalition == node.desc.coalition &&
         !self_info->is_player && self_info->is_awacs && self_info->has_link16);
    const bool emit_l16_donor_heartbeat =
        !node.is_awacs && self_info.has_value() &&
        self_info->coalition == node.desc.coalition &&
        !self_info->is_awacs && !self_info->has_link16 &&
        flow5_sender_id == node.desc.object_id;

    std::vector<TxCandidate> candidates;
    if (!suppress_sadl_heartbeat &&
        isDue(node.last_heartbeat_tx_sec, now_sec, cfg_.heartbeat_cadence_sec)) {
        candidates.push_back(TxCandidate{TxPriority::Heartbeat, CandidateKind::Heartbeat,
                                         node.last_heartbeat_tx_sec.value_or(kNeverSent),
                                         node.desc.object_id, {}, TxChannel::Sadl,
                                         node.desc.object_id});
    }
    if (emit_l16_donor_heartbeat &&
        isDue(node.last_l16_heartbeat_tx_sec, now_sec, cfg_.heartbeat_cadence_sec)) {
        candidates.push_back(TxCandidate{TxPriority::Heartbeat, CandidateKind::L16DonorHeartbeat,
                                         node.last_l16_heartbeat_tx_sec.value_or(kNeverSent),
                                         node.desc.object_id, {}, TxChannel::Link16,
                                         node.desc.object_id});
    }
    if (emit_l16_donor_heartbeat &&
        isDue(node.last_l16_donor_status_tx_sec, now_sec, cfg_.status_cadence_sec)) {
        candidates.push_back(TxCandidate{TxPriority::Heartbeat, CandidateKind::L16DonorStatus,
                                         node.last_l16_donor_status_tx_sec.value_or(kNeverSent),
                                         node.desc.object_id, {}, TxChannel::Link16,
                                         node.desc.object_id});
    }
    for (const auto& [stn5, entry] : node.l16_pplis) {
        if (entry.hold_for_dual_stack_check &&
            (now_sec - entry.first_seen_sec) < (kDualStackHoldSec - kCadenceEpsilonSec)) {
            continue;
        }
        if (isDue(entry.last_tx_sec, now_sec, cfg_.ppli_cadence_sec)) {
            candidates.push_back(TxCandidate{TxPriority::Ppli, CandidateKind::Flow1SadlPpli,
                                             entry.last_tx_sec.value_or(kNeverSent), stn5, {},
                                             TxChannel::Sadl, node.desc.object_id});
        }
    }
    for (const auto& [sadl_tn4, entry] : node.sadl_pplis) {
        if (isDue(entry.last_ppli_tx_sec, now_sec, cfg_.ppli_cadence_sec)) {
            candidates.push_back(TxCandidate{TxPriority::Ppli, CandidateKind::Flow4L16Ppli,
                                             entry.last_ppli_tx_sec.value_or(kNeverSent), sadl_tn4,
                                             {}, TxChannel::Link16, node.desc.object_id});
        }
        if (isDue(entry.last_status_tx_sec, now_sec, cfg_.status_cadence_sec)) {
            candidates.push_back(TxCandidate{TxPriority::Ppli, CandidateKind::Flow4L16Status,
                                             entry.last_status_tx_sec.value_or(kNeverSent), sadl_tn4,
                                             {}, TxChannel::Link16, node.desc.object_id});
        }
        if (emit_l16_donor_heartbeat &&
            isDue(entry.last_surv_tx_sec, now_sec, cfg_.ppli_cadence_sec)) {
            candidates.push_back(TxCandidate{TxPriority::Ppli, CandidateKind::Flow4L16SurvTrack,
                                             entry.last_surv_tx_sec.value_or(kNeverSent), sadl_tn4,
                                             {}, TxChannel::Link16, node.desc.object_id});
        }
    }
    for (const auto& [fighter_tn4, entry] : node.mini_spis) {
        if (isDue(entry.last_tx_sec, now_sec, cfg_.mini_spi_cadence_sec)) {
            candidates.push_back(TxCandidate{TxPriority::MiniSpiAndHostileGround,
                                             CandidateKind::Flow3MiniSpi,
                                             entry.last_tx_sec.value_or(kNeverSent), 0u,
                                             fighter_tn4, TxChannel::Sadl, node.desc.object_id});
        }
    }
    for (std::size_t i = 0u; i < node.pending_target_sorting_clears.size(); ++i) {
        const auto& clear_ts = node.pending_target_sorting_clears[i];
        const std::uint32_t clear_sender_id =
            (clear_ts.sender_object_id != 0u) ? clear_ts.sender_object_id : flow5_sender_id;
        candidates.push_back(TxCandidate{TxPriority::MiniSpiAndHostileGround,
                                         CandidateKind::Flow5aTargetSortingClear,
                                         kNeverSent, static_cast<std::uint64_t>(i),
                                         {}, TxChannel::Link16, clear_sender_id});
    }
    for (const auto& [stable_key, entry] : node.hostile_ground_markers) {
        if (isDue(entry.last_tx_sec, now_sec, cfg_.hostile_ground_cadence_sec)) {
            candidates.push_back(TxCandidate{TxPriority::MiniSpiAndHostileGround,
                                             CandidateKind::Flow5aHostileGround,
                                             entry.last_tx_sec.value_or(kNeverSent), stable_key,
                                             {}, TxChannel::Link16, flow5_sender_id});
        }
        if (entry.is_spi) {
            const SadlPpliEntry* a10_ppli =
                findA10PpliForMarker(node, entry.source_sadl_tn4, entry.lead_sender_id);
            if (a10_ppli != nullptr &&
                isDue(entry.last_sorting_tx_sec, now_sec, cfg_.hostile_ground_cadence_sec)) {
                const std::uint32_t ts_sender_id =
                    (a10_ppli->ppli.object_id != 0u) ? a10_ppli->ppli.object_id : flow5_sender_id;
                candidates.push_back(TxCandidate{TxPriority::MiniSpiAndHostileGround,
                                                 CandidateKind::Flow5aTargetSorting,
                                                 entry.last_sorting_tx_sec.value_or(kNeverSent),
                                                 stable_key, {}, TxChannel::Link16, ts_sender_id});
            }
        }
    }
    for (const auto& [track_key, entry] : node.l16_air_tracks) {
        if (isDue(entry.last_tx_sec, now_sec, cfg_.air_contact_cadence_sec)) {
            candidates.push_back(TxCandidate{TxPriority::AirContact, CandidateKind::Flow2SadlAirTrack,
                                             entry.last_tx_sec.value_or(kNeverSent), track_key,
                                             {}, TxChannel::Sadl, node.desc.object_id});
        }
    }
    for (const auto& [group_key, entry] : node.friendly_ground_groups) {
        if (isDue(entry.last_tx_sec, now_sec, cfg_.friendly_ground_cadence_sec)) {
            candidates.push_back(TxCandidate{TxPriority::FriendlyGround,
                                             CandidateKind::Flow5bFriendlyGround,
                                             entry.last_tx_sec.value_or(kNeverSent), group_key,
                                             {}, TxChannel::Link16, flow5_sender_id});
        }
    }

    std::sort(candidates.begin(), candidates.end(), [](const TxCandidate& a, const TxCandidate& b) {
        const int pa = static_cast<int>(a.priority);
        const int pb = static_cast<int>(b.priority);
        if (pa != pb) {
            return pa < pb;
        }
        if (a.sort_last_tx_sec != b.sort_last_tx_sec) {
            return a.sort_last_tx_sec < b.sort_last_tx_sec;
        }
        if (a.kind != b.kind) {
            return static_cast<int>(a.kind) < static_cast<int>(b.kind);
        }
        if (a.key != b.key) {
            return a.key < b.key;
        }
        return a.str_key < b.str_key;
    });

    const auto own_sadl_tn = bridgeOwnshipSadlTn(node.desc.slot);
    const auto own_l16_stn = bridgeOwnshipL16Stn(node.desc.slot);
    std::vector<std::size_t> sent_clear_indices;
    for (const auto& cand : candidates) {
        if (budget <= 0) {
            ++stats_.dropped_tx_budget;
            continue;
        }

        std::string csv;
        switch (cand.kind) {
            case CandidateKind::Heartbeat: {
                if (!own_sadl_tn.has_value()) {
                    continue;
                }
                const std::string own_tn4 = formatOctal4(*own_sadl_tn);
                if (node.desc.is_air) {
                    AirPpli ppli;
                    ppli.tn_octal = own_tn4;
                    ppli.platform = kPlatFighter;
                    ppli.lat_deg = node.desc.lat_deg;
                    ppli.lon_deg = node.desc.lon_deg;
                    ppli.alt_ft = node.desc.alt_ft;
                    ppli.course_deg = node.desc.course_deg;
                    ppli.speed_kt = node.desc.speed_kt;
                    ppli.callsign = sanitizeCallsign(node.desc.callsign);
                    ppli.object_id = node.desc.object_id;
                    csv = codec_.encodeSadlAirPpli(ppli);
                } else {
                    GroundMarker marker;
                    marker.source_tn_octal4 = own_tn4;
                    marker.track_tn_octal4 = own_tn4;
                    marker.is_hostile_target = false;
                    marker.platform = kPlatUnknown;
                    marker.lat_deg = node.desc.lat_deg;
                    marker.lon_deg = node.desc.lon_deg;
                    marker.alt_ft = node.desc.alt_ft;
                    marker.course_deg = node.desc.course_deg;
                    marker.speed_kt = node.desc.speed_kt;
                    csv = codec_.encodeSadlGroundPpli(marker);
                }
                if (!csv.empty()) {
                    node.last_heartbeat_tx_sec = now_sec;
                }
                break;
            }
            case CandidateKind::L16DonorHeartbeat: {
                if (!own_l16_stn.has_value()) {
                    continue;
                }
                AirPpli ppli;
                ppli.tn_octal = formatOctal5(*own_l16_stn);
                ppli.platform = kPlatFighter;
                ppli.lat_deg = node.desc.lat_deg;
                ppli.lon_deg = node.desc.lon_deg;
                ppli.alt_ft = node.desc.alt_ft;
                ppli.course_deg = node.desc.course_deg;
                ppli.speed_kt = node.desc.speed_kt;
                ppli.callsign = sanitizeCallsign(node.desc.callsign);
                ppli.object_id = node.desc.object_id;
                ppli.is_c2 = true;
                csv = codec_.encodeL16AirPpli(ppli);
                if (!csv.empty()) {
                    node.last_l16_heartbeat_tx_sec = now_sec;
                }
                break;
            }
            case CandidateKind::L16DonorStatus: {
                if (!own_l16_stn.has_value()) {
                    continue;
                }
                PlatformStatus status{formatOctal5(*own_l16_stn), kDefaultA10FuelPercent,
                                      kAirSpecificE3};
                csv = codec_.encodeL16PlatformStatus(status);
                if (!csv.empty()) {
                    node.last_l16_donor_status_tx_sec = now_sec;
                }
                break;
            }
            case CandidateKind::Flow1SadlPpli: {
                auto& entry = node.l16_pplis.at(static_cast<std::uint32_t>(cand.key));
                csv = codec_.encodeSadlAirPpli(entry.ppli);
                if (!csv.empty()) {
                    entry.last_tx_sec = now_sec;
                }
                break;
            }
            case CandidateKind::Flow4L16Ppli: {
                auto& entry = node.sadl_pplis.at(static_cast<std::uint32_t>(cand.key));
                csv = codec_.encodeL16AirPpli(entry.ppli);
                if (!csv.empty()) {
                    entry.last_ppli_tx_sec = now_sec;
                }
                break;
            }
            case CandidateKind::Flow4L16Status: {
                auto& entry = node.sadl_pplis.at(static_cast<std::uint32_t>(cand.key));
                PlatformStatus status{entry.ppli.tn_octal, kDefaultA10FuelPercent, kAirSpecificA10};
                csv = codec_.encodeL16PlatformStatus(status);
                if (!csv.empty()) {
                    entry.last_status_tx_sec = now_sec;
                }
                break;
            }
            case CandidateKind::Flow4L16SurvTrack: {
                auto& entry = node.sadl_pplis.at(static_cast<std::uint32_t>(cand.key));
                const auto stn5 = parseOctal(entry.ppli.tn_octal, 5u);
                if (!stn5.has_value()) {
                    continue;
                }
                AirTrack trk{};
                trk.track_tn_octal = entry.ppli.tn_octal;
                trk.identity = kIdentFriend;
                trk.platform = entry.ppli.platform;
                trk.air_specific_type = kAirSpecificA10;
                trk.lat_deg = entry.ppli.lat_deg;
                trk.lon_deg = entry.ppli.lon_deg;
                trk.alt_ft = entry.ppli.alt_ft;
                trk.course_deg = entry.ppli.course_deg;
                trk.speed_kt = entry.ppli.speed_kt;
                trk.object_id = entry.ppli.object_id;
                csv = codec_.encodeL16AirTrack(trk, *stn5, kAirSpecificA10);
                if (!csv.empty()) {
                    entry.last_surv_tx_sec = now_sec;
                }
                break;
            }
            case CandidateKind::Flow3MiniSpi: {
                auto& entry = node.mini_spis.at(cand.str_key);
                csv = codec_.encodeSadlMiniSpi(entry.spi);
                if (!csv.empty()) {
                    entry.last_tx_sec = now_sec;
                }
                break;
            }
            case CandidateKind::Flow5aTargetSortingClear: {
                const auto idx = static_cast<std::size_t>(cand.key);
                if (idx >= node.pending_target_sorting_clears.size()) {
                    continue;
                }
                csv = codec_.encodeL16TargetSorting(node.pending_target_sorting_clears[idx]);
                if (!csv.empty()) {
                    sent_clear_indices.push_back(idx);
                }
                break;
            }
            case CandidateKind::Flow5aHostileGround: {
                auto& entry = node.hostile_ground_markers.at(cand.key);
                csv = codec_.encodeL16AirTrack(entry.track, entry.track_tn5, 0);
                if (!csv.empty()) {
                    entry.last_tx_sec = now_sec;
                }
                break;
            }
            case CandidateKind::Flow5aTargetSorting: {
                auto& entry = node.hostile_ground_markers.at(cand.key);
                const SadlPpliEntry* a10_ppli =
                    findA10PpliForMarker(node, entry.source_sadl_tn4, entry.lead_sender_id);
                if (a10_ppli == nullptr) {
                    continue;
                }
                TargetSorting ts{};
                ts.active = true;
                ts.environment = 3;
                ts.lat_deg = entry.track.lat_deg;
                ts.lon_deg = entry.track.lon_deg;
                ts.alt_ft = entry.track.alt_ft;
                ts.course_deg = 0.0;
                ts.speed_kt = 0.0;
                ts.identity = kIdentHostile;
                ts.specific_type = 0;
                // Leave target_tn_octal5 empty so formatTadilJ54 emits -1 (matching Hornet TXDSG).
                ts.sender_stn_octal5 = a10_ppli->ppli.tn_octal;
                ts.sender_object_id = a10_ppli->ppli.object_id;
                ts.target_object_id = 0u;
                csv = codec_.encodeL16TargetSorting(ts);
                if (!csv.empty()) {
                    entry.last_sorting_tx_sec = now_sec;
                }
                break;
            }
            case CandidateKind::Flow2SadlAirTrack: {
                auto& entry = node.l16_air_tracks.at(cand.key);
                csv = codec_.encodeSadlAirTrack(entry.track);
                if (!csv.empty()) {
                    entry.last_tx_sec = now_sec;
                }
                break;
            }
            case CandidateKind::Flow5bFriendlyGround: {
                auto& entry = node.friendly_ground_groups.at(cand.key);
                csv = codec_.encodeL16AirTrack(entry.track, entry.track_tn5, 0);
                if (!csv.empty()) {
                    entry.last_tx_sec = now_sec;
                }
                break;
            }
        }

        if (csv.empty()) {
            continue;
        }

        TxEnvelope env;
        env.priority = cand.priority;
        env.channel = cand.channel;
        env.sender_id = cand.sender_id;
        env.csv = std::move(csv);

        sink_.send(node.desc.object_id, env);
        node.tokens = std::max(0.0, node.tokens - 1.0);
        --budget;
        if (env.channel == TxChannel::Sadl) {
            ++stats_.tx_sadl;
        } else {
            ++stats_.tx_l16;
        }
    }

    if (!sent_clear_indices.empty()) {
        std::sort(sent_clear_indices.begin(), sent_clear_indices.end(),
                  std::greater<std::size_t>());
        for (std::size_t idx : sent_clear_indices) {
            if (idx < node.pending_target_sorting_clears.size()) {
                node.pending_target_sorting_clears.erase(
                    node.pending_target_sorting_clears.begin() +
                    static_cast<std::ptrdiff_t>(idx));
            }
        }
    }
}

const BridgeStats& BridgeCore::stats() const noexcept {
    return stats_;
}

}  // namespace dcs_bridge
