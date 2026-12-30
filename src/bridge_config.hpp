#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace dcs_bridge {

enum class MpMailFallbackMode { Auto, ForceOn, ForceOff };

#define DCS_CFG_DOUBLE_FIELDS(X) \
    X(step_interval_sec, 0.25, 0.01, 5.0) X(track_expiry_sec, 30.0, 0.1, 600.0) \
    X(mini_spi_expiry_sec, 6.0, 0.1, 120.0) X(heartbeat_cadence_sec, 5.0, 0.1, 120.0) \
    X(ppli_cadence_sec, 1.5, 0.1, 120.0) X(air_contact_cadence_sec, 1.5, 0.1, 120.0) \
    X(mini_spi_cadence_sec, 1.0, 0.1, 120.0) X(status_cadence_sec, 15.0, 0.1, 120.0) \
    X(hostile_ground_cadence_sec, 2.0, 0.1, 120.0) X(friendly_ground_cadence_sec, 5.0, 0.1, 120.0) \
    X(max_air_track_range_nm, 160.0, 0.0, 2000.0)

#define DCS_CFG_INT_FIELDS(X) \
    X(max_friendly_ground_groups, 16, 1, 128) X(max_air_tracks, 24, 1, 256) \
    X(max_tx_msgs_per_sec, 48, 1, 500) X(max_tx_burst_per_tick, 16, 1, 100) \
    X(max_active_bacn_nodes_per_coalition, 4, 1, 31) \
    X(coalition_max_tx_msgs_per_sec, 64, 1, 500) X(coalition_max_tx_burst_per_tick, 20, 1, 100) \
    X(prune_feature5b_player_threshold, 12, 0, 1000) \
    X(degrade_tier1_player_threshold, 16, 0, 1000) \
    X(degrade_tier2_player_threshold, 32, 0, 1000) \
    X(step_budget_warn_us, 750, 50, 50000) X(step_budget_crit_us, 1500, 100, 100000)

#define DCS_CFG_BOOL_FIELDS(X) \
    X(allow_human_relay, false) X(allow_unsafe_mp_fallback, false) \
    X(mp_mail_los_check, false) X(log_j91_diagnostics, false) \
    X(enable_test_hooks, false) X(j91_emits_mini_spi, false) \
    X(bridge_friendly_ground_to_l16, false) X(enable_bridge, true) \
    X(enable_feature1_l16_ppli_to_sadl, true) X(enable_feature2_l16_tracks_to_sadl, true) \
    X(enable_feature3_l16_target_sorting_to_sadl, true) X(enable_feature4_sadl_ppli_to_l16, true) \
    X(enable_feature5a_sadl_spi_to_l16, true) X(enable_feature5a_hostile_ground_to_l16, true) \
    X(a10_spi_emit_j23_fallback, false) X(prevent_sadl_group_join, true) \
    X(a10_spi_resolve_target_object, true) X(dedup_mp_mail_across_nodes, true) \
    X(adaptive_load_shedding, true)

struct BridgeConfig {
    std::string tag_token = "BACN";
    MpMailFallbackMode mp_mail_fallback = MpMailFallbackMode::Auto;
    int lock_field_index = -1;
    std::uint32_t lock_field_mask = 0u;
    int a10_spi_l16_sorting_env = 5;
#define DCS_CFG_DECL_DBL(name, def, lo, hi) double name = def;
#define DCS_CFG_DECL_INT(name, def, lo, hi) int name = def;
#define DCS_CFG_DECL_BOOL(name, def) bool name = def;
    DCS_CFG_DOUBLE_FIELDS(DCS_CFG_DECL_DBL)
    DCS_CFG_INT_FIELDS(DCS_CFG_DECL_INT)
    DCS_CFG_BOOL_FIELDS(DCS_CFG_DECL_BOOL)
#undef DCS_CFG_DECL_DBL
#undef DCS_CFG_DECL_INT
#undef DCS_CFG_DECL_BOOL
};

template <typename T>
struct ConfigFieldDesc {
    const char* name;
    T BridgeConfig::*member;
    T min_val, max_val;
};
struct BoolConfigFieldDesc { const char* name; bool BridgeConfig::*member; };

inline constexpr std::array<ConfigFieldDesc<double>, 11> kDoubleConfigFields = {{
#define DCS_CFG_DESC_DBL(name, def, lo, hi) {#name, &BridgeConfig::name, lo, hi},
    DCS_CFG_DOUBLE_FIELDS(DCS_CFG_DESC_DBL)
#undef DCS_CFG_DESC_DBL
}};
inline constexpr std::array<ConfigFieldDesc<int>, 12> kIntConfigFields = {{
#define DCS_CFG_DESC_INT(name, def, lo, hi) {#name, &BridgeConfig::name, lo, hi},
    DCS_CFG_INT_FIELDS(DCS_CFG_DESC_INT)
#undef DCS_CFG_DESC_INT
}};
inline constexpr std::array<BoolConfigFieldDesc, 19> kBoolConfigFields = {{
#define DCS_CFG_DESC_BOOL(name, def) {#name, &BridgeConfig::name},
    DCS_CFG_BOOL_FIELDS(DCS_CFG_DESC_BOOL)
#undef DCS_CFG_DESC_BOOL
}};

inline constexpr std::array<std::pair<const char*, const char*>, 7> kLegacyConfigAliases = {{
    {"enable_flow1_l16_ppli_to_sadl", "enable_feature1_l16_ppli_to_sadl"},
    {"enable_flow2_l16_tracks_to_sadl", "enable_feature2_l16_tracks_to_sadl"},
    {"enable_flow3_l16_target_sorting_to_sadl", "enable_feature3_l16_target_sorting_to_sadl"},
    {"enable_flow4_sadl_ppli_to_l16", "enable_feature4_sadl_ppli_to_l16"},
    {"enable_flow5a_sadl_spi_to_l16", "enable_feature5a_sadl_spi_to_l16"},
    {"enable_flow5a_hostile_ground_to_l16", "enable_feature5a_hostile_ground_to_l16"},
    {"prune_flow5b_player_threshold", "prune_feature5b_player_threshold"},
}};
inline constexpr char asciiToUpper(char ch) noexcept {
    const auto uc = static_cast<unsigned char>(ch);
    return (uc >= 'a' && uc <= 'z') ? static_cast<char>(uc - ('a' - 'A')) : ch;
}
template <typename T>
inline void clampConfigField(T& value, T min_value, T max_value) noexcept {
    if constexpr (std::is_floating_point_v<T>) if (!std::isfinite(value)) { value = min_value; return; }
    value = std::clamp(value, min_value, max_value);
}
inline constexpr std::string_view resolveConfigKeyAlias(std::string_view key) noexcept {
    for (const auto& [old_key, new_key] : kLegacyConfigAliases) if (key == old_key) return new_key;
    return key;
}

inline bool isKnownConfigKey(std::string_view key) noexcept {
    key = resolveConfigKeyAlias(key);
    if (key == "tag_token" || key == "mp_mail_fallback" || key == "lock_field_index" ||
        key == "lock_field_mask" || key == "a10_spi_l16_sorting_env") {
        return true;
    }
    for (const auto& f : kDoubleConfigFields) if (key == f.name) return true;
    for (const auto& f : kIntConfigFields) if (key == f.name) return true;
    for (const auto& f : kBoolConfigFields) if (key == f.name) return true;
    return false;
}

inline void normalizeConfig(BridgeConfig& cfg) noexcept {
    if (cfg.tag_token.empty()) cfg.tag_token.assign("BACN");
    else for (char& ch : cfg.tag_token) ch = asciiToUpper(ch);
    for (const auto& f : kDoubleConfigFields) clampConfigField(cfg.*(f.member), f.min_val, f.max_val);
    for (const auto& f : kIntConfigFields) clampConfigField(cfg.*(f.member), f.min_val, f.max_val);
    if (cfg.step_budget_crit_us < cfg.step_budget_warn_us) {
        cfg.step_budget_crit_us = cfg.step_budget_warn_us;
    }
    if (cfg.degrade_tier2_player_threshold > 0 && cfg.degrade_tier1_player_threshold > 0 &&
        cfg.degrade_tier2_player_threshold < cfg.degrade_tier1_player_threshold) {
        cfg.degrade_tier2_player_threshold = cfg.degrade_tier1_player_threshold;
    }
    if (cfg.lock_field_index < -1 || cfg.lock_field_index > 10) cfg.lock_field_index = -1;
    if (cfg.a10_spi_l16_sorting_env != 1 && cfg.a10_spi_l16_sorting_env != 3 &&
        cfg.a10_spi_l16_sorting_env != 5) {
        cfg.a10_spi_l16_sorting_env = 5;
    }
}

inline bool matchesBacnTag(std::string_view name, std::string_view tag_token) noexcept {
    if (tag_token.empty() || tag_token.size() > name.size()) return false;
    return !std::ranges::search(name, tag_token, [](char a, char b) noexcept {
        return asciiToUpper(a) == asciiToUpper(b);
    }).empty();
}

}  // namespace dcs_bridge
