#include "bridge_config.hpp"

#include <cmath>
#include <cstddef>

namespace dcs_bridge {
namespace {

constexpr char asciiToUpper(char ch) noexcept {
    const auto uc = static_cast<unsigned char>(ch);
    if (uc >= 'a' && uc <= 'z') {
        return static_cast<char>(uc - ('a' - 'A'));
    }
    return ch;
}

void clampMinFinite(double& value, double min_value) noexcept {
    if (!std::isfinite(value) || value < min_value) {
        value = min_value;
    }
}

void clampMinInt(int& value, int min_value) noexcept {
    if (value < min_value) {
        value = min_value;
    }
}

}  // namespace

void normalizeConfig(BridgeConfig& cfg) noexcept {
    if (cfg.tag_token.empty()) {
        cfg.tag_token.assign("BACN");
    } else {
        for (char& ch : cfg.tag_token) {
            ch = asciiToUpper(ch);
        }
    }

    clampMinFinite(cfg.step_interval_sec, 0.01);
    clampMinFinite(cfg.track_expiry_sec, 0.1);
    clampMinFinite(cfg.mini_spi_expiry_sec, 0.1);
    clampMinFinite(cfg.heartbeat_cadence_sec, 0.1);
    clampMinFinite(cfg.ppli_cadence_sec, 0.1);
    clampMinFinite(cfg.air_contact_cadence_sec, 0.1);
    clampMinFinite(cfg.mini_spi_cadence_sec, 0.1);
    clampMinFinite(cfg.status_cadence_sec, 0.1);
    clampMinFinite(cfg.hostile_ground_cadence_sec, 0.1);
    clampMinFinite(cfg.friendly_ground_cadence_sec, 0.1);

    clampMinInt(cfg.max_friendly_ground_groups, 1);
    clampMinInt(cfg.max_air_tracks, 1);
    clampMinInt(cfg.max_tx_msgs_per_sec, 1);
    clampMinInt(cfg.max_tx_burst_per_tick, 1);

    if (cfg.lock_field_index < -1 || cfg.lock_field_index > 10) {
        cfg.lock_field_index = -1;
    }
}

bool matchesBacnTag(std::string_view name, std::string_view tag_token) noexcept {
    if (tag_token.empty() || tag_token.size() > name.size()) {
        return false;
    }

    const std::size_t last_start = name.size() - tag_token.size();
    for (std::size_t i = 0; i <= last_start; ++i) {
        bool matched = true;
        for (std::size_t j = 0; j < tag_token.size(); ++j) {
            if (asciiToUpper(name[i + j]) != asciiToUpper(tag_token[j])) {
                matched = false;
                break;
            }
        }
        if (matched) {
            return true;
        }
    }
    return false;
}

}  // namespace dcs_bridge
