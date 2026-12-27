#include "j91_validator.hpp"

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>

namespace dcs_bridge {
namespace {

constexpr std::size_t kExpectedTokenCount = 11u;
constexpr std::size_t kMaxTokenBufferBytes = 512u;

bool parseStrictFiniteDouble(std::string_view token, double& out_value) noexcept {
    if (token.empty() || token.size() >= kMaxTokenBufferBytes) {
        return false;
    }
    if (std::isspace(static_cast<unsigned char>(token[0])) != 0) {
        return false;
    }

    std::size_t digit_start = 0u;
    if (token[0] == '+' || token[0] == '-') {
        digit_start = 1u;
    }
    if (digit_start + 1u < token.size() && token[digit_start] == '0' &&
        (token[digit_start + 1u] == 'x' || token[digit_start + 1u] == 'X')) {
        return false;
    }

    char buf[kMaxTokenBufferBytes];
    std::memcpy(buf, token.data(), token.size());
    buf[token.size()] = '\0';

    errno = 0;
    char* endptr = nullptr;
    const double value = std::strtod(buf, &endptr);
    if (endptr != buf + token.size() || !std::isfinite(value)) {
        return false;
    }

    out_value = value;
    return true;
}

}  // namespace

bool validateJ91Ext0Csv(std::string_view csv, std::array<double, 11>& out_values) noexcept {
    if (csv.empty()) {
        return false;
    }

    std::array<double, kExpectedTokenCount> parsed{};
    std::size_t pos = 0u;

    for (std::size_t idx = 0u; idx < kExpectedTokenCount; ++idx) {
        const std::size_t comma = csv.find(',', pos);
        std::size_t token_end = 0u;

        if (idx + 1u < kExpectedTokenCount) {
            if (comma == std::string_view::npos) {
                return false;
            }
            token_end = comma;
        } else {
            if (comma != std::string_view::npos) {
                return false;
            }
            token_end = csv.size();
        }

        const std::string_view token = csv.substr(pos, token_end - pos);
        if (!parseStrictFiniteDouble(token, parsed[idx])) {
            return false;
        }

        if (idx + 1u < kExpectedTokenCount) {
            pos = comma + 1u;
        }
    }

    out_values = parsed;
    return true;
}

}  // namespace dcs_bridge
