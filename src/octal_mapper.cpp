#include "octal_mapper.hpp"

#include <limits>

namespace dcs_bridge {
namespace {

constexpr std::size_t kMaxBridgeSlots = 31u;
constexpr std::uint32_t kBridgeOwnshipSadlTnMin = 07741u;
constexpr std::uint32_t kBridgeOwnshipSadlTnMax = 07777u;
constexpr std::uint32_t kBridgeOwnshipL16StnMin = 077701u;
constexpr std::uint32_t kBridgeOwnshipL16StnMax = 077737u;

constexpr std::uint32_t kPreservedSadlTnMin = 00001u;
constexpr std::uint32_t kPreservedSadlTnMax = 03777u;
constexpr std::uint32_t kOverflowSadlTnMin = 04001u;
constexpr std::uint32_t kOverflowSadlTnMax = 06777u;
constexpr std::uint32_t kOverflowSadlPoolSize = kOverflowSadlTnMax - kOverflowSadlTnMin + 1u;

constexpr std::uint32_t kSadlToL16StnOffset = 040000u;
constexpr std::uint32_t kSadlToL16MaxExclusive = 07700u;

constexpr std::uint32_t kGroundL16TrackTnMin = 070001u;
constexpr std::uint32_t kGroundL16TrackTnMax = 076776u;
constexpr std::uint32_t kGroundL16TrackPoolSize = kGroundL16TrackTnMax - kGroundL16TrackTnMin + 1u;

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

}  // namespace

std::optional<std::uint32_t> parseOctal(std::string_view text, std::size_t expected_digits) noexcept {
    if (expected_digits == 0 || text.size() != expected_digits) {
        return std::nullopt;
    }

    constexpr std::uint32_t kMaxBeforeShift = std::numeric_limits<std::uint32_t>::max() >> 3;
    std::uint32_t value = 0u;
    for (char ch : text) {
        if (ch < '0' || ch > '7') {
            return std::nullopt;
        }
        if (value > kMaxBeforeShift) {
            return std::nullopt;
        }
        value = (value << 3) | static_cast<std::uint32_t>(ch - '0');
    }

    if (value == 0u) {
        return std::nullopt;
    }
    return value;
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
    const std::uint32_t low9 = octal15 & 0777u;
    return (d0 << 14) | (d1 << 9) | low9;
}

std::optional<std::uint32_t> l16Tn19ToOctal15(std::uint64_t tn19) noexcept {
    if (tn19 == 0ull || tn19 > 0x7FFFFull) {
        return std::nullopt;
    }
    const std::uint32_t val19 = static_cast<std::uint32_t>(tn19);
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
        const bool is_digit = (ch >= '0' && ch <= '9');
        const bool is_upper = (ch >= 'A' && ch <= 'Z');
        const bool is_lower = (ch >= 'a' && ch <= 'z');
        const bool is_sep = (ch == '_' || ch == '-');
        if (!is_digit && !is_upper && !is_lower && !is_sep) {
            return false;
        }
        if (ch != '0') {
            any_nonzero = true;
        }
    }
    return any_nonzero;
}

std::optional<std::uint32_t> bridgeOwnshipSadlTn(std::size_t slot) noexcept {
    if (slot >= kMaxBridgeSlots) {
        return std::nullopt;
    }
    return kBridgeOwnshipSadlTnMin + static_cast<std::uint32_t>(slot);
}

std::optional<std::uint32_t> bridgeOwnshipL16Stn(std::size_t slot) noexcept {
    if (slot >= kMaxBridgeSlots) {
        return std::nullopt;
    }
    return kBridgeOwnshipL16StnMin + static_cast<std::uint32_t>(slot);
}

void CoalitionEchoRegistry::clear() noexcept {
    native_sadl_tns_.clear();
    native_sadl_flight_groups_.clear();
    bridged_sadl_tns_.clear();
    bridged_l16_stns_.clear();
    bridged_l16_track_tns_.clear();
    l16_to_sadl_.clear();
    ground_l16_tns_.clear();
    next_overflow_sadl_tn_ = kOverflowSadlTnMin;
    next_ground_l16_tn_ = kGroundL16TrackTnMin;
}

void CoalitionEchoRegistry::recordNativeSadlTn(std::uint32_t tn4) {
    if (tn4 != 0u) {
        native_sadl_tns_.insert(tn4);
    }
}

void CoalitionEchoRegistry::recordNativeSadlFlightGroup(std::uint32_t tn4) {
    const std::uint32_t grp = tn4 & 077u;
    if (grp != 0u) {
        native_sadl_flight_groups_.insert(grp);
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
    if (tn4 >= kBridgeOwnshipSadlTnMin && tn4 <= kBridgeOwnshipSadlTnMax) {
        return true;
    }
    return bridged_sadl_tns_.contains(tn4);
}

bool CoalitionEchoRegistry::isEchoL16Stn(std::uint32_t stn5) const noexcept {
    if (stn5 >= kBridgeOwnshipL16StnMin && stn5 <= kBridgeOwnshipL16StnMax) {
        return true;
    }
    return bridged_l16_stns_.contains(stn5);
}

bool CoalitionEchoRegistry::isEchoL16TrackTn(std::uint32_t tn5) const noexcept {
    if (tn5 >= kGroundL16TrackTnMin && tn5 <= kGroundL16TrackTnMax) {
        return true;
    }
    return bridged_l16_track_tns_.contains(tn5);
}

std::optional<std::uint32_t> CoalitionEchoRegistry::mapL16ToSadlTn(
    std::uint32_t l16_id,
    bool is_air_track) {
    const std::uint64_t cache_key = makeL16MapKey(l16_id, is_air_track);
    if (const auto it = l16_to_sadl_.find(cache_key); it != l16_to_sadl_.end()) {
        return it->second;
    }

    const std::uint32_t lower4 = l16_id & 07777u;
    const bool group_ok_for_preserved =
        is_air_track || ((lower4 & 077u) != 0u && !isNativeSadlFlightGroup(lower4));
    if (lower4 >= kPreservedSadlTnMin && lower4 <= kPreservedSadlTnMax &&
        group_ok_for_preserved &&
        !native_sadl_tns_.contains(lower4) &&
        !bridged_sadl_tns_.contains(lower4)) {
        bridged_sadl_tns_.insert(lower4);
        l16_to_sadl_.emplace(cache_key, lower4);
        return lower4;
    }

    auto tryAllocOverflow = [&](bool prefer_donor_group) -> std::optional<std::uint32_t> {
        std::uint32_t candidate = next_overflow_sadl_tn_;
        if (candidate < kOverflowSadlTnMin || candidate > kOverflowSadlTnMax) {
            candidate = kOverflowSadlTnMin;
        }
        for (std::uint32_t i = 0; i < kOverflowSadlPoolSize; ++i) {
            const std::uint32_t next = (candidate == kOverflowSadlTnMax)
                                           ? kOverflowSadlTnMin
                                           : (candidate + 1u);
            const std::uint32_t grp = candidate & 077u;
            const bool grp_ok =
                is_air_track ||
                (grp != 0u && !isNativeSadlFlightGroup(candidate) &&
                 (!prefer_donor_group || (grp >= 041u && grp <= 076u)));
            if (grp_ok &&
                !native_sadl_tns_.contains(candidate) &&
                !bridged_sadl_tns_.contains(candidate)) {
                next_overflow_sadl_tn_ = next;
                bridged_sadl_tns_.insert(candidate);
                l16_to_sadl_.emplace(cache_key, candidate);
                return candidate;
            }
            candidate = next;
        }
        return std::nullopt;
    };

    if (is_air_track) {
        return tryAllocOverflow(false);
    }
    if (const auto donor_tn = tryAllocOverflow(true); donor_tn.has_value()) {
        return donor_tn;
    }
    return tryAllocOverflow(false);
}

std::optional<std::uint32_t> CoalitionEchoRegistry::remapSadlPpliOnGroupCollision(
    std::uint32_t l16_id) {
    const std::uint64_t cache_key = makeL16MapKey(l16_id, false);
    if (const auto it = l16_to_sadl_.find(cache_key); it != l16_to_sadl_.end()) {
        if (!isNativeSadlFlightGroup(it->second)) {
            return it->second;
        }
        // Leave old TN in bridged_sadl_tns_ so late echoes on the old TN are still dropped.
        l16_to_sadl_.erase(it);
    }
    return mapL16ToSadlTn(l16_id, false);
}

std::optional<std::uint32_t> CoalitionEchoRegistry::mapSadlToL16Stn(std::uint32_t sadl_tn4) {
    if (sadl_tn4 == 0u || sadl_tn4 >= kSadlToL16MaxExclusive) {
        return std::nullopt;
    }
    const std::uint32_t stn5 = kSadlToL16StnOffset + sadl_tn4;
    bridged_l16_stns_.insert(stn5);
    return stn5;
}

std::optional<std::uint32_t> CoalitionEchoRegistry::allocGroundL16TrackTn(std::uint64_t stable_key) {
    if (const auto it = ground_l16_tns_.find(stable_key); it != ground_l16_tns_.end()) {
        return it->second;
    }

    std::uint32_t candidate = next_ground_l16_tn_;
    if (candidate < kGroundL16TrackTnMin || candidate > kGroundL16TrackTnMax) {
        candidate = kGroundL16TrackTnMin;
    }
    for (std::uint32_t i = 0; i < kGroundL16TrackPoolSize; ++i) {
        const std::uint32_t next = (candidate == kGroundL16TrackTnMax)
                                       ? kGroundL16TrackTnMin
                                       : (candidate + 1u);
        if (!bridged_l16_track_tns_.contains(candidate)) {
            next_ground_l16_tn_ = next;
            bridged_l16_track_tns_.insert(candidate);
            ground_l16_tns_.emplace(stable_key, candidate);
            return candidate;
        }
        candidate = next;
    }

    return std::nullopt;
}

}  // namespace dcs_bridge
