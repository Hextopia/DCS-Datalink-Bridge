#include "bridge_config.hpp"
#include "bridge_types.hpp"
#include "dcs_codec_adapter.hpp"
#include "rf_bridge_node.hpp"

#include "dcs_sdk_abi.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

// Exact Lua 5.1 C API imports verified verbatim in third_party/dcs-cpp-sdk-reference/def/lua.def.
extern "C" {
using lua_CFunction = int (*)(lua_State* L);

constexpr int kLuaTBoolean = 1;
constexpr int kLuaTNumber = 3;
constexpr int kLuaTString = 4;
constexpr int kLuaTTable = 5;

__declspec(dllimport) void lua_createtable(lua_State* L, int narr, int nrec);
__declspec(dllimport) void lua_getfield(lua_State* L, int idx, const char* k);
__declspec(dllimport) int lua_gettop(lua_State* L);
__declspec(dllimport) int lua_isnumber(lua_State* L, int idx);
__declspec(dllimport) int lua_isstring(lua_State* L, int idx);
__declspec(dllimport) int lua_next(lua_State* L, int idx);
__declspec(dllimport) void lua_pushboolean(lua_State* L, int b);
__declspec(dllimport) void lua_pushcclosure(lua_State* L, lua_CFunction fn, int n);
__declspec(dllimport) void lua_pushnil(lua_State* L);
__declspec(dllimport) void lua_pushnumber(lua_State* L, double n);
__declspec(dllimport) void lua_pushstring(lua_State* L, const char* s);
__declspec(dllimport) void lua_rawseti(lua_State* L, int idx, int n);
__declspec(dllimport) void lua_setfield(lua_State* L, int idx, const char* k);
__declspec(dllimport) void lua_settop(lua_State* L, int idx);
__declspec(dllimport) int lua_toboolean(lua_State* L, int idx);
__declspec(dllimport) std::ptrdiff_t lua_tointeger(lua_State* L, int idx);
__declspec(dllimport) const char* lua_tolstring(lua_State* L, int idx, std::size_t* len);
__declspec(dllimport) double lua_tonumber(lua_State* L, int idx);
__declspec(dllimport) int lua_type(lua_State* L, int idx);
}

namespace {

dcs_bridge::DcsBridgeRuntime g_runtime;

void luaPop(lua_State* L, int n) noexcept {
    lua_settop(L, -n - 1);
}

void readDoubleField(lua_State* L, int tbl_idx, const char* key, double& out) noexcept {
    lua_getfield(L, tbl_idx, key);
    if (lua_type(L, -1) == kLuaTNumber && lua_isnumber(L, -1)) {
        out = lua_tonumber(L, -1);
    }
    luaPop(L, 1);
}

void readIntField(lua_State* L, int tbl_idx, const char* key, int& out) noexcept {
    lua_getfield(L, tbl_idx, key);
    if (lua_type(L, -1) == kLuaTNumber && lua_isnumber(L, -1)) {
        out = static_cast<int>(lua_tointeger(L, -1));
    }
    luaPop(L, 1);
}

void readUintField(lua_State* L, int tbl_idx, const char* key, std::uint32_t& out) noexcept {
    lua_getfield(L, tbl_idx, key);
    if (lua_type(L, -1) == kLuaTNumber && lua_isnumber(L, -1)) {
        const double v = lua_tonumber(L, -1);
        if (std::isfinite(v) && v >= 0.0 &&
            v <= static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
            out = static_cast<std::uint32_t>(v);
        }
    }
    luaPop(L, 1);
}

void readUint64Field(lua_State* L, int tbl_idx, const char* key, std::uint64_t& out) noexcept {
    lua_getfield(L, tbl_idx, key);
    if (lua_type(L, -1) == kLuaTNumber && lua_isnumber(L, -1)) {
        const double v = lua_tonumber(L, -1);
        if (std::isfinite(v) && v >= 0.0 && v <= 9007199254740992.0) {
            out = static_cast<std::uint64_t>(v);
        }
    }
    luaPop(L, 1);
}

void readBoolField(lua_State* L, int tbl_idx, const char* key, bool& out) noexcept {
    lua_getfield(L, tbl_idx, key);
    if (lua_type(L, -1) == kLuaTBoolean) {
        out = lua_toboolean(L, -1) != 0;
    }
    luaPop(L, 1);
}

void readStringField(lua_State* L, int tbl_idx, const char* key, std::string& out) {
    lua_getfield(L, tbl_idx, key);
    if (lua_type(L, -1) == kLuaTString && lua_isstring(L, -1)) {
        std::size_t len = 0u;
        const char* s = lua_tolstring(L, -1, &len);
        if (s != nullptr) {
            out.assign(s, len);
        }
    }
    luaPop(L, 1);
}

void readMailFallbackMode(lua_State* L, int tbl_idx, dcs_bridge::MpMailFallbackMode& out) {
    lua_getfield(L, tbl_idx, "mp_mail_fallback");
    const int t = lua_type(L, -1);
    if (t == kLuaTBoolean) {
        out = (lua_toboolean(L, -1) != 0)
                  ? dcs_bridge::MpMailFallbackMode::ForceOn
                  : dcs_bridge::MpMailFallbackMode::ForceOff;
    } else if (t == kLuaTString) {
        std::size_t len = 0u;
        const char* s = lua_tolstring(L, -1, &len);
        const std::string_view sv(s ? s : "", len);
        if (sv == "auto" || sv == "AUTO") {
            out = dcs_bridge::MpMailFallbackMode::Auto;
        } else if (sv == "on" || sv == "true" || sv == "force_on") {
            out = dcs_bridge::MpMailFallbackMode::ForceOn;
        } else if (sv == "off" || sv == "false" || sv == "force_off") {
            out = dcs_bridge::MpMailFallbackMode::ForceOff;
        }
    }
    luaPop(L, 1);
}

int l_on_mission_start(lua_State* L) {
    try {
        const bool is_mp = (lua_gettop(L) >= 1 && lua_type(L, 1) == kLuaTBoolean &&
                            lua_toboolean(L, 1) != 0);
        g_runtime.onMissionStart(is_mp);
    } catch (...) {
        dcs_bridge::dcsLog("Exception caught in Lua on_mission_start");
    }
    return 0;
}

int l_on_mission_stop(lua_State* /*L*/) {
    try {
        g_runtime.onMissionStop();
    } catch (...) {
        dcs_bridge::dcsLog("Exception caught in Lua on_mission_stop");
    }
    return 0;
}

int l_sync_bacn_units(lua_State* L) {
    try {
        if (lua_gettop(L) < 1 || lua_type(L, 1) != kLuaTTable) {
            return 0;
        }

        std::vector<dcs_bridge::TaggedBacnUnit> units;
        lua_pushnil(L);
        while (lua_next(L, 1) != 0) {
            if (lua_type(L, -1) == kLuaTTable) {
                const int entry_idx = lua_gettop(L);
                dcs_bridge::TaggedBacnUnit unit{};
                readUintField(L, entry_idx, "id", unit.object_id);
                readDoubleField(L, entry_idx, "x", unit.x);
                readDoubleField(L, entry_idx, "y", unit.y);
                readDoubleField(L, entry_idx, "z", unit.z);
                readIntField(L, entry_idx, "coalition", unit.coalition);
                if (unit.object_id != 0u &&
                    std::isfinite(unit.x) && std::isfinite(unit.y) && std::isfinite(unit.z)) {
                    units.push_back(unit);
                }
            }
            luaPop(L, 1);  // Pop value, keep key for next lua_next call.
        }

        const std::size_t unattached = g_runtime.syncBacnUnits(units);
        lua_pushnumber(L, static_cast<double>(unattached));
        return 1;
    } catch (...) {
        dcs_bridge::dcsLog("Exception caught in Lua sync_bacn_units");
    }
    return 0;
}

int l_sync_mission_entities(lua_State* L) {
    try {
        if (lua_gettop(L) < 1 || lua_type(L, 1) != kLuaTTable) {
            return 0;
        }

        std::vector<dcs_bridge::EntityInfo> entities;
        lua_pushnil(L);
        while (lua_next(L, 1) != 0) {
            if (lua_type(L, -1) == kLuaTTable) {
                const int entry_idx = lua_gettop(L);
                dcs_bridge::EntityInfo info{};
                readUintField(L, entry_idx, "id", info.object_id);
                readIntField(L, entry_idx, "coalition", info.coalition);
                readUint64Field(L, entry_idx, "group_id", info.group_key);
                readBoolField(L, entry_idx, "is_air", info.is_air);
                readBoolField(L, entry_idx, "is_awacs", info.is_awacs);
                readBoolField(L, entry_idx, "is_player", info.is_player);
                readBoolField(L, entry_idx, "has_link16", info.has_link16);
                if (info.object_id != 0u) {
                    if (info.group_key == 0u) {
                        info.group_key = static_cast<std::uint64_t>(info.object_id);
                    }
                    entities.push_back(info);
                }
            }
            luaPop(L, 1);
        }

        g_runtime.syncMissionEntities(entities);
    } catch (...) {
        dcs_bridge::dcsLog("Exception caught in Lua sync_mission_entities");
    }
    return 0;
}

int l_notify_mission_hook_unavailable(lua_State* /*L*/) {
    try {
        g_runtime.runOneTimeSpFallbackScan();
    } catch (...) {
        dcs_bridge::dcsLog("Exception caught in Lua notify_mission_hook_unavailable");
    }
    return 0;
}

int l_step(lua_State* /*L*/) {
    try {
        g_runtime.step();
    } catch (...) {
        dcs_bridge::dcsLog("Exception caught in Lua step");
    }
    return 0;
}

int l_configure(lua_State* L) {
    try {
        if (lua_gettop(L) < 1 || lua_type(L, 1) != kLuaTTable) {
            return 0;
        }
        dcs_bridge::BridgeConfig cfg = g_runtime.config();
        readStringField(L, 1, "tag_token", cfg.tag_token);
        readDoubleField(L, 1, "step_interval_sec", cfg.step_interval_sec);
        readDoubleField(L, 1, "track_expiry_sec", cfg.track_expiry_sec);
        readDoubleField(L, 1, "mini_spi_expiry_sec", cfg.mini_spi_expiry_sec);
        readDoubleField(L, 1, "heartbeat_cadence_sec", cfg.heartbeat_cadence_sec);
        readDoubleField(L, 1, "ppli_cadence_sec", cfg.ppli_cadence_sec);
        readDoubleField(L, 1, "air_contact_cadence_sec", cfg.air_contact_cadence_sec);
        readDoubleField(L, 1, "mini_spi_cadence_sec", cfg.mini_spi_cadence_sec);
        readDoubleField(L, 1, "status_cadence_sec", cfg.status_cadence_sec);
        readDoubleField(L, 1, "hostile_ground_cadence_sec", cfg.hostile_ground_cadence_sec);
        readDoubleField(L, 1, "friendly_ground_cadence_sec", cfg.friendly_ground_cadence_sec);
        readIntField(L, 1, "max_friendly_ground_groups", cfg.max_friendly_ground_groups);
        readIntField(L, 1, "max_air_tracks", cfg.max_air_tracks);
        readIntField(L, 1, "max_tx_msgs_per_sec", cfg.max_tx_msgs_per_sec);
        readIntField(L, 1, "max_tx_burst_per_tick", cfg.max_tx_burst_per_tick);
        readBoolField(L, 1, "allow_human_relay", cfg.allow_human_relay);
        readBoolField(L, 1, "allow_unsafe_mp_fallback", cfg.allow_unsafe_mp_fallback);
        readMailFallbackMode(L, 1, cfg.mp_mail_fallback);
        readBoolField(L, 1, "mp_mail_los_check", cfg.mp_mail_los_check);
        readBoolField(L, 1, "log_j91_diagnostics", cfg.log_j91_diagnostics);
        readBoolField(L, 1, "enable_test_hooks", cfg.enable_test_hooks);
        readBoolField(L, 1, "j91_emits_mini_spi", cfg.j91_emits_mini_spi);
        readIntField(L, 1, "lock_field_index", cfg.lock_field_index);
        readUintField(L, 1, "lock_field_mask", cfg.lock_field_mask);
        g_runtime.configure(cfg);
    } catch (...) {
        dcs_bridge::dcsLog("Exception caught in Lua configure");
    }
    return 0;
}

void setStatField(lua_State* L, const char* key, std::uint64_t val) {
    lua_pushnumber(L, static_cast<double>(val));
    lua_setfield(L, -2, key);
}

int l_get_stats(lua_State* L) {
    try {
        const dcs_bridge::BridgeStats& s = g_runtime.stats();
        lua_createtable(L, 0, 14);
        setStatField(L, "active_nodes", s.active_nodes);
        setStatField(L, "rx_l16", s.rx_l16);
        setStatField(L, "rx_sadl", s.rx_sadl);
        setStatField(L, "tx_l16", s.tx_l16);
        setStatField(L, "tx_sadl", s.tx_sadl);
        setStatField(L, "dropped_coalition", s.dropped_coalition);
        setStatField(L, "dropped_neutral", s.dropped_neutral);
        setStatField(L, "dropped_echo", s.dropped_echo);
        setStatField(L, "dropped_malformed_j91", s.dropped_malformed_j91);
        setStatField(L, "dropped_friendly_track", s.dropped_friendly_track);
        setStatField(L, "dropped_group_cap", s.dropped_group_cap);
        setStatField(L, "dropped_air_track_cap", s.dropped_air_track_cap);
        setStatField(L, "dropped_tx_budget", s.dropped_tx_budget);
        setStatField(L, "dropped_dead_unit", s.dropped_dead_unit);
        return 1;
    } catch (...) {
        dcs_bridge::dcsLog("Exception caught in Lua get_stats");
        return 0;
    }
}

bool readUintArg(lua_State* L, int idx, std::uint32_t& out) noexcept {
    if (lua_type(L, idx) != kLuaTNumber || !lua_isnumber(L, idx)) {
        return false;
    }
    const double v = lua_tonumber(L, idx);
    if (!std::isfinite(v) || v < 0.0 ||
        v > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
        return false;
    }
    out = static_cast<std::uint32_t>(v);
    return true;
}

const char* busName(dcs_bridge::TxChannel ch) noexcept {
    return (ch == dcs_bridge::TxChannel::Link16) ? "l16" : "sadl";
}

bool parseBusName(std::string_view sv, dcs_bridge::TxChannel& out) noexcept {
    if (sv == "l16" || sv == "link16") {
        out = dcs_bridge::TxChannel::Link16;
        return true;
    }
    if (sv == "sadl") {
        out = dcs_bridge::TxChannel::Sadl;
        return true;
    }
    return false;
}

void pushCapturedFrames(lua_State* L, const std::vector<dcs_bridge::CapturedFrame>& frames) {
    lua_createtable(L, static_cast<int>(frames.size()), 0);
    for (std::size_t i = 0u; i < frames.size(); ++i) {
        const auto& f = frames[i];
        lua_createtable(L, 0, 5);
        lua_pushnumber(L, static_cast<double>(f.node_id));
        lua_setfield(L, -2, "node_id");
        lua_pushstring(L, busName(f.channel));
        lua_setfield(L, -2, "bus");
        lua_pushnumber(L, static_cast<double>(f.sender_id));
        lua_setfield(L, -2, "sender_id");
        lua_pushstring(L, f.csv.c_str());
        lua_setfield(L, -2, "csv");
        lua_pushnumber(L, f.model_time);
        lua_setfield(L, -2, "model_time");
        lua_rawseti(L, -2, static_cast<int>(i + 1u));
    }
}

int l_debug_inject_rx(lua_State* L) {
    try {
        if (!g_runtime.config().enable_test_hooks) {
            lua_pushboolean(L, 0);
            lua_pushstring(L, "test hooks disabled");
            return 2;
        }
        if (lua_gettop(L) < 4) {
            lua_pushboolean(L, 0);
            lua_pushstring(L, "expected (node_id, bus, sender_id, csv)");
            return 2;
        }
        std::uint32_t node_id = 0u;
        if (!readUintArg(L, 1, node_id)) {
            lua_pushboolean(L, 0);
            lua_pushstring(L, "invalid node id");
            return 2;
        }
        if (lua_type(L, 2) != kLuaTString || !lua_isstring(L, 2)) {
            lua_pushboolean(L, 0);
            lua_pushstring(L, "invalid bus");
            return 2;
        }
        std::size_t bus_len = 0u;
        const char* bus_ptr = lua_tolstring(L, 2, &bus_len);
        dcs_bridge::TxChannel channel = dcs_bridge::TxChannel::Sadl;
        if (bus_ptr == nullptr || !parseBusName(std::string_view(bus_ptr, bus_len), channel)) {
            lua_pushboolean(L, 0);
            lua_pushstring(L, "invalid bus");
            return 2;
        }
        std::uint32_t sender_id = 0u;
        if (!readUintArg(L, 3, sender_id)) {
            lua_pushboolean(L, 0);
            lua_pushstring(L, "invalid sender id");
            return 2;
        }
        if (lua_type(L, 4) != kLuaTString || !lua_isstring(L, 4)) {
            lua_pushboolean(L, 0);
            lua_pushstring(L, "invalid csv");
            return 2;
        }
        std::size_t csv_len = 0u;
        const char* csv_ptr = lua_tolstring(L, 4, &csv_len);
        const std::string_view csv(csv_ptr ? csv_ptr : "", csv_len);

        std::string err;
        if (g_runtime.debugInjectRx(node_id, channel, sender_id, csv, err)) {
            lua_pushboolean(L, 1);
            return 1;
        }
        lua_pushboolean(L, 0);
        lua_pushstring(L, err.c_str());
        return 2;
    } catch (...) {
        dcs_bridge::dcsLog("Exception caught in Lua debug_inject_rx");
        lua_pushboolean(L, 0);
        lua_pushstring(L, "exception");
        return 2;
    }
}

int l_debug_drain_captured_rx(lua_State* L) {
    try {
        if (!g_runtime.config().enable_test_hooks) {
            lua_pushnil(L);
            lua_pushstring(L, "test hooks disabled");
            return 2;
        }
        pushCapturedFrames(L, g_runtime.debugDrainCapturedRx());
        return 1;
    } catch (...) {
        dcs_bridge::dcsLog("Exception caught in Lua debug_drain_captured_rx");
        lua_pushnil(L);
        lua_pushstring(L, "exception");
        return 2;
    }
}

int l_debug_drain_captured_tx(lua_State* L) {
    try {
        if (!g_runtime.config().enable_test_hooks) {
            lua_pushnil(L);
            lua_pushstring(L, "test hooks disabled");
            return 2;
        }
        pushCapturedFrames(L, g_runtime.debugDrainCapturedTx());
        return 1;
    } catch (...) {
        dcs_bridge::dcsLog("Exception caught in Lua debug_drain_captured_tx");
        lua_pushnil(L);
        lua_pushstring(L, "exception");
        return 2;
    }
}

int l_debug_get_nodes(lua_State* L) {
    try {
        if (!g_runtime.config().enable_test_hooks) {
            lua_pushnil(L);
            lua_pushstring(L, "test hooks disabled");
            return 2;
        }
        const auto nodes = g_runtime.debugGetNodes();
        lua_createtable(L, static_cast<int>(nodes.size()), 0);
        for (std::size_t i = 0u; i < nodes.size(); ++i) {
            const auto& n = nodes[i];
            lua_createtable(L, 0, 5);
            lua_pushnumber(L, static_cast<double>(n.object_id));
            lua_setfield(L, -2, "object_id");
            lua_pushnumber(L, static_cast<double>(n.coalition));
            lua_setfield(L, -2, "coalition");
            lua_pushnumber(L, static_cast<double>(n.slot));
            lua_setfield(L, -2, "slot");
            lua_pushboolean(L, n.l16_owned ? 1 : 0);
            lua_setfield(L, -2, "l16_owned");
            lua_pushboolean(L, n.sadl_owned ? 1 : 0);
            lua_setfield(L, -2, "sadl_owned");
            lua_rawseti(L, -2, static_cast<int>(i + 1u));
        }
        return 1;
    } catch (...) {
        dcs_bridge::dcsLog("Exception caught in Lua debug_get_nodes");
        lua_pushnil(L);
        lua_pushstring(L, "exception");
        return 2;
    }
}

int l_drain_logs(lua_State* L) {
    if (!dcs_bridge::hasBufferedDcsLogs()) {
        return 0;
    }
    try {
        const auto lines = dcs_bridge::drainDcsLogs();
        if (lines.empty()) {
            return 0;
        }
        lua_createtable(L, static_cast<int>(lines.size()), 0);
        for (std::size_t i = 0u; i < lines.size(); ++i) {
            lua_pushstring(L, lines[i].c_str());
            lua_rawseti(L, -2, static_cast<int>(i + 1u));
        }
        return 1;
    } catch (...) {
        return 0;
    }
}

void registerFn(lua_State* L, const char* name, lua_CFunction fn) {
    lua_pushcclosure(L, fn, 0);
    lua_setfield(L, -2, name);
}

}  // namespace

extern "C" __declspec(dllexport) int luaopen_DatalinkBridge(lua_State* L) {
    dcs::pinCurrentModule(reinterpret_cast<const void*>(&luaopen_DatalinkBridge));
    lua_createtable(L, 0, 13);
    registerFn(L, "on_mission_start", &l_on_mission_start);
    registerFn(L, "on_mission_stop", &l_on_mission_stop);
    registerFn(L, "sync_bacn_units", &l_sync_bacn_units);
    registerFn(L, "sync_mission_entities", &l_sync_mission_entities);
    registerFn(L, "notify_mission_hook_unavailable", &l_notify_mission_hook_unavailable);
    registerFn(L, "step", &l_step);
    registerFn(L, "configure", &l_configure);
    registerFn(L, "get_stats", &l_get_stats);
    registerFn(L, "drain_logs", &l_drain_logs);
    registerFn(L, "debug_inject_rx", &l_debug_inject_rx);
    registerFn(L, "debug_drain_captured_rx", &l_debug_drain_captured_rx);
    registerFn(L, "debug_drain_captured_tx", &l_debug_drain_captured_tx);
    registerFn(L, "debug_get_nodes", &l_debug_get_nodes);
    return 1;
}
