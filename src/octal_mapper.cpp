#include "octal_mapper.hpp"

#include "bridge_types.hpp"

#include <limits>

namespace dcs_bridge {
namespace {

constexpr std::uint32_t kPreservedSadlTnMin = 00001u;
constexpr std::uint32_t kPreservedSadlTnMax = 03777u;
constexpr std::uint32_t kOverflowSadlTnMin = 04001u;
constexpr std::uint32_t kOverflowSadlTnMax = 06777u;
constexpr std::uint32_t kNonOctalSadlTnMin = 03001u;
constexpr std::uint32_t kNonOctalSadlTnMax = 03777u;
constexpr std::uint32_t kSadlToL16StnOffset = 040000u;
constexpr std::uint32_t kSadlToL16MaxExclusive = 07700u;
constexpr std::uint32_t kGroundL16TrackTnMin = 070001u;
constexpr std::uint32_t kGroundL16TrackTnMax = 076776u;
constexpr std::uint64_t kFallbackKeyTag = 1ull << 63;

template <typename Pred>
std::optional<std::uint32_t> allocFromPool(std::uint32_t& cursor, std::uint32_t min_tn,
                                           std::uint32_t max_tn, Pred&& accept) {
    const std::uint32_t pool_size = max_tn - min_tn + 1u;
    std::uint32_t candidate = (cursor < min_tn || cursor > max_tn) ? min_tn : cursor;
    for (std::uint32_t i = 0u; i < pool_size; ++i) {
        const std::uint32_t next = (candidate == max_tn) ? min_tn : (candidate + 1u);
        if (accept(candidate)) {
            cursor = next;
            return candidate;
        }
        candidate = next;
    }
    return std::nullopt;
}

std::string formatOctalFixed(std::uint32_t val, std::size_t digits) {
    std::string out(digits, '0');
    for (std::size_t i = digits; i > 0; --i) {
        out[i - 1] = static_cast<char>('0' + (val & 07u));
        val >>= 3;
    }
    return out;
}

std::uint64_t makeL16MapKey(std::uint32_t l16_id, bool is_air_track) noexcept {
    return (static_cast<std::uint64_t>(l16_id) << 1) | (is_air_track ? 1ull : 0ull);
}

template <typename Map, typename OnErase>
std::size_t reclaimMapLeases(Map& map, double now_sec, double ttl_sec, OnErase&& on_erase) {
    std::size_t reclaimed = 0u;
    for (auto it = map.begin(); it != map.end();) {
        if ((now_sec - it->second.last_seen_sec) >= ttl_sec) {
            on_erase(it->second.tn);
            it = map.erase(it);
            ++reclaimed;
        } else {
            ++it;
        }
    }
    return reclaimed;
}

template <typename Map, typename Key, typename Set, typename Pred>
std::optional<std::uint32_t> allocLeasedTn(Map& map, const Key& key, Set& used_set,
                                           std::uint32_t& cursor,
                                           std::uint32_t min_tn, std::uint32_t max_tn,
                                           double now_sec, Pred&& accept) {
    if (const auto it = map.find(key); it != map.end()) {
        it->second.last_seen_sec = now_sec;
        return it->second.tn;
    }
    const auto tn = allocFromPool(cursor, min_tn, max_tn, std::forward<Pred>(accept));
    if (!tn.has_value()) {
        return std::nullopt;
    }
    used_set.insert(*tn);
    map.emplace(key, typename Map::mapped_type{*tn, now_sec});
    return tn;
}

bool isOwnshipSadlTn(std::uint32_t tn4) noexcept {
    return tn4 >= kBridgeOwnshipSadlTnMin && tn4 <= kBridgeOwnshipSadlTnMax;
}

}  // namespace

std::optional<std::uint32_t> parseOctal(std::string_view text, std::size_t expected_digits) noexcept {
    if (expected_digits == 0 || text.size() != expected_digits) {
        return std::nullopt;
    }
    constexpr std::uint32_t kMaxBeforeShift = std::numeric_limits<std::uint32_t>::max() >> 3;
    std::uint32_t value = 0u;
    for (char ch : text) {
        if (ch < '0' || ch > '7' || value > kMaxBeforeShift) {
            return std::nullopt;
        }
        value = (value << 3) | static_cast<std::uint32_t>(ch - '0');
    }
    return (value != 0u) ? std::optional<std::uint32_t>(value) : std::nullopt;
}

std::string formatOctal4(std::uint32_t val) {
    return formatOctalFixed(val, 4u);
}

std::string formatOctal5(std::uint32_t val) {
    return formatOctalFixed(val, 5u);
}

std::uint32_t octal15ToL16Tn19(std::uint32_t octal15) noexcept {
    const std::uint32_t d0 = (octal15 >> 12) & 07u;
    const std::uint32_t d1 = (octal15 >> 9) & 07u;
    return (d0 << 14) | (d1 << 9) | (octal15 & 0777u);
}

std::optional<std::uint32_t> l16Tn19ToOctal15(std::uint64_t tn19) noexcept {
    if (tn19 == 0ull || tn19 > 0x7FFFFull) {
        return std::nullopt;
    }
    const auto val19 = static_cast<std::uint32_t>(tn19);
    const std::uint32_t d0 = (val19 >> 14) & 0x1Fu;
    const std::uint32_t d1 = (val19 >> 9) & 0x1Fu;
    const std::uint32_t low9 = val19 & 0x1FFu;
    if (d0 <= 7u && d1 <= 7u) {
        const std::uint32_t val = (d0 << 12) | (d1 << 9) | low9;
        return val != 0u ? std::optional<std::uint32_t>(val) : std::nullopt;
    }
    const std::uint32_t folded_d0 = 1u + (((d0 * 7u) ^ d1) % 3u);
    const std::uint32_t folded_d1 = (d1 + d0) & 07u;
    return (folded_d0 << 12) | (folded_d1 << 9) | low9;
}

bool isValidSadlId(std::string_view text) noexcept {
    if (text.empty() || text.size() > 8u) {
        return false;
    }
    bool any_nonzero = false;
    for (char ch : text) {
        const bool ok = (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= 'a' && ch <= 'z') || ch == '_' || ch == '-';
        if (!ok) {
            return false;
        }
        any_nonzero = any_nonzero || (ch != '0');
    }
    return any_nonzero;
}

std::optional<std::uint32_t> bridgeOwnshipSadlTn(std::size_t slot) noexcept {
    return (slot < kMaxBridgeSlots)
               ? std::optional<std::uint32_t>(kBridgeOwnshipSadlTnMin + static_cast<std::uint32_t>(slot))
               : std::nullopt;
}

std::optional<std::uint32_t> bridgeOwnshipL16Stn(std::size_t slot) noexcept {
    return (slot < kMaxBridgeSlots)
               ? std::optional<std::uint32_t>(kBridgeOwnshipL16StnMin + static_cast<std::uint32_t>(slot))
               : std::nullopt;
}

void CoalitionEchoRegistry::clear() noexcept {
    native_sadl_tns_.clear();
    native_sadl_flight_groups_.clear();
    bridged_sadl_tns_.clear();
    bridged_l16_stns_.clear();
    bridged_l16_track_tns_.clear();
    l16_to_sadl_.clear();
    ground_l16_tns_.clear();
    non_octal_sadl_tns_.clear();
    next_overflow_sadl_tn_ = kOverflowSadlTnMin;
    next_ground_l16_tn_ = kGroundL16TrackTnMin;
    next_non_octal_sadl_tn_ = kNonOctalSadlTnMin;
}

bool CoalitionEchoRegistry::claimNativeSadlTn(std::uint32_t tn4) {
    if (tn4 == 0u || isOwnshipSadlTn(tn4)) {
        return false;
    }
    native_sadl_tns_.insert(tn4);
    const bool erased_set = (bridged_sadl_tns_.erase(tn4) > 0u);
    const bool erased_map =
        (std::erase_if(l16_to_sadl_, [tn4](const auto& kv) { return kv.second.tn == tn4; }) > 0u);
    return erased_set || erased_map;
}

std::size_t CoalitionEchoRegistry::reclaimStaleLeases(double now_sec, double lease_ttl_sec) {
    if (lease_ttl_sec <= 0.0) {
        return 0u;
    }
    std::size_t reclaimed = reclaimMapLeases(
        l16_to_sadl_, now_sec, lease_ttl_sec, [](std::uint32_t) {});
    std::unordered_set<std::uint32_t> still_mapped_sadl;
    still_mapped_sadl.reserve(l16_to_sadl_.size());
    for (const auto& [k, lease] : l16_to_sadl_) {
        (void)k;
        still_mapped_sadl.insert(lease.tn);
    }
    std::erase_if(bridged_sadl_tns_, [&](std::uint32_t tn) {
        return !still_mapped_sadl.contains(tn) && !isOwnshipSadlTn(tn);
    });
    reclaimed += reclaimMapLeases(ground_l16_tns_, now_sec, lease_ttl_sec,
                                  [&](std::uint32_t tn) { bridged_l16_track_tns_.erase(tn); });
    reclaimed += reclaimMapLeases(non_octal_sadl_tns_, now_sec, lease_ttl_sec,
                                  [&](std::uint32_t tn) { native_sadl_tns_.erase(tn); });
    return reclaimed;
}

void CoalitionEchoRegistry::recordNativeSadlTn(std::uint32_t tn4) {
    if (tn4 != 0u) {
        native_sadl_tns_.insert(tn4);
    }
}

bool CoalitionEchoRegistry::isNativeSadlTn(std::uint32_t tn4) const noexcept {
    return native_sadl_tns_.contains(tn4);
}

void CoalitionEchoRegistry::recordNativeSadlFlightGroup(std::uint32_t tn4) {
    if ((tn4 & 077u) != 0u) {
        native_sadl_flight_groups_.insert(tn4 & 077u);
    }
}

bool CoalitionEchoRegistry::isNativeSadlFlightGroup(std::uint32_t tn4) const noexcept {
    return native_sadl_flight_groups_.contains(tn4 & 077u);
}

void CoalitionEchoRegistry::recordBridgedSadlTn(std::uint32_t tn4) {
    if (tn4 != 0u) {
        bridged_sadl_tns_.insert(tn4);
    }
}

void CoalitionEchoRegistry::recordBridgedL16Stn(std::uint32_t stn5) {
    if (stn5 != 0u) {
        bridged_l16_stns_.insert(stn5);
    }
}

void CoalitionEchoRegistry::recordBridgedL16TrackTn(std::uint32_t tn5) {
    if (tn5 != 0u) {
        bridged_l16_track_tns_.insert(tn5);
    }
}

bool CoalitionEchoRegistry::isEchoSadlTn(std::uint32_t tn4) const noexcept {
    return isOwnshipSadlTn(tn4) || bridged_sadl_tns_.contains(tn4);
}

bool CoalitionEchoRegistry::isEchoL16Stn(std::uint32_t stn5) const noexcept {
    return (stn5 >= kBridgeOwnshipL16StnMin && stn5 <= kBridgeOwnshipL16StnMax) ||
           bridged_l16_stns_.contains(stn5);
}

bool CoalitionEchoRegistry::isEchoL16TrackTn(std::uint32_t tn5) const noexcept {
    return (tn5 >= kGroundL16TrackTnMin && tn5 <= kGroundL16TrackTnMax) ||
           bridged_l16_track_tns_.contains(tn5);
}

std::optional<std::uint32_t> CoalitionEchoRegistry::mapL16ToSadlTn(
    std::uint32_t l16_id, bool is_air_track, double now_sec, bool allow_sadl_group_join) {
    const std::uint64_t cache_key = makeL16MapKey(l16_id, is_air_track);
    if (const auto it = l16_to_sadl_.find(cache_key); it != l16_to_sadl_.end()) {
        it->second.last_seen_sec = now_sec;
        return it->second.tn;
    }

    auto assign = [&](std::uint32_t tn) {
        bridged_sadl_tns_.insert(tn);
        l16_to_sadl_.emplace(cache_key, TnLease{tn, now_sec});
        return tn;
    };

    const std::uint32_t lower4 = l16_id & 07777u;
    const bool group_ok_for_preserved =
        is_air_track ||
        ((lower4 & 077u) != 0u &&
         (allow_sadl_group_join || !isNativeSadlFlightGroup(lower4)));
    if (lower4 >= kPreservedSadlTnMin && lower4 <= kPreservedSadlTnMax &&
        group_ok_for_preserved &&
        !native_sadl_tns_.contains(lower4) &&
        !bridged_sadl_tns_.contains(lower4)) {
        return assign(lower4);
    }

    auto tryAllocOverflow = [&](bool prefer_donor_group) -> std::optional<std::uint32_t> {
        return allocFromPool(next_overflow_sadl_tn_, kOverflowSadlTnMin, kOverflowSadlTnMax,
                             [&](std::uint32_t candidate) {
                                 const std::uint32_t grp = candidate & 077u;
                                 const bool grp_ok =
                                     is_air_track ||
                                     (grp != 0u &&
                                      (allow_sadl_group_join || !isNativeSadlFlightGroup(candidate)) &&
                                      (!prefer_donor_group || (grp >= 041u && grp <= 076u)));
                                 return grp_ok &&
                                        !native_sadl_tns_.contains(candidate) &&
                                        !bridged_sadl_tns_.contains(candidate);
                             });
    };

    if (is_air_track) {
        const auto tn = tryAllocOverflow(false);
        return tn.has_value() ? std::optional<std::uint32_t>(assign(*tn)) : std::nullopt;
    }
    auto tn = tryAllocOverflow(true);
    if (!tn.has_value()) tn = tryAllocOverflow(false);
    return tn.has_value() ? std::optional<std::uint32_t>(assign(*tn)) : std::nullopt;
}

std::optional<std::uint32_t> CoalitionEchoRegistry::remapSadlPpliOnGroupCollision(
    std::uint32_t l16_id, double now_sec) {
    const std::uint64_t cache_key = makeL16MapKey(l16_id, false);
    if (const auto it = l16_to_sadl_.find(cache_key); it != l16_to_sadl_.end()) {
        if (!isNativeSadlFlightGroup(it->second.tn)) {
            it->second.last_seen_sec = now_sec;
            return it->second.tn;
        }
        // Leave old TN in bridged_sadl_tns_ until lease expiry so late echoes are still dropped.
        l16_to_sadl_.erase(it);
    }
    return mapL16ToSadlTn(l16_id, false, now_sec);
}

std::optional<std::uint32_t> CoalitionEchoRegistry::mapSadlToL16Stn(std::uint32_t sadl_tn4) {
    if (sadl_tn4 == 0u || sadl_tn4 >= kSadlToL16MaxExclusive) {
        return std::nullopt;
    }
    const std::uint32_t stn5 = kSadlToL16StnOffset + sadl_tn4;
    bridged_l16_stns_.insert(stn5);
    return stn5;
}

std::optional<std::uint32_t> CoalitionEchoRegistry::allocGroundL16TrackTn(
    std::uint64_t stable_key, double now_sec) {
    return allocLeasedTn(
        ground_l16_tns_, stable_key, bridged_l16_track_tns_,
        next_ground_l16_tn_, kGroundL16TrackTnMin, kGroundL16TrackTnMax, now_sec,
        [&](std::uint32_t c) { return !bridged_l16_track_tns_.contains(c); });
}

std::optional<std::uint32_t> CoalitionEchoRegistry::allocFallbackSadlTn(
    std::uint64_t key, bool is_air_track, double now_sec) {
    const std::uint64_t tagged_key = kFallbackKeyTag | ((key & 0x3FFFFFFFFFFFFFFFull) << 1) |
                                     (is_air_track ? 1ull : 0ull);
    return allocLeasedTn(
        l16_to_sadl_, tagged_key, bridged_sadl_tns_,
        next_overflow_sadl_tn_, kOverflowSadlTnMin, kOverflowSadlTnMax, now_sec,
        [&](std::uint32_t c) {
            return !native_sadl_tns_.contains(c) && !bridged_sadl_tns_.contains(c);
        });
}

std::optional<std::uint32_t> CoalitionEchoRegistry::resolveOrAllocNativeSadlTn(
    std::string_view raw_tn, std::uint32_t sender_id, double now_sec) {
    if (const auto oct = parseOctal(raw_tn, 4u); oct.has_value()) {
        return oct;
    }
    std::string key;
    if (!raw_tn.empty()) {
        key.assign(raw_tn);
    } else if (sender_id != 0u) {
        key = "ID:" + std::to_string(sender_id);
    } else {
        return std::nullopt;
    }
    return allocLeasedTn(
        non_octal_sadl_tns_, key, native_sadl_tns_,
        next_non_octal_sadl_tn_, kNonOctalSadlTnMin, kNonOctalSadlTnMax, now_sec,
        [&](std::uint32_t c) {
            return !native_sadl_tns_.contains(c) && !bridged_sadl_tns_.contains(c);
        });
}

}  // namespace dcs_bridge
