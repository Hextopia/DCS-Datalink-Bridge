#pragma once

#include "bridge_types.hpp"
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
namespace dcs_bridge {
namespace octal_detail {
inline constexpr std::uint32_t kPreservedSadlTnMin = 00001u, kPreservedSadlTnMax = 03777u;
inline constexpr std::uint32_t kOverflowSadlTnMin = 04001u, kOverflowSadlTnMax = 06777u;
inline constexpr std::uint32_t kNonOctalSadlTnMin = 03001u, kNonOctalSadlTnMax = 03777u;
inline constexpr std::uint32_t kSadlToL16StnOffset = 040000u, kSadlToL16MaxExclusive = 07700u;
inline constexpr std::uint32_t kGroundL16TrackTnMin = 070001u, kGroundL16TrackTnMax = 076776u;
inline constexpr std::uint64_t kFallbackKeyTag = 1ull << 63;
inline std::string formatOctalFixed(std::uint32_t val, std::size_t digits) {
    std::string out(digits, '0');
    for (std::size_t i = digits; i > 0u; --i) {
        out[i - 1u] = static_cast<char>('0' + (val & 07u));
        val >>= 3;
    }
    return out;
}
inline std::uint64_t makeL16MapKey(std::uint32_t l16_id, bool is_air_track) noexcept {
    return (static_cast<std::uint64_t>(l16_id) << 1) | (is_air_track ? 1ull : 0ull);
}
template <typename Pred>
inline std::optional<std::uint32_t> allocFromPool(std::uint32_t& cursor, std::uint32_t min_tn,
                                                  std::uint32_t max_tn, Pred&& accept) {
    const std::uint32_t pool_size = max_tn - min_tn + 1u;
    std::uint32_t cand = (cursor < min_tn || cursor > max_tn) ? min_tn : cursor;
    for (std::uint32_t i = 0u; i < pool_size; ++i) {
        const std::uint32_t next = (cand == max_tn) ? min_tn : (cand + 1u);
        if (accept(cand)) { cursor = next; return cand; }
        cand = next;
    }
    return std::nullopt;
}
template <typename Map, typename OnErase>
inline std::size_t reclaimMapLeases(Map& map, double now_sec, double ttl_sec, OnErase&& on_erase) {
    std::size_t reclaimed = 0u;
    for (auto it = map.begin(); it != map.end();) {
        if ((now_sec - it->second.last_seen_sec) >= ttl_sec) {
            on_erase(it->second.tn);
            it = map.erase(it);
            ++reclaimed;
        } else { ++it; }
    }
    return reclaimed;
}
}  // namespace octal_detail
inline std::optional<std::uint32_t> parseOctal(std::string_view text, std::size_t digits) noexcept {
    if (digits == 0u || text.size() != digits) return std::nullopt;
    constexpr std::uint32_t kMaxBeforeShift = std::numeric_limits<std::uint32_t>::max() >> 3;
    std::uint32_t value = 0u;
    for (char ch : text) {
        if (ch < '0' || ch > '7' || value > kMaxBeforeShift) return std::nullopt;
        value = (value << 3) | static_cast<std::uint32_t>(ch - '0');
    }
    return (value != 0u) ? std::optional<std::uint32_t>(value) : std::nullopt;
}
inline std::string formatOctal4(std::uint32_t val) { return octal_detail::formatOctalFixed(val, 4u); }
inline std::string formatOctal5(std::uint32_t val) { return octal_detail::formatOctalFixed(val, 5u); }
inline std::uint32_t octal15ToL16Tn19(std::uint32_t octal15) noexcept {
    return (((octal15 >> 12) & 07u) << 14) | (((octal15 >> 9) & 07u) << 9) | (octal15 & 0777u);
}
inline std::optional<std::uint32_t> l16Tn19ToOctal15(std::uint64_t tn19) noexcept {
    if (tn19 == 0ull || tn19 > 0x7FFFFull) return std::nullopt;
    const auto v = static_cast<std::uint32_t>(tn19);
    const std::uint32_t d0 = (v >> 14) & 0x1Fu, d1 = (v >> 9) & 0x1Fu, low9 = v & 0x1FFu;
    if (d0 <= 7u && d1 <= 7u) {
        const std::uint32_t val = (d0 << 12) | (d1 << 9) | low9;
        return val != 0u ? std::optional<std::uint32_t>(val) : std::nullopt;
    }
    return ((1u + (((d0 * 7u) ^ d1) % 3u)) << 12) | (((d1 + d0) & 07u) << 9) | low9;
}
inline bool isValidSadlId(std::string_view text) noexcept {
    if (text.empty() || text.size() > 8u) return false;
    bool any_nonzero = false;
    for (char ch : text) {
        const bool ok = (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= 'a' && ch <= 'z') || ch == '_' || ch == '-';
        if (!ok) return false;
        any_nonzero = any_nonzero || (ch != '0');
    }
    return any_nonzero;
}
inline std::optional<std::uint32_t> bridgeOwnshipSadlTn(std::size_t slot) noexcept {
    if (slot >= kMaxBridgeSlots) return std::nullopt;
    return kBridgeOwnshipSadlTnMin + static_cast<std::uint32_t>(slot);
}
inline std::optional<std::uint32_t> bridgeOwnshipL16Stn(std::size_t slot) noexcept {
    if (slot >= kMaxBridgeSlots) return std::nullopt;
    return kBridgeOwnshipL16StnMin + static_cast<std::uint32_t>(slot);
}
class CoalitionEchoRegistry {
public:
    void recordNativeSadlTn(std::uint32_t tn4) noexcept {
        if (tn4 != 0u && tn4 < 4096u) native_sadl_tns_.set(tn4);
    }
    void recordNativeSadlFlightGroup(std::uint32_t tn4) noexcept {
        if ((tn4 & 077u) != 0u) native_sadl_flight_groups_ |= (1ull << (tn4 & 077u));
    }
    bool claimNativeSadlTn(std::uint32_t tn4) {
        if (tn4 == 0u || tn4 >= 4096u || isOwnshipSadlTn(tn4)) return false;
        native_sadl_tns_.set(tn4);
        const bool was_bridged = bridged_sadl_tns_.test(tn4);
        bridged_sadl_tns_.reset(tn4);
        const bool erased =
            std::erase_if(l16_to_sadl_, [tn4](const auto& kv) { return kv.second.tn == tn4; }) > 0u;
        return was_bridged || erased;
    }
    std::size_t reclaimStaleLeases(double now_sec, double lease_ttl_sec) {
        if (lease_ttl_sec <= 0.0) return 0u;
        std::size_t reclaimed =
            octal_detail::reclaimMapLeases(l16_to_sadl_, now_sec, lease_ttl_sec, [](std::uint32_t) {});
        std::bitset<4096> still_mapped{};
        for (const auto& [k, lease] : l16_to_sadl_) if (lease.tn < 4096u) still_mapped.set(lease.tn);
        for (std::uint32_t tn = 0u; tn < 4096u; ++tn) {
            if (!still_mapped.test(tn) && !isOwnshipSadlTn(tn)) bridged_sadl_tns_.reset(tn);
        }
        reclaimed += octal_detail::reclaimMapLeases(
            ground_l16_tns_, now_sec, lease_ttl_sec, [&](std::uint32_t tn) {
                if (isEchoL16TrackTn(tn)) {
                    bridged_l16_track_tns_.reset(tn - octal_detail::kGroundL16TrackTnMin);
                }
            });
        return reclaimed + octal_detail::reclaimMapLeases(
            non_octal_sadl_tns_, now_sec, lease_ttl_sec, [&](std::uint32_t tn) {
                if (tn < 4096u) native_sadl_tns_.reset(tn);
            });
    }
    bool isNativeSadlFlightGroup(std::uint32_t tn4) const noexcept {
        return (native_sadl_flight_groups_ & (1ull << (tn4 & 077u))) != 0ull;
    }
    bool isEchoSadlTn(std::uint32_t tn4) const noexcept {
        return isOwnshipSadlTn(tn4) || (tn4 < 4096u && bridged_sadl_tns_.test(tn4));
    }
    bool isEchoL16Stn(std::uint32_t stn5) const noexcept {
        constexpr std::uint32_t kOff = octal_detail::kSadlToL16StnOffset;
        return isOwnshipL16Stn(stn5) ||
               (stn5 >= kOff && stn5 < kOff + 4096u && bridged_l16_stns_.test(stn5 - kOff));
    }
    bool isEchoL16TrackTn(std::uint32_t tn5) const noexcept {
        return tn5 >= octal_detail::kGroundL16TrackTnMin && tn5 <= octal_detail::kGroundL16TrackTnMax;
    }

    std::optional<std::uint32_t> mapL16ToSadlTn(std::uint32_t l16_id, bool is_air_track = false,
                                                double now_sec = 0.0,
                                                bool allow_sadl_group_join = false) {
        return lookupOrLease(l16_to_sadl_, octal_detail::makeL16MapKey(l16_id, is_air_track),
                             now_sec, [&]() -> std::optional<std::uint32_t> {
            const std::uint32_t lo4 = l16_id & 07777u;
            const bool grp_ok = is_air_track || ((lo4 & 077u) != 0u &&
                (allow_sadl_group_join || !isNativeSadlFlightGroup(lo4)));
            const bool can_preserve = lo4 >= octal_detail::kPreservedSadlTnMin &&
                lo4 <= octal_detail::kPreservedSadlTnMax && grp_ok &&
                !native_sadl_tns_.test(lo4) && !bridged_sadl_tns_.test(lo4);
            const auto tn = can_preserve ? std::optional<std::uint32_t>(lo4)
                                         : allocOverflowSadlTn(is_air_track, allow_sadl_group_join);
            if (tn.has_value()) bridged_sadl_tns_.set(*tn);
            return tn;
        });
    }
    std::optional<std::uint32_t> remapSadlPpliOnGroupCollision(std::uint32_t l16_id,
                                                               double now_sec = 0.0) {
        const std::uint64_t key = octal_detail::makeL16MapKey(l16_id, false);
        if (const auto it = l16_to_sadl_.find(key); it != l16_to_sadl_.end()) {
            if (!isNativeSadlFlightGroup(it->second.tn)) {
                it->second.last_seen_sec = now_sec;
                return it->second.tn;
            }
            // Leave old TN in bridged_sadl_tns_ until lease expiry so late echoes are still dropped.
            l16_to_sadl_.erase(it);
        }
        return mapL16ToSadlTn(l16_id, false, now_sec);
    }
    std::optional<std::uint32_t> mapSadlToL16Stn(std::uint32_t sadl_tn4) noexcept {
        if (sadl_tn4 == 0u || sadl_tn4 >= octal_detail::kSadlToL16MaxExclusive) return std::nullopt;
        bridged_l16_stns_.set(sadl_tn4);
        return octal_detail::kSadlToL16StnOffset + sadl_tn4;
    }
    std::optional<std::uint32_t> allocGroundL16TrackTn(std::uint64_t stable_key,
                                                       double now_sec = 0.0) {
        return lookupOrLease(ground_l16_tns_, stable_key, now_sec, [&]() {
            const auto tn = octal_detail::allocFromPool(
                next_ground_l16_tn_, octal_detail::kGroundL16TrackTnMin,
                octal_detail::kGroundL16TrackTnMax, [&](std::uint32_t c) {
                    return !bridged_l16_track_tns_.test(c - octal_detail::kGroundL16TrackTnMin);
                });
            if (tn.has_value()) bridged_l16_track_tns_.set(*tn - octal_detail::kGroundL16TrackTnMin);
            return tn;
        });
    }
    std::optional<std::uint32_t> allocFallbackSadlTn(std::uint64_t key, bool is_air_track,
                                                     double now_sec = 0.0) {
        const std::uint64_t tagged = octal_detail::kFallbackKeyTag |
            ((key & 0x3FFFFFFFFFFFFFFFull) << 1) | (is_air_track ? 1ull : 0ull);
        return lookupOrLease(l16_to_sadl_, tagged, now_sec, [&]() {
            const auto tn = allocOverflowSadlTn(is_air_track, false);
            if (tn.has_value()) bridged_sadl_tns_.set(*tn);
            return tn;
        });
    }
    std::optional<std::uint32_t> resolveOrAllocNativeSadlTn(std::string_view raw_tn,
                                                            double now_sec = 0.0) {
        const std::uint64_t key = packSadlId(raw_tn);
        if (key == 0ull) return std::nullopt;
        return lookupOrLease(non_octal_sadl_tns_, key, now_sec, [&]() {
            const auto tn = octal_detail::allocFromPool(
                next_non_octal_sadl_tn_, octal_detail::kNonOctalSadlTnMin,
                octal_detail::kNonOctalSadlTnMax, [&](std::uint32_t c) {
                    return !native_sadl_tns_.test(c) && !bridged_sadl_tns_.test(c);
                });
            if (tn.has_value()) native_sadl_tns_.set(*tn);
            return tn;
        });
    }
private:
    struct TnLease { std::uint32_t tn = 0u; double last_seen_sec = 0.0; };
    template <typename Map, typename AllocFn>
    static std::optional<std::uint32_t> lookupOrLease(Map& map, std::uint64_t key,
                                                      double now_sec, AllocFn&& alloc) {
        if (const auto it = map.find(key); it != map.end()) {
            it->second.last_seen_sec = now_sec;
            return it->second.tn;
        }
        const auto tn = alloc();
        if (tn.has_value()) map.emplace(key, TnLease{*tn, now_sec});
        return tn;
    }
    std::optional<std::uint32_t> allocOverflowSadlTn(bool is_air_track,
                                                     bool allow_sadl_group_join) noexcept {
        auto tryPass = [&](bool prefer_donor) {
            return octal_detail::allocFromPool(
                next_overflow_sadl_tn_, octal_detail::kOverflowSadlTnMin,
                octal_detail::kOverflowSadlTnMax, [&](std::uint32_t c) {
                    const std::uint32_t grp = c & 077u;
                    const bool grp_ok = is_air_track ||
                        (grp != 0u && (allow_sadl_group_join || !isNativeSadlFlightGroup(c)) &&
                         (!prefer_donor || (grp >= 041u && grp <= 076u)));
                    return grp_ok && !native_sadl_tns_.test(c) && !bridged_sadl_tns_.test(c);
                });
        };
        if (is_air_track) return tryPass(false);
        const auto tn = tryPass(true);
        return tn.has_value() ? tn : tryPass(false);
    }
    std::uint64_t native_sadl_flight_groups_ = 0ull;
    std::bitset<4096> native_sadl_tns_{}, bridged_sadl_tns_{};
    std::bitset<4096> bridged_l16_stns_{}, bridged_l16_track_tns_{};
    std::unordered_map<std::uint64_t, TnLease> l16_to_sadl_, ground_l16_tns_, non_octal_sadl_tns_;
    std::uint32_t next_overflow_sadl_tn_ = octal_detail::kOverflowSadlTnMin;
    std::uint32_t next_ground_l16_tn_ = octal_detail::kGroundL16TrackTnMin;
    std::uint32_t next_non_octal_sadl_tn_ = octal_detail::kNonOctalSadlTnMin;
};
}  // namespace dcs_bridge
