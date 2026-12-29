#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>

namespace dcs_bridge {

enum class MpMailFallbackMode {
    Auto,
    ForceOn,
    ForceOff,
};

struct BridgeConfig {
    std::string tag_token = "BACN";
    double step_interval_sec = 0.25;
    double track_expiry_sec = 30.0;
    double mini_spi_expiry_sec = 6.0;
    double heartbeat_cadence_sec = 5.0;
    double ppli_cadence_sec = 1.5;
    double air_contact_cadence_sec = 1.5;
    double mini_spi_cadence_sec = 1.0;
    double status_cadence_sec = 15.0;
    double hostile_ground_cadence_sec = 2.0;
    double friendly_ground_cadence_sec = 5.0;
    int max_friendly_ground_groups = 16;
    int max_air_tracks = 24;
    int max_tx_msgs_per_sec = 48;
    int max_tx_burst_per_tick = 16;
    bool allow_human_relay = false;
    bool allow_unsafe_mp_fallback = false;
    MpMailFallbackMode mp_mail_fallback = MpMailFallbackMode::Auto;
    bool mp_mail_los_check = false;
    bool log_j91_diagnostics = false;
    bool enable_test_hooks = false;
    bool j91_emits_mini_spi = false;
    bool bridge_friendly_ground_to_l16 = false;
    int lock_field_index = -1;
    std::uint32_t lock_field_mask = 0u;

    // Per-feature pruning toggles
    bool enable_bridge = true;
    bool enable_feature1_l16_ppli_to_sadl = true;
    bool enable_feature2_l16_tracks_to_sadl = true;
    bool enable_feature3_l16_target_sorting_to_sadl = true;
    bool enable_feature4_sadl_ppli_to_l16 = true;
    bool enable_feature5a_sadl_spi_to_l16 = true;
    bool enable_feature5a_hostile_ground_to_l16 = true;
    bool a10_spi_emit_j23_fallback = false;
    bool prevent_sadl_group_join = true;
    int a10_spi_l16_sorting_env = 5;
    bool a10_spi_resolve_target_object = true;

    // Large-mission scale caps & coalition-wide 0x400 queue budget
    int max_active_bacn_nodes_per_coalition = 4;
    int coalition_max_tx_msgs_per_sec = 64;
    int coalition_max_tx_burst_per_tick = 20;
    bool dedup_mp_mail_across_nodes = true;
    double max_air_track_range_nm = 160.0;

    // 3-tier adaptive graceful degradation
    bool adaptive_load_shedding = true;
    int prune_feature5b_player_threshold = 12;
    int degrade_tier1_player_threshold = 16;
    int degrade_tier2_player_threshold = 32;
    int step_budget_warn_us = 750;
    int step_budget_crit_us = 1500;
};

template <typename T>
struct ConfigFieldDesc {
    std::string_view name;
    T BridgeConfig::*member;
    T min_val;
    T max_val;
};

struct BoolConfigFieldDesc {
    std::string_view name;
    bool BridgeConfig::*member;
};

inline constexpr std::array<ConfigFieldDesc<double>, 11> kDoubleConfigFields = {{
    {"step_interval_sec", &BridgeConfig::step_interval_sec, 0.01, 5.0},
    {"track_expiry_sec", &BridgeConfig::track_expiry_sec, 0.1, 600.0},
    {"mini_spi_expiry_sec", &BridgeConfig::mini_spi_expiry_sec, 0.1, 120.0},
    {"heartbeat_cadence_sec", &BridgeConfig::heartbeat_cadence_sec, 0.1, 120.0},
    {"ppli_cadence_sec", &BridgeConfig::ppli_cadence_sec, 0.1, 120.0},
    {"air_contact_cadence_sec", &BridgeConfig::air_contact_cadence_sec, 0.1, 120.0},
    {"mini_spi_cadence_sec", &BridgeConfig::mini_spi_cadence_sec, 0.1, 120.0},
    {"status_cadence_sec", &BridgeConfig::status_cadence_sec, 0.1, 120.0},
    {"hostile_ground_cadence_sec", &BridgeConfig::hostile_ground_cadence_sec, 0.1, 120.0},
    {"friendly_ground_cadence_sec", &BridgeConfig::friendly_ground_cadence_sec, 0.1, 120.0},
    {"max_air_track_range_nm", &BridgeConfig::max_air_track_range_nm, 0.0, 2000.0},
}};

inline constexpr std::array<ConfigFieldDesc<int>, 12> kIntConfigFields = {{
    {"max_friendly_ground_groups", &BridgeConfig::max_friendly_ground_groups, 1, 128},
    {"max_air_tracks", &BridgeConfig::max_air_tracks, 1, 256},
    {"max_tx_msgs_per_sec", &BridgeConfig::max_tx_msgs_per_sec, 1, 500},
    {"max_tx_burst_per_tick", &BridgeConfig::max_tx_burst_per_tick, 1, 100},
    {"max_active_bacn_nodes_per_coalition", &BridgeConfig::max_active_bacn_nodes_per_coalition, 1, 31},
    {"coalition_max_tx_msgs_per_sec", &BridgeConfig::coalition_max_tx_msgs_per_sec, 1, 500},
    {"coalition_max_tx_burst_per_tick", &BridgeConfig::coalition_max_tx_burst_per_tick, 1, 100},
    {"prune_feature5b_player_threshold", &BridgeConfig::prune_feature5b_player_threshold, 0, 1000},
    {"degrade_tier1_player_threshold", &BridgeConfig::degrade_tier1_player_threshold, 0, 1000},
    {"degrade_tier2_player_threshold", &BridgeConfig::degrade_tier2_player_threshold, 0, 1000},
    {"step_budget_warn_us", &BridgeConfig::step_budget_warn_us, 50, 50000},
    {"step_budget_crit_us", &BridgeConfig::step_budget_crit_us, 100, 100000},
}};

inline constexpr std::array<BoolConfigFieldDesc, 19> kBoolConfigFields = {{
    {"allow_human_relay", &BridgeConfig::allow_human_relay},
    {"allow_unsafe_mp_fallback", &BridgeConfig::allow_unsafe_mp_fallback},
    {"mp_mail_los_check", &BridgeConfig::mp_mail_los_check},
    {"log_j91_diagnostics", &BridgeConfig::log_j91_diagnostics},
    {"enable_test_hooks", &BridgeConfig::enable_test_hooks},
    {"j91_emits_mini_spi", &BridgeConfig::j91_emits_mini_spi},
    {"bridge_friendly_ground_to_l16", &BridgeConfig::bridge_friendly_ground_to_l16},
    {"enable_bridge", &BridgeConfig::enable_bridge},
    {"enable_feature1_l16_ppli_to_sadl", &BridgeConfig::enable_feature1_l16_ppli_to_sadl},
    {"enable_feature2_l16_tracks_to_sadl", &BridgeConfig::enable_feature2_l16_tracks_to_sadl},
    {"enable_feature3_l16_target_sorting_to_sadl", &BridgeConfig::enable_feature3_l16_target_sorting_to_sadl},
    {"enable_feature4_sadl_ppli_to_l16", &BridgeConfig::enable_feature4_sadl_ppli_to_l16},
    {"enable_feature5a_sadl_spi_to_l16", &BridgeConfig::enable_feature5a_sadl_spi_to_l16},
    {"enable_feature5a_hostile_ground_to_l16", &BridgeConfig::enable_feature5a_hostile_ground_to_l16},
    {"a10_spi_emit_j23_fallback", &BridgeConfig::a10_spi_emit_j23_fallback},
    {"prevent_sadl_group_join", &BridgeConfig::prevent_sadl_group_join},
    {"a10_spi_resolve_target_object", &BridgeConfig::a10_spi_resolve_target_object},
    {"dedup_mp_mail_across_nodes", &BridgeConfig::dedup_mp_mail_across_nodes},
    {"adaptive_load_shedding", &BridgeConfig::adaptive_load_shedding},
}};

inline constexpr char asciiToUpper(char ch) noexcept {
    const auto uc = static_cast<unsigned char>(ch);
    return (uc >= 'a' && uc <= 'z') ? static_cast<char>(uc - ('a' - 'A')) : ch;
}

template <typename T>
inline void clampConfigField(T& value, T min_value, T max_value) noexcept {
    if constexpr (std::is_floating_point_v<T>) {
        if (!std::isfinite(value)) {
            value = min_value;
            return;
        }
    }
    value = std::clamp(value, min_value, max_value);
}

inline constexpr std::string_view resolveConfigKeyAlias(std::string_view key) noexcept {
    if (key == "enable_flow1_l16_ppli_to_sadl") return "enable_feature1_l16_ppli_to_sadl";
    if (key == "enable_flow2_l16_tracks_to_sadl") return "enable_feature2_l16_tracks_to_sadl";
    if (key == "enable_flow3_l16_target_sorting_to_sadl") return "enable_feature3_l16_target_sorting_to_sadl";
    if (key == "enable_flow4_sadl_ppli_to_l16") return "enable_feature4_sadl_ppli_to_l16";
    if (key == "enable_flow5a_sadl_spi_to_l16") return "enable_feature5a_sadl_spi_to_l16";
    if (key == "enable_flow5a_hostile_ground_to_l16") return "enable_feature5a_hostile_ground_to_l16";
    if (key == "prune_flow5b_player_threshold") return "prune_feature5b_player_threshold";
    return key;
}

inline bool isKnownConfigKey(std::string_view key) noexcept {
    key = resolveConfigKeyAlias(key);
    if (key == "tag_token" || key == "mp_mail_fallback" ||
        key == "lock_field_index" || key == "lock_field_mask" ||
        key == "a10_spi_l16_sorting_env") {
        return true;
    }
    for (const auto& f : kDoubleConfigFields) {
        if (f.name == key) return true;
    }
    for (const auto& f : kIntConfigFields) {
        if (f.name == key) return true;
    }
    for (const auto& f : kBoolConfigFields) {
        if (f.name == key) return true;
    }
    return false;
}

inline void normalizeConfig(BridgeConfig& cfg) noexcept {
    if (cfg.tag_token.empty()) {
        cfg.tag_token.assign("BACN");
    } else {
        for (char& ch : cfg.tag_token) {
            ch = asciiToUpper(ch);
        }
    }
    for (const auto& f : kDoubleConfigFields) {
        clampConfigField(cfg.*(f.member), f.min_val, f.max_val);
    }
    for (const auto& f : kIntConfigFields) {
        clampConfigField(cfg.*(f.member), f.min_val, f.max_val);
    }
    if (cfg.step_budget_crit_us < cfg.step_budget_warn_us) {
        cfg.step_budget_crit_us = cfg.step_budget_warn_us;
    }
    if (cfg.degrade_tier2_player_threshold > 0 &&
        cfg.degrade_tier1_player_threshold > 0 &&
        cfg.degrade_tier2_player_threshold < cfg.degrade_tier1_player_threshold) {
        cfg.degrade_tier2_player_threshold = cfg.degrade_tier1_player_threshold;
    }
    if (cfg.lock_field_index < -1 || cfg.lock_field_index > 10) {
        cfg.lock_field_index = -1;
    }
    if (cfg.a10_spi_l16_sorting_env != 1 &&
        cfg.a10_spi_l16_sorting_env != 3 &&
        cfg.a10_spi_l16_sorting_env != 5) {
        cfg.a10_spi_l16_sorting_env = 5;
    }
}

inline bool matchesBacnTag(std::string_view name, std::string_view tag_token) noexcept {
    if (tag_token.empty() || tag_token.size() > name.size()) {
        return false;
    }
    const auto it = std::ranges::search(
        name, tag_token, [](char a, char b) noexcept {
            return asciiToUpper(a) == asciiToUpper(b);
        });
    return !it.empty();
}

}  // namespace dcs_bridge
