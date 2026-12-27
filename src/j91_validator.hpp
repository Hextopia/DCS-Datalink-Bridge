#pragma once

#include <array>
#include <string_view>

namespace dcs_bridge {

bool validateJ91Ext0Csv(std::string_view csv, std::array<double, 11>& out_values) noexcept;

}  // namespace dcs_bridge
