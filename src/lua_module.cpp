#include "bridge_config.hpp"
#include "bridge_types.hpp"
#include "dcs_codec_adapter.hpp"
#include "rf_bridge_node.hpp"

#include "dcs_sdk_abi.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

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
__declspec(dllimport) const char* lua_tolstring(lua_State* L, int idx, std::size_t* len);
__declspec(dllimport) double lua_tonumber(lua_State* L, int idx);
__declspec(dllimport) int lua_type(lua_State* L, int idx);
}

#ifndef DCS_BRIDGE_VERSION
#define DCS_BRIDGE_VERSION "v0.0.0-dev"
#endif

namespace {

dcs_bridge::DcsBridgeRuntime g_runtime;

inline void luaPop(lua_State* L, int n) noexcept { lua_settop(L, -n - 1); }

inline void setNum(lua_State* L, const char* k, double v) noexcept {
    lua_pushnumber(L, v);
    lua_setfield(L, -2, k);
}
inline void setStr(lua_State* L, const char* k, const char* v) noexcept {
    lua_pushstring(L, v);
    lua_setfield(L, -2, k);
}
inline void setBool(lua_State* L, const char* k, bool v) noexcept {
    lua_pushboolean(L, v ? 1 : 0);
    lua_setfield(L, -2, k);
}

int pushErrPair(lua_State* L, bool nil_first, const char* msg) noexcept {
    nil_first ? lua_pushnil(L) : lua_pushboolean(L, 0);
    lua_pushstring(L, msg);
    return 2;
}

template <typename Fn>
int luaSafeCall(lua_State* L, const char* name, int err_ret, Fn&& fn) noexcept {
    try {
        return fn(L);
    } catch (...) {
        dcs_bridge::dcsLog(std::string("Exception caught in Lua ") + name);
        return err_ret;
    }
}

template <typename Fn>
int luaTestHookCall(lua_State* L, const char* name, bool nil_first, Fn&& fn) noexcept {
    try {
        if (!g_runtime.config().enable_test_hooks) {
            return pushErrPair(L, nil_first, "test hooks disabled");
        }
        return fn(L);
    } catch (...) {
        dcs_bridge::dcsLog(std::string("Exception caught in Lua ") + name);
        return pushErrPair(L, nil_first, "exception");
    }
}

inline bool isLuaNumber(lua_State* L, int idx) noexcept { return lua_type(L, idx) == kLuaTNumber && lua_isnumber(L, idx); }
inline bool isLuaString(lua_State* L, int idx) noexcept { return lua_type(L, idx) == kLuaTString && lua_isstring(L, idx); }

template <typename T>
bool readLuaScalar(lua_State* L, int idx, T& out) noexcept {
    if constexpr (std::is_same_v<T, bool>) {
        if (lua_type(L, idx) != kLuaTBoolean) return false;
        out = lua_toboolean(L, idx) != 0;
        return true;
    } else if constexpr (std::is_same_v<T, double>) {
        if (!isLuaNumber(L, idx)) return false;
        out = lua_tonumber(L, idx);
        return true;
    } else {
        if (!isLuaNumber(L, idx)) return false;
        const double v = lua_tonumber(L, idx);
        if (!std::isfinite(v)) return false;
        if constexpr (std::is_same_v<T, int>) {
            constexpr double kMin = static_cast<double>(std::numeric_limits<int>::min());
            constexpr double kMax = static_cast<double>(std::numeric_limits<int>::max());
            out = (v <= kMin) ? std::numeric_limits<int>::min()
                  : (v >= kMax) ? std::numeric_limits<int>::max()
                                : static_cast<int>(v);
            return true;
        } else if constexpr (std::is_same_v<T, std::uint32_t>) {
            if (v < 0.0 || v > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) return false;
            out = static_cast<std::uint32_t>(v);
            return true;
        } else if constexpr (std::is_same_v<T, std::uint64_t>) {
            if (v < 0.0 || v > 9007199254740992.0) return false;
            out = static_cast<std::uint64_t>(v);
            return true;
        }
    }
}

template <typename T>
void readField(lua_State* L, int tbl_idx, const char* key, T& out) {
    lua_getfield(L, tbl_idx, key);
    if constexpr (std::is_same_v<T, std::string>) {
        if (isLuaString(L, -1)) {
            std::size_t len = 0u;
            if (const char* s = lua_tolstring(L, -1, &len); s != nullptr) out.assign(s, len);
        }
    } else {
        (void)readLuaScalar(L, -1, out);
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
        if (sv == "auto" || sv == "AUTO") out = dcs_bridge::MpMailFallbackMode::Auto;
        else if (sv == "on" || sv == "true" || sv == "force_on") out = dcs_bridge::MpMailFallbackMode::ForceOn;
        else if (sv == "off" || sv == "false" || sv == "force_off") out = dcs_bridge::MpMailFallbackMode::ForceOff;
    }
    luaPop(L, 1);
}

std::vector<dcs_bridge::EntityInfo> readEntityList(lua_State* L, int idx) {
    std::vector<dcs_bridge::EntityInfo> out;
    if (lua_gettop(L) < idx || lua_type(L, idx) != kLuaTTable) return out;
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        if (lua_type(L, -1) == kLuaTTable) {
            const int e = lua_gettop(L);
            dcs_bridge::EntityInfo info{};
            readField(L, e, "id", info.object_id);
            readField(L, e, "coalition", info.coalition);
            readField(L, e, "group_id", info.group_key);
            readField(L, e, "is_air", info.is_air);
            readField(L, e, "is_awacs", info.is_awacs);
            readField(L, e, "is_player", info.is_player);
            readField(L, e, "has_link16", info.has_link16);
            if (info.group_key == 0u) info.group_key = static_cast<std::uint64_t>(info.object_id);
            if (info.object_id != 0u) out.push_back(info);
        }
        luaPop(L, 1);
    }
    return out;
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

int l_on_mission_start(lua_State* L) {
    return luaSafeCall(L, "on_mission_start", 0, [](lua_State* s) {
        const bool is_mp = (lua_gettop(s) >= 1 && lua_type(s, 1) == kLuaTBoolean && lua_toboolean(s, 1) != 0);
        g_runtime.onMissionStart(is_mp);
        return 0;
    });
}

int l_on_mission_stop(lua_State* L) {
    return luaSafeCall(L, "on_mission_stop", 0, [](lua_State*) {
        g_runtime.onMissionStop();
        return 0;
    });
}

int l_sync_bacn_units(lua_State* L) {
    return luaSafeCall(L, "sync_bacn_units", 0, [](lua_State* s) {
        if (lua_gettop(s) < 1 || lua_type(s, 1) != kLuaTTable) return 0;
        std::vector<dcs_bridge::TaggedBacnUnit> units;
        lua_pushnil(s);
        while (lua_next(s, 1) != 0) {
            if (lua_type(s, -1) == kLuaTTable) {
                const int e = lua_gettop(s);
                dcs_bridge::TaggedBacnUnit u{};
                readField(s, e, "id", u.object_id);
                readField(s, e, "x", u.x);
                readField(s, e, "y", u.y);
                readField(s, e, "z", u.z);
                readField(s, e, "coalition", u.coalition);
                if (u.object_id != 0u && std::isfinite(u.x) && std::isfinite(u.y) && std::isfinite(u.z)) {
                    units.push_back(u);
                }
            }
            luaPop(s, 1);
        }
        lua_pushnumber(s, static_cast<double>(g_runtime.syncBacnUnits(units)));
        return 1;
    });
}

int l_sync_mission_entities(lua_State* L) {
    return luaSafeCall(L, "sync_mission_entities", 0, [](lua_State* s) {
        if (lua_gettop(s) >= 1 && lua_type(s, 1) == kLuaTTable) {
            g_runtime.syncMissionEntities(readEntityList(s, 1));
        }
        return 0;
    });
}

int l_update_mission_entities(lua_State* L) {
    return luaSafeCall(L, "update_mission_entities", 0, [](lua_State* s) {
        const auto upserts = readEntityList(s, 1);
        std::vector<std::uint32_t> removes;
        if (lua_gettop(s) >= 2 && lua_type(s, 2) == kLuaTTable) {
            lua_pushnil(s);
            while (lua_next(s, 2) != 0) {
                std::uint32_t oid = 0u;
                if (readLuaScalar(s, -1, oid) && oid != 0u) removes.push_back(oid);
                luaPop(s, 1);
            }
        }
        g_runtime.updateMissionEntities(upserts, removes);
        return 0;
    });
}

int l_notify_mission_hook_unavailable(lua_State* L) {
    return luaSafeCall(L, "notify_mission_hook_unavailable", 0, [](lua_State*) {
        g_runtime.runOneTimeSpFallbackScan();
        return 0;
    });
}

int l_step(lua_State* L) {
    return luaSafeCall(L, "step", 0, [](lua_State*) {
        g_runtime.step();
        return 0;
    });
}

int l_configure(lua_State* L) {
    return luaSafeCall(L, "configure", 0, [](lua_State* s) {
        if (lua_gettop(s) < 1 || lua_type(s, 1) != kLuaTTable) return 0;
        static std::unordered_set<std::string> warned_keys;
        lua_pushnil(s);
        while (lua_next(s, 1) != 0) {
            if (lua_type(s, -2) == kLuaTString) {
                std::size_t klen = 0u;
                if (const char* kptr = lua_tolstring(s, -2, &klen); kptr != nullptr) {
                    const std::string_view ksv(kptr, klen);
                    if (!dcs_bridge::isKnownConfigKey(ksv) && warned_keys.size() < 32u) {
                        std::string kstr(ksv);
                        if (warned_keys.insert(kstr).second) {
                            dcs_bridge::dcsLog("WARNING: unknown configure key ignored: " + kstr);
                        }
                    }
                }
            }
            luaPop(s, 1);
        }
        dcs_bridge::BridgeConfig cfg = g_runtime.config();
        readField(s, 1, "tag_token", cfg.tag_token);
        readMailFallbackMode(s, 1, cfg.mp_mail_fallback);
        readField(s, 1, "lock_field_index", cfg.lock_field_index);
        readField(s, 1, "lock_field_mask", cfg.lock_field_mask);
        readField(s, 1, "a10_spi_l16_sorting_env", cfg.a10_spi_l16_sorting_env);
        for (const auto& f : dcs_bridge::kDoubleConfigFields) readField(s, 1, f.name.data(), cfg.*(f.member));
        for (const auto& f : dcs_bridge::kIntConfigFields) readField(s, 1, f.name.data(), cfg.*(f.member));
        for (const auto& f : dcs_bridge::kBoolConfigFields) readField(s, 1, f.name.data(), cfg.*(f.member));
        // Backward-compatible legacy *_flow* aliases (canonical *_feature* overrides if both present).
        const auto readLegacyBool = [&](const char* old_key, bool& target, std::string_view new_key) {
            lua_getfield(s, 1, new_key.data());
            const bool has_new = (lua_type(s, -1) != 0);
            luaPop(s, 1);
            if (!has_new) readField(s, 1, old_key, target);
        };
        readLegacyBool("enable_flow1_l16_ppli_to_sadl", cfg.enable_feature1_l16_ppli_to_sadl, "enable_feature1_l16_ppli_to_sadl");
        readLegacyBool("enable_flow2_l16_tracks_to_sadl", cfg.enable_feature2_l16_tracks_to_sadl, "enable_feature2_l16_tracks_to_sadl");
        readLegacyBool("enable_flow3_l16_target_sorting_to_sadl", cfg.enable_feature3_l16_target_sorting_to_sadl, "enable_feature3_l16_target_sorting_to_sadl");
        readLegacyBool("enable_flow4_sadl_ppli_to_l16", cfg.enable_feature4_sadl_ppli_to_l16, "enable_feature4_sadl_ppli_to_l16");
        readLegacyBool("enable_flow5a_sadl_spi_to_l16", cfg.enable_feature5a_sadl_spi_to_l16, "enable_feature5a_sadl_spi_to_l16");
        readLegacyBool("enable_flow5a_hostile_ground_to_l16", cfg.enable_feature5a_hostile_ground_to_l16, "enable_feature5a_hostile_ground_to_l16");
        lua_getfield(s, 1, "prune_feature5b_player_threshold");
        const bool has_new_prune = (lua_type(s, -1) != 0);
        luaPop(s, 1);
        if (!has_new_prune) readField(s, 1, "prune_flow5b_player_threshold", cfg.prune_feature5b_player_threshold);
        g_runtime.configure(cfg);
        return 0;
    });
}

int l_get_stats(lua_State* L) {
    return luaSafeCall(L, "get_stats", 0, [](lua_State* s) {
        const dcs_bridge::BridgeStats& stats = g_runtime.stats();
        lua_createtable(s, 0, static_cast<int>(dcs_bridge::kStatFields.size()));
        for (const auto& f : dcs_bridge::kStatFields) {
            setNum(s, f.name, static_cast<double>(stats.*(f.member)));
        }
        return 1;
    });
}

int l_debug_inject_common(lua_State* L, bool is_tx, const char* name) {
    return luaTestHookCall(L, name, false, [is_tx](lua_State* s) {
        if (lua_gettop(s) < 4) return pushErrPair(s, false, "expected (node_id, bus, sender_id, csv)");
        std::uint32_t node_id = 0u;
        std::uint32_t sender_id = 0u;
        dcs_bridge::TxChannel channel = dcs_bridge::TxChannel::Sadl;
        if (!readLuaScalar(s, 1, node_id)) return pushErrPair(s, false, "invalid node id");
        if (!isLuaString(s, 2)) return pushErrPair(s, false, "invalid bus");
        std::size_t bus_len = 0u;
        const char* bus_ptr = lua_tolstring(s, 2, &bus_len);
        if (bus_ptr == nullptr || !parseBusName(std::string_view(bus_ptr, bus_len), channel)) {
            return pushErrPair(s, false, "invalid bus");
        }
        if (!readLuaScalar(s, 3, sender_id)) return pushErrPair(s, false, "invalid sender id");
        if (!isLuaString(s, 4)) return pushErrPair(s, false, "invalid csv");
        std::size_t csv_len = 0u;
        const char* csv_ptr = lua_tolstring(s, 4, &csv_len);
        std::string err;
        if (g_runtime.debugInject(node_id, channel, sender_id,
                                  std::string_view(csv_ptr ? csv_ptr : "", csv_len), is_tx, err)) {
            lua_pushboolean(s, 1);
            return 1;
        }
        return pushErrPair(s, false, err.c_str());
    });
}

int l_debug_inject_rx(lua_State* L) { return l_debug_inject_common(L, false, "debug_inject_rx"); }
int l_debug_inject_tx(lua_State* L) { return l_debug_inject_common(L, true, "debug_inject_tx"); }

int l_debug_drain_common(lua_State* L, bool is_tx, const char* name) {
    return luaTestHookCall(L, name, true, [is_tx](lua_State* s) {
        const auto frames = g_runtime.debugDrainCaptured(is_tx);
        lua_createtable(s, static_cast<int>(frames.size()), 0);
        for (std::size_t i = 0u; i < frames.size(); ++i) {
            const auto& f = frames[i];
            lua_createtable(s, 0, 5);
            setNum(s, "node_id", static_cast<double>(f.node_id));
            setStr(s, "bus", (f.channel == dcs_bridge::TxChannel::Link16) ? "l16" : "sadl");
            setNum(s, "sender_id", static_cast<double>(f.sender_id));
            setStr(s, "csv", f.csv.c_str());
            setNum(s, "model_time", f.model_time);
            lua_rawseti(s, -2, static_cast<int>(i + 1u));
        }
        return 1;
    });
}

int l_debug_drain_captured_rx(lua_State* L) { return l_debug_drain_common(L, false, "debug_drain_captured_rx"); }
int l_debug_drain_captured_tx(lua_State* L) { return l_debug_drain_common(L, true, "debug_drain_captured_tx"); }

int l_debug_get_nodes(lua_State* L) {
    return luaTestHookCall(L, "debug_get_nodes", true, [](lua_State* s) {
        const auto nodes = g_runtime.debugGetNodes();
        lua_createtable(s, static_cast<int>(nodes.size()), 0);
        for (std::size_t i = 0u; i < nodes.size(); ++i) {
            const auto& n = nodes[i];
            lua_createtable(s, 0, 5);
            setNum(s, "object_id", static_cast<double>(n.object_id));
            setNum(s, "coalition", static_cast<double>(n.coalition));
            setNum(s, "slot", static_cast<double>(n.slot));
            setBool(s, "l16_owned", n.l16_owned);
            setBool(s, "sadl_owned", n.sadl_owned);
            lua_rawseti(s, -2, static_cast<int>(i + 1u));
        }
        return 1;
    });
}

int l_drain_logs(lua_State* L) {
    if (!dcs_bridge::hasBufferedDcsLogs()) return 0;
    try {
        const auto lines = dcs_bridge::drainDcsLogs();
        if (lines.empty()) return 0;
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

}  // namespace

BOOL WINAPI DllMain(HINSTANCE /*hinst*/, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_DETACH && lpvReserved != nullptr) {
        dcs_bridge::notifyProcessTerminating();
    }
    return TRUE;
}

extern "C" __declspec(dllexport) int luaopen_DatalinkBridge(lua_State* L) {
    struct LuaReg {
        const char* name;
        lua_CFunction fn;
    };
    static constexpr std::array<LuaReg, 15> kRegs = {{
        {"on_mission_start", &l_on_mission_start},
        {"on_mission_stop", &l_on_mission_stop},
        {"sync_bacn_units", &l_sync_bacn_units},
        {"sync_mission_entities", &l_sync_mission_entities},
        {"update_mission_entities", &l_update_mission_entities},
        {"notify_mission_hook_unavailable", &l_notify_mission_hook_unavailable},
        {"step", &l_step},
        {"configure", &l_configure},
        {"get_stats", &l_get_stats},
        {"drain_logs", &l_drain_logs},
        {"debug_inject_rx", &l_debug_inject_rx},
        {"debug_inject_tx", &l_debug_inject_tx},
        {"debug_drain_captured_rx", &l_debug_drain_captured_rx},
        {"debug_drain_captured_tx", &l_debug_drain_captured_tx},
        {"debug_get_nodes", &l_debug_get_nodes},
    }};
    dcs::pinCurrentModule(reinterpret_cast<const void*>(&luaopen_DatalinkBridge));
    lua_createtable(L, 0, static_cast<int>(kRegs.size()) + 1);
    setStr(L, "version", DCS_BRIDGE_VERSION);
    for (const auto& r : kRegs) {
        lua_pushcclosure(L, r.fn, 0);
        lua_setfield(L, -2, r.name);
    }
    return 1;
}
