#pragma once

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
    int max_tx_msgs_per_sec = 24;
    int max_tx_burst_per_tick = 8;
    bool allow_human_relay = false;
    bool allow_unsafe_mp_fallback = false;
    MpMailFallbackMode mp_mail_fallback = MpMailFallbackMode::Auto;
    bool mp_mail_los_check = false;
    bool log_j91_diagnostics = false;
    bool enable_test_hooks = false;
    bool j91_emits_mini_spi = true;
    int lock_field_index = -1;
    std::uint32_t lock_field_mask = 0u;
};

void normalizeConfig(BridgeConfig& cfg) noexcept;
bool matchesBacnTag(std::string_view name, std::string_view tag_token) noexcept;

}  // namespace dcs_bridge
