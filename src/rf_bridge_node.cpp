#include "bridge_config.hpp"
#include "bridge_core.hpp"
#include "bridge_types.hpp"
#include "csv_utils.hpp"
#include "dcs_codec_adapter.hpp"
#include "dcs_sdk_abi.hpp"
#include "rtti_checker.hpp"
#include "shadow_vtable.hpp"
#include <malloc.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
extern "C" {
using lua_CFunction = int (*)(lua_State* L);
constexpr int kLuaTBoolean = 1, kLuaTNumber = 3, kLuaTString = 4, kLuaTTable = 5;
__declspec(dllimport) void lua_createtable(lua_State* L, int narr, int nrec);
__declspec(dllimport) void lua_getfield(lua_State* L, int idx, const char* k);
__declspec(dllimport) int lua_gettop(lua_State* L);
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
namespace MapCoordsSpace {
class MapCoords {
public:
    DCS_DLLIMPORT static void GetCoords(double lat_deg, double lon_deg, double& out_x, double& out_z);
    DCS_DLLIMPORT static void LatLon(double x, double z, double& out_lat_deg, double& out_lon_deg);
};
}  // namespace MapCoordsSpace
class wControl;
DCS_DLLIMPORT wControl* getGroup(const MovingObject* unit);
class wTime {
public:
    DCS_DLLIMPORT static double GetModelTime();
};
namespace dcs_bridge {
namespace {
using std::array; using std::size_t; using std::string; using std::string_view;
using std::uint8_t; using std::uint32_t; using std::uint64_t; using std::int32_t;
using std::int64_t; using std::vector; using std::optional; using std::memcpy;
using std::memset; using std::isfinite;
constexpr size_t kTransiverOwnerBytes = wDatalinkCommunicator::kTransiverOwnerSize;
constexpr size_t kStatusBytes = sizeof(DlinkNetSendTransiverStatusCmn);
constexpr size_t kDlCommBytes = sizeof(wDatalinkCommunicator);
constexpr double kLink16FreqHz = 1092500000.0, kLink16BwHz = 3000000.0;
constexpr double kSadlFreqHz = 422750000.0, kSadlBwHz = 20000.0;
constexpr double kRxSensitivityVm = 2.5e-6, kTxPowerW = 100.0;
constexpr double kAttachHalfExtentM = 25.0, kSenderHalfExtentM = 500.0;
constexpr double kStatsLogIntervalSec = 30.0, kAirborneSpeedThresholdMs = 20.0;
constexpr double kRecipientStaleSec = 60.0, kPosRefreshSec = 5.0;
constexpr double kRadToDeg = 57.295779513082320876;
constexpr double kMsToKnots = 1.9438444924406047, kMetersToFeet = 3.280839895013123;
constexpr int kMaxBoxCandidates = 64, kMaxFallbackCandidates = 4096;
constexpr size_t kObjectIdOffset = 0x1Cu, kLinkHostOffset = 0x100u;
enum DllSlot : size_t {
    kDllWRadio = 0, kDllEdCore = 1, kDllWorldGen = 2, kDllEdObjects = 3, kDllCount = 4,
};
constexpr const wchar_t* kDllNames[kDllCount] = {
    L"wRadio.dll", L"edCore.dll", L"WorldGeneral.dll", L"edObjects.dll",
};
struct CapturedFrame {
    ObjectID node_id = 0;
    TxChannel channel = TxChannel::Sadl;
    ObjectID sender_id = 0;
    string csv;
    double model_time = 0.0;
};
struct MailHashNode {
    MailHashNode* next;
    MailHashNode* prev;
    uint32_t msg_id, pad;
    void* handler;
};
struct DispatchEntry {
    void* runtime = nullptr;
    ObjectID node_id = 0;
    TxChannel channel = TxChannel::Sadl;
    void* orig_fn = nullptr;
    void* orig_send_const_fn = nullptr;
    void* orig_send_rvalue_fn = nullptr;
    bool owning = false;
};
struct ScopedFlag {
    bool& flag;
    bool prev;
    explicit ScopedFlag(bool& f) noexcept : flag(f), prev(f) { flag = true; }
    ~ScopedFlag() noexcept { flag = prev; }
    ScopedFlag(const ScopedFlag&) = delete;
    ScopedFlag& operator=(const ScopedFlag&) = delete;
};
struct EdMutexGuard {
    void* mutex_ptr = nullptr;
    void(__fastcall* unlock_fn)(void*) = nullptr;
    EdMutexGuard(void* mtx, void(__fastcall* lock)(void*), void(__fastcall* unlock)(void*)) noexcept
        : mutex_ptr(mtx), unlock_fn(unlock) { if (mutex_ptr && lock) lock(mutex_ptr); }
    ~EdMutexGuard() noexcept { if (mutex_ptr && unlock_fn) unlock_fn(mutex_ptr); }
    EdMutexGuard(const EdMutexGuard&) = delete;
    EdMutexGuard& operator=(const EdMutexGuard&) = delete;
};
struct ChannelMeta {
    DatalinkTypes dl_type;
    const char* label;
    double default_freq_hz, default_bw_hz, max_freq_hz, max_bw_hz;
    uint32_t mail_net_mask;
};
constexpr ChannelMeta channelMeta(TxChannel ch) noexcept {
    if (ch == TxChannel::Link16) {
        return {DATALINK_TYPE_LINK16, "Link-16", kLink16FreqHz, kLink16BwHz, 5.0e9, 5.0e8, 0x1Fu};
    }
    return {DATALINK_TYPE_SADL, "SADL", kSadlFreqHz, kSadlBwHz, 3.0e9, 5.0e7, 0x0Fu};
}
constexpr size_t coalIdx(int coalition) noexcept { return (coalition == kCoalitionBlue) ? 1u : 0u; }
constexpr size_t chIdx(TxChannel ch) noexcept { return (ch == TxChannel::Link16) ? 1u : 0u; }
inline bool tryFireTimer(double& last_sec, double now_sec, double interval_sec) noexcept {
    if (last_sec >= 0.0 && (now_sec - last_sec) < interval_sec) return false;
    last_sec = now_sec;
    return true;
}
inline bool isValidCoalition(int c) noexcept { return c == kCoalitionRed || c == kCoalitionBlue; }
inline bool isValidNetSpec(double freq_hz, double bw_hz, const ChannelMeta& m) noexcept {
    return isfinite(freq_hz) && freq_hz >= 1.0e6 && freq_hz <= m.max_freq_hz &&
           isfinite(bw_hz) && bw_hz >= 100.0 && bw_hz <= m.max_bw_hz;
}
inline bool isFiniteVec3(const osg::Vec3d& pt) noexcept {
    return isfinite(pt.x) && isfinite(pt.y) && isfinite(pt.z);
}
inline bool isFiniteVel(const osg::Vec3f* vel) noexcept {
    return vel && isfinite(vel->x) && isfinite(vel->y) && isfinite(vel->z);
}
inline double computeSpeedMs(const osg::Vec3f* vel) noexcept {
    if (!isFiniteVel(vel)) return 0.0;
    return std::sqrt(static_cast<double>(vel->x) * vel->x + static_cast<double>(vel->y) * vel->y +
                     static_cast<double>(vel->z) * vel->z);
}
inline double computeCourseDeg(const osg::Vec3f* vel) noexcept {
    if (!isFiniteVel(vel)) return 0.0;
    double deg = std::atan2(static_cast<double>(vel->z), static_cast<double>(vel->x)) * kRadToDeg;
    return (deg < 0.0) ? (deg + 360.0) : deg;
}
inline ObjectID readObjectId(const void* mo) noexcept {
    ObjectID id = 0u;
    memcpy(&id, static_cast<const std::byte*>(mo) + kObjectIdOffset, sizeof(id));
    return id;
}
inline string_view edView(const ed::string* s) noexcept {
    return (s && s->c_str() && s->size()) ? string_view(s->c_str(), s->size()) : "";
}
inline uint64_t fnv1a64Update(uint64_t h, const void* data, size_t len) noexcept {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (size_t i = 0u; i < len; ++i) {
        h ^= static_cast<uint64_t>(bytes[i]);
        h *= 1099511628211ull;
    }
    return h;
}
inline uint64_t fnv1a64(string_view sv) noexcept {
    return fnv1a64Update(14695981039346656037ull, sv.data(), sv.size());
}
bool statsChanged(const BridgeStats& a, const BridgeStats& b) noexcept {
    for (const auto& f : kStatFields) { if (a.*(f.member) != b.*(f.member)) return true; }
    return false;
}
string formatStats(const BridgeStats& s) {
    string out = "Stats(";
    for (size_t i = 0u; i < kStatFields.size(); ++i) {
        if (i > 0u) out.push_back(' ');
        out += formatStr("%s=%llu", kStatFields[i].name,
                         static_cast<unsigned long long>(s.*(kStatFields[i].member)));
    }
    out.push_back(')');
    return out;
}
using Mail0x13C9CallbackFn = void(__fastcall*)(ObjectID recipient_id, unsigned char dl_type,
                                               const datalink_msg& msg);
std::atomic<bool> g_process_terminating{false};
std::atomic<void*> g_mail_hook_runtime{nullptr};
std::atomic<Mail0x13C9CallbackFn> g_orig_mail_0x13c9_fn{nullptr};
inline bool isProcessTerminating() noexcept { return g_process_terminating.load(std::memory_order_acquire); }
// Function-local leaky singleton avoids cross-TU static destruction order UB at ExitProcess.
std::unordered_map<const void*, DispatchEntry>& commDispatchMap() {
    static auto* map = new std::unordered_map<const void*, DispatchEntry>();
    return *map;
}
bool lookupDispatch(const void* self, DispatchEntry& out) noexcept {
    auto& dispatch = commDispatchMap();
    if (const auto it = dispatch.find(self); it != dispatch.end() && it->second.runtime) {
        out = it->second;
        return true;
    }
    return false;
}
#define DCS_ENGINE_SYMBOLS(X) \
    X(kDllEdObjects, "?instance@viObjectManager@@2PEAV1@EA", pp_vi_obj_mgr, void**, true) \
    X(kDllWorldGen, "?globalWorldManager@@3PEAVWorldManager@@EA", pp_world_mgr, void**, false) \
    X(kDllEdCore, "?globalMail@@3PEAVServer@Mail@@EA", pp_global_mail, void**, false) \
    X(kDllEdCore, "?lock@mutex@ed@@QEAAXXZ", ed_mutex_lock, void(__fastcall*)(void*), false) \
    X(kDllEdCore, "?unlock@mutex@ed@@QEAAXXZ", ed_mutex_unlock, void(__fastcall*)(void*), false) \
    X(kDllEdCore, "??0LinkBase@@QEAA@XZ", link_ctor, void(__fastcall*)(void*), true) \
    X(kDllEdCore, "??1LinkBase@@QEAA@XZ", link_dtor, void(__fastcall*)(void*), true) \
    X(kDllEdCore, "?Set@LinkBase@@IEAAXPEAVLinkHost@@@Z", link_set, void(__fastcall*)(void*, void*), true) \
    X(kDllEdObjects, "?GetBoxList@viObjectManager@@QEAAHAEBVVec3f@osg@@0PEAPEAVviObject@@HI@Z", get_box_list, int(__fastcall*)(void*, const osg::Vec3f&, const osg::Vec3f&, void**, int, unsigned int), true) \
    X(kDllWorldGen, "?ID_OF_Human@WorldManager@@QEAAIXZ", id_of_human, ObjectID(__fastcall*)(void*), false) \
    X(kDllWorldGen, "?Coalition@MovingObject@@QEBA?BW4wcCoalitionName@@XZ", mo_coalition, const int(__fastcall*)(const void*), true) \
    X(kDllWorldGen, "?GetPoint@MovingObject@@UEAA?AVVec3d@osg@@XZ", mo_get_point, osg::Vec3d*(__fastcall*)(void*, osg::Vec3d*), true) \
    X(kDllWorldGen, "?IsDead@MovingObject@@UEBA_NXZ", mo_is_dead, bool(__fastcall*)(const void*), true) \
    X(kDllWorldGen, "?VectorVelocity@MovingObject@@UEBAAEBVVec3f@osg@@XZ", mo_velocity, const osg::Vec3f*(__fastcall*)(const void*), true) \
    X(kDllWorldGen, "?getName@MovingObject@@QEBAAEBV?$basic_string@D@ed@@XZ", mo_get_name, const ed::string*(__fastcall*)(const void*), true) \
    X(kDllWRadio, "??0wTransiverOwner@@QEAA@_N@Z", tr_ctor, void(__fastcall*)(void*, bool), true) \
    X(kDllWRadio, "??1wTransiverOwner@@UEAA@XZ", tr_dtor, void(__fastcall*)(void*), true) \
    X(kDllWRadio, "?setPosition@wTransiver@@UEAAXPEAVviObject@@@Z", tr_set_pos, void(__fastcall*)(void*, void*), true) \
    X(kDllWRadio, "?setDevices@wTransiver@@UEAAXNN@Z", tr_set_devices, void(__fastcall*)(void*, double, double), true) \
    X(kDllWRadio, "?setExactFrequency@wTransiver@@UEAAXN@Z", tr_set_exact_freq, void(__fastcall*)(void*, double), true) \
    X(kDllWRadio, "?setBandWidth@wTransiver@@UEAAXN@Z", tr_set_bw, void(__fastcall*)(void*, double), true) \
    X(kDllWRadio, "?setModulation@wTransiver@@UEAAXW4wModulation@@@Z", tr_set_mod, void(__fastcall*)(void*, int), true) \
    X(kDllWRadio, "?setUseFrequencySelectivity@wTransiver@@UEAAX_N0@Z", tr_set_freq_sel, void(__fastcall*)(void*, bool, bool), true) \
    X(kDllWRadio, "?setReceiverOnOff@wTransiver@@UEAAX_N@Z", tr_set_rx, void(__fastcall*)(void*, bool), true) \
    X(kDllWRadio, "?setTransmitterOnOff@wTransiver@@UEAAX_N@Z", tr_set_tx, void(__fastcall*)(void*, bool), true) \
    X(kDllWRadio, "?update@wTransiver@@UEAAXXZ", tr_update, void(__fastcall*)(void*), true) \
    X(kDllWRadio, "??0DlinkNetSendTransiverStatusCmn@@QEAA@W4DatalinkTypes@@V?$cPointerTemplate@VMovingObject@@@@@Z", status_ctor, void(__fastcall*)(void*, DatalinkTypes, cPointerTemplate<MovingObject>*), true) \
    X(kDllWRadio, "??0wDatalinkCommunicator@@QEAA@V?$cPointerTemplate@VMovingObject@@@@IIPEAVIwTransiver@@W4DatalinkTypes@@PEAVNetSendTransiverStatus@0@@Z", dl_ctor, void(__fastcall*)(void*, cPointerTemplate<MovingObject>*, unsigned int, unsigned int, void*, DatalinkTypes, void*), true) \
    X(kDllWRadio, "??1wDatalinkCommunicator@@UEAA@XZ", dl_dtor, void(__fastcall*)(void*), true) \
    X(kDllWRadio, "?send_msg@wDatalinkCommunicator@@UEAAXAEBUdatalink_msg@@@Z", dl_send_msg, void(__fastcall*)(void*, const datalink_msg&), true) \
    X(kDllWRadio, "?send_msg@wDatalinkCommunicator@@UEAAX$$QEAUdatalink_msg@@@Z", dl_send_msg_rvalue, void(__fastcall*)(void*, datalink_msg&&), false) \
    X(kDllWRadio, "?getCommunicator@wDatalinkCommunicator@@UEAAAEAVwCommunicator@@XZ", dl_get_comm, void*(__fastcall*)(void*), true) \
    X(kDllWRadio, "?getCommunicator@wNetDatalinkCommunicator@@UEAAAEAVwCommunicator@@XZ", net_dl_get_comm, void*(__fastcall*)(void*), false) \
    X(kDllWRadio, "?setEnabledReceiverBits@wDatalinkCommunicator@@UEAAXAEBV?$bitset@$0CA@@std@@@Z", dl_set_rx_bits, void(__fastcall*)(void*, const std::bitset<32>&), true) \
    X(kDllWRadio, "?setDefaultTransceiversBits@wCommunicator@@UEAAXAEBV?$bitset@$0CA@@std@@@Z", comm_set_default_bits, void(__fastcall*)(void*, const std::bitset<32>&), true) \
    X(kDllWRadio, "?getTransiver@wCommunicator@@QEBAPEAVIwTransiver@@H@Z", comm_get_transiver, void*(__fastcall*)(const void*, int), false) \
    X(kDllWRadio, "?addTransiver@wCommunicator@@UEAAXPEAVIwTransiver@@@Z", comm_add_transiver, void(__fastcall*)(void*, void*), false) \
    X(kDllWRadio, "?removeTransiver@wCommunicator@@UEAAXPEAVIwTransiver@@@Z", comm_remove_transiver, void(__fastcall*)(void*, void*), false) \
    X(kDllWRadio, "?getFrequency@wTransiver@@UEBANXZ", tr_get_freq, double(__fastcall*)(const void*), false) \
    X(kDllWRadio, "?getBandWidth@wTransiver@@UEBANXZ", tr_get_bw, double(__fastcall*)(const void*), false) \
    X(kDllWRadio, "?getModulation@wTransiver@@UEBA?AW4wModulation@@XZ", tr_get_mod, int(__fastcall*)(const void*), false) \
    X(kDllWRadio, "?sendAllTransceiversAsyncnet@wDatalinkCommunicator@@UEAAXH@Z", dl_send_all_tr_asyncnet, void(__fastcall*)(void*, int), false) \
    X(kDllWRadio, "?sendDlnkTransceiver@wCommMail@@SAXI_N0EEMMNMW4wModulation@@H@Z", send_dlnk_transceiver, void(__fastcall*)(ObjectID, bool, bool, unsigned char, unsigned char, float, float, double, float, int, int), false) \
    X(kDllWRadio, "?sendDlnkEnabledReceiversBits@wCommMail@@SAXIW4DatalinkTypes@@AEBV?$bitset@$0CA@@std@@H@Z", send_dlnk_rx_bits, void(__fastcall*)(ObjectID, DatalinkTypes, const std::bitset<32>&, int), false) \
    X(kDllWRadio, "?getDL_type@wDatalinkCommunicatorCmn@@QEBA?AW4DatalinkTypes@@XZ", dl_get_type, int(__fastcall*)(const void*), false) \
    X(kDllWRadio, "?receive_msg@wDatalinkCommunicator@@UEAAXAEBUdatalink_msg@@@Z", dl_recv_target, void*, true)
struct SymbolBindingDesc {
    size_t dll_idx;
    const char* symbol;
    size_t offset;
    bool required;
};
class DcsBridgeRuntime : public IEntityLookup, public ITxSink {
public:
    struct EngineBindings {
        array<HMODULE, kDllCount> modules{};
#define DCS_DECL_FIELD(dll, sym, field, type, req) std::type_identity_t<type> field = nullptr;
        DCS_ENGINE_SYMBOLS(DCS_DECL_FIELD)
#undef DCS_DECL_FIELD
        std::ptrdiff_t mo_get_dl_term_slot = -1;
        bool required_ready = false;
        bool ready() const noexcept { return required_ready; }
    };
    struct TransceiverSpec { double freq_hz = 0.0, bw_hz = 20000.0; int modulation = 0; };
    struct TerminalHandle {
        void* transiver = nullptr;
        void* status = nullptr;
        void* comm = nullptr;
        vector<void*> extra_transivers;
        bool owned = false, borrow_rejected = false;
        ShadowVtableHook hook;
    };
    struct BridgeNode {
        alignas(8) cPointerTemplate<MovingObject> unit_link{};
        ObjectID object_id = 0;
        int coalition = 0;
        bool unit_link_init = false;
        size_t slot = 0;
        string sanitized_callsign;
        double last_x = 0.0, last_y = 0.0, last_z = 0.0;
        double attach_model_time = 0.0, last_borrow_retry_time = 0.0;
        array<TerminalHandle, 2> terms{};
        BridgeNode() noexcept = default;
        BridgeNode(const BridgeNode&) = delete;
        BridgeNode& operator=(const BridgeNode&) = delete;
        TerminalHandle& term(TxChannel ch) noexcept { return terms[chIdx(ch)]; }
        const TerminalHandle& term(TxChannel ch) const noexcept { return terms[chIdx(ch)]; }
    };
    struct TrackedEntity {
        EntityInfo info;
        double x = 0.0, y = 0.0, z = 0.0, last_pos_sec = -1.0, last_seen_sec = -1.0;
        bool in_mission = false, has_pos = false, seen_l16 = false, seen_sadl = false;
    };
    struct MissionState {
        bool mission_active = false, fallback_scan_done = false, has_model_time = false;
        double current_model_time = 0.0, last_step_sec = -1.0, last_stats_log_sec = -1.0;
        double last_net_sync_sec = -1.0, last_mp_sadl_adv_sec = -1.0;
        bool logged_mp_sadl_adv = false;
        BridgeStats last_logged_stats{};
        array<array<vector<TransceiverSpec>, 2>, 2> nets{};
        uint32_t slot_used_mask = 0u, active_players = 0u;
        bool in_bridge_send = false;
        ObjectID last_resolved_sender_id = 0u;
    };
    template <size_t NumSets>
    class TimedHashDedup {
        static_assert((NumSets & (NumSets - 1u)) == 0u, "NumSets must be a power of 2");
        static constexpr size_t kWays = 4u;
    public:
        void clear() noexcept { for (auto& bucket : sets_) bucket.fill(Entry{}); }
        bool seenOrRecord(uint64_t key, double now_sec, double window_sec) noexcept {
            auto& bucket = sets_[static_cast<size_t>(key) & (NumSets - 1u)];
            size_t victim = 0u;
            double oldest = bucket[0].model_time;
            for (size_t i = 0u; i < kWays; ++i) {
                auto& e = bucket[i];
                if (e.valid && std::abs(now_sec - e.model_time) > window_sec) e.valid = false;
                if (e.valid && e.key_hash == key) return true;
                if (!e.valid) victim = i;
                else if (bucket[victim].valid && e.model_time < oldest) {
                    oldest = e.model_time;
                    victim = i;
                }
            }
            bucket[victim] = Entry{key, now_sec, true};
            return false;
        }
    private:
        struct Entry { uint64_t key_hash = 0u; double model_time = 0.0; bool valid = false; };
        array<array<Entry, kWays>, NumSets> sets_{};
    };
    static constexpr size_t kMaxCapturedFrames = 64u, kMaxExtraTransivers = 7u;
    static constexpr int kMaxChannelTransivers = 8;
    static constexpr double kRxDedupWindowSec = 0.20, kMailTxDedupWindowSec = 0.50;
    static constexpr double kBorrowUpgradeWindowSec = 20.0, kBorrowUpgradeIntervalSec = 1.0;
    static constexpr double kNetSyncIntervalSec = 1.0, kMpSadlAdvIntervalSec = 4.0;
    static constexpr size_t kRxDedupSets = 128u, kMailTxDedupSets = 64u;
    DcsBridgeRuntime() : core_(cfg_, codec_, *this, *this) {
        resetDatalinkMsg(scratch_msg_);
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) qpc_freq_ = freq.QuadPart;
        core_.setDiagnosticLogger([](string_view line) { dcsLog(line); });
    }
    ~DcsBridgeRuntime() { onMissionStop(); }
    DcsBridgeRuntime(const DcsBridgeRuntime&) = delete;
    DcsBridgeRuntime& operator=(const DcsBridgeRuntime&) = delete;
    const BridgeConfig& config() const noexcept { return cfg_; }
    const BridgeStats& stats() const noexcept { return core_.stats(); }
    const std::unordered_map<ObjectID, std::unique_ptr<BridgeNode>>& nodes() const noexcept {
        return nodes_;
    }
    static void resetDatalinkMsg(datalink_msg& msg) noexcept {
        memset(&msg, 0, sizeof(msg));
        msg.message.storage.sso_buf[0] = '\0';
        msg.message.length = 0u;
        msg.message.capacity = 15u;
    }
    void prepareDatalinkMsg(datalink_msg& msg, ObjectID sender_id, string_view csv) noexcept {
        msg.senderID = sender_id;
        memset(msg._unknown_0x04, 0, sizeof(msg._unknown_0x04));
        msg.is_text_info = true;
        memset(msg._pad_0x76, 0, sizeof(msg._pad_0x76));
        memset(msg._unknown_0x98, 0, sizeof(msg._unknown_0x98));
        codec_.assignEdString(msg.message, csv);
    }
    void recordCapturedFrame(bool is_tx, ObjectID node_id, TxChannel ch,
                             ObjectID sender_id, string_view csv) {
        if (!cfg_.enable_test_hooks) return;
        auto& q = captured_[is_tx ? 1u : 0u];
        if (q.size() >= kMaxCapturedFrames) q.erase(q.begin());
        q.push_back(CapturedFrame{node_id, ch, sender_id, string(csv), m_.current_model_time});
    }
    void clearCapturedFrames() noexcept {
        for (auto& q : captured_) {
            q.clear();
            q.shrink_to_fit();
        }
    }
    bool refreshBindings() noexcept {
        array<HMODULE, kDllCount> cur{};
        bool any_changed = false, all_loaded = true;
        for (size_t i = 0u; i < kDllCount; ++i) {
            cur[i] = GetModuleHandleW(kDllNames[i]);
            any_changed = any_changed || (cur[i] != api_.modules[i]);
            if (!cur[i]) all_loaded = false;
        }
        if (cur[kDllEdCore] != api_.modules[kDllEdCore]) resetDatalinkMsg(scratch_msg_);
        if (any_changed) clearRttiCache();
        if (!any_changed && api_.ready()) return true;
        api_ = EngineBindings{};
        api_.modules = cur;
        static constexpr SymbolBindingDesc kSymbols[] = {
#define DCS_SYM_DESC(dll, sym, field, type, req) {dll, sym, offsetof(EngineBindings, field), req},
            DCS_ENGINE_SYMBOLS(DCS_SYM_DESC)
#undef DCS_SYM_DESC
        };
        bool required_ok = all_loaded;
        auto* dst_base = reinterpret_cast<std::byte*>(&api_);
        for (const auto& desc : kSymbols) {
            void* addr = api_.modules[desc.dll_idx] ? reinterpret_cast<void*>(
                                   GetProcAddress(api_.modules[desc.dll_idx], desc.symbol)) : nullptr;
            if (desc.required && !addr) required_ok = false;
            memcpy(dst_base + desc.offset, &addr, sizeof(addr));
        }
        api_.required_ready = required_ok;
        resolveGetDatalinkTerminalSlot();
        return api_.ready();
    }
    void resetMissionRuntimeState() noexcept {
        m_ = MissionState{};
        rx_dedup_.clear();
        mail_tx_dedup_.clear();
    }
    void onMissionStart(bool is_multiplayer) {
        onMissionStop();
        sim_thread_id_ = GetCurrentThreadId();
        if (!cfg_.enable_test_hooks) clearCapturedFrames();
        is_multiplayer_ = is_multiplayer;
        m_.mission_active = true;
        codec_ready_ = false;
        if (!refreshBindings()) {
            dcsLog("onMissionStart: required DCS engine symbols unavailable; bridging disabled");
            return;
        }
        codec_.refreshModuleHandles();
        string report;
        codec_ready_ = codec_.runCodecSelfTest(report);
        if (!codec_ready_) return;
        core_.reset();
        if (is_multiplayer_) installMail0x13C9Hook();
        dcsLog(is_multiplayer_ ? "Started in MP mode" : "Started in SP mode");
    }
    void onMissionStop() {
        if (isProcessTerminating()) {
            for (auto& [id, node] : nodes_) {
                (void)id;
                node->term(TxChannel::Link16).hook.abandon();
                node->term(TxChannel::Sadl).hook.abandon();
            }
            nodes_.clear();
            void* expected = this;
            g_mail_hook_runtime.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
            m_.mission_active = false;
            return;
        }
        restoreMail0x13C9Hook();
        detachAllNodes();
        entities_.clear();
        clearCapturedFrames();
        core_.reset();
        resetMissionRuntimeState();
    }
    void handleModelTimeRewind(double now_sec) noexcept {
        if (!isfinite(now_sec)) return;
        if (m_.has_model_time && now_sec < m_.current_model_time) {
            std::erase_if(entities_, [](const auto& kv) { return !kv.second.in_mission; });
            for (auto& [id, e] : entities_) {
                (void)id;
                e.has_pos = e.seen_l16 = e.seen_sadl = false;
                e.last_pos_sec = e.last_seen_sec = -1.0;
            }
            rx_dedup_.clear();
            mail_tx_dedup_.clear();
            m_.last_step_sec = m_.last_stats_log_sec = -1.0;
            m_.last_net_sync_sec = m_.last_mp_sadl_adv_sec = -1.0;
        }
        m_.has_model_time = true;
        m_.current_model_time = now_sec;
    }
    void configure(const BridgeConfig& cfg) {
        cfg_ = cfg;
        normalizeConfig(cfg_);
        if (!cfg_.enable_test_hooks) clearCapturedFrames();
        core_.configure(cfg_);
    }
    bool debugInject(ObjectID node_object_id, TxChannel channel, ObjectID sender_object_id,
                     string_view raw_csv, bool is_tx, string& out_error) {
        out_error.clear();
        auto fail = [&](const char* msg) { out_error = msg; return false; };
        if (!cfg_.enable_test_hooks) return fail("test hooks disabled");
        if (!m_.mission_active) return fail("mission not active");
        if (!codec_ready_) return fail("codec not ready");
        if (raw_csv.empty()) return fail("empty csv");
        auto it = nodes_.find(node_object_id);
        if (it == nodes_.end()) return fail("unknown bacn node");
        if (!is_tx) {
            void* const comm = it->second->term(channel).comm;
            if (!comm) return fail("terminal comm unavailable");
            DispatchEntry entry{};
            if (!lookupDispatch(comm, entry)) return fail("terminal dispatch missing");
            if (!refreshBindings()) return fail("engine bindings unavailable");
            prepareDatalinkMsg(scratch_msg_, sender_object_id, raw_csv);
            ingestCommFrame(entry, scratch_msg_, false, false);
            return true;
        }
        if (!refreshBindings()) return fail("engine bindings unavailable");
        TxEnvelope env{TxPriority::MiniSpiAndHostileGround, channel, sender_object_id, string(raw_csv)};
        send(node_object_id, env);
        return true;
    }
    vector<CapturedFrame> debugDrainCaptured(bool is_tx) {
        if (!cfg_.enable_test_hooks) return {};
        vector<CapturedFrame> out;
        out.swap(captured_[is_tx ? 1u : 0u]);
        return out;
    }
    template <int MaxCands = kMaxBoxCandidates, typename Visitor>
    void forEachMovingObjectInBox(double x, double z, double y_min, double y_max,
                                  double xz_half_extent_m, Visitor&& visitor) const noexcept {
        if (!api_.ready() || !api_.pp_vi_obj_mgr || !*api_.pp_vi_obj_mgr ||
            !isfinite(x) || !isfinite(z) || !isfinite(y_min) || !isfinite(y_max)) { return; }
        const float hx = static_cast<float>(xz_half_extent_m);
        const osg::Vec3f min_pt{static_cast<float>(x) - hx, static_cast<float>(y_min),
                                static_cast<float>(z) - hx};
        const osg::Vec3f max_pt{static_cast<float>(x) + hx, static_cast<float>(y_max),
                                static_cast<float>(z) + hx};
        vector<void*> heap_cands;
        void* stack_cands[kMaxBoxCandidates]{};
        void** cands = stack_cands;
        if constexpr (MaxCands > kMaxBoxCandidates) {
            heap_cands.assign(static_cast<size_t>(MaxCands), nullptr);
            cands = heap_cands.data();
        }
        const int count = api_.get_box_list(*api_.pp_vi_obj_mgr, min_pt, max_pt,
                                            cands, MaxCands, 0xFFFFFFFFu);
        for (int i = 0; i < count && i < MaxCands; ++i) {
            if (cands[i] && isMovingObjectRtti(cands[i]) && !visitor(cands[i])) return;
        }
    }
    void* findMovingObjectInBox(ObjectID id, double x, double z, double y_min, double y_max,
                                double xz_half_extent_m,
                                bool* out_confirmed_dead = nullptr) const noexcept {
        if (out_confirmed_dead) *out_confirmed_dead = false;
        void* found = nullptr;
        forEachMovingObjectInBox(x, z, y_min, y_max, xz_half_extent_m, [&](void* obj) {
            if (readObjectId(obj) != id) return true;
            if (api_.mo_is_dead(obj)) {
                if (out_confirmed_dead) *out_confirmed_dead = true;
                return false;
            }
            found = obj;
            return false;
        });
        return found;
    }
    void* findClosestMovingObjectInBox(double x, double z, double y_min, double y_max,
                                       double xz_half_extent_m,
                                       int exclude_coalition = 0) const noexcept {
        void* best_obj = nullptr;
        double best_dist_sq = xz_half_extent_m * xz_half_extent_m;
        forEachMovingObjectInBox(x, z, y_min, y_max, xz_half_extent_m, [&](void* obj) {
            if (api_.mo_is_dead(obj) || readObjectId(obj) == 0u) return true;
            const int c = api_.mo_coalition(obj);
            if (!isValidCoalition(c) || (exclude_coalition != 0 && c == exclude_coalition)) return true;
            osg::Vec3d pt{};
            api_.mo_get_point(obj, &pt);
            if (!isFiniteVec3(pt)) return true;
            const double dist_sq = (pt.x - x) * (pt.x - x) + (pt.z - z) * (pt.z - z);
            if (dist_sq <= best_dist_sq) { best_dist_sq = dist_sq; best_obj = obj; }
            return true;
        });
        return best_obj;
    }
    bool refreshEntityPos(ObjectID id, TrackedEntity& ce, double half_ext_m,
                          bool* out_confirmed_dead = nullptr) {
        bool dead = false;
        void* mo = findMovingObjectInBox(id, ce.x, ce.z, -5000.0, 30000.0, half_ext_m, &dead);
        if (out_confirmed_dead) *out_confirmed_dead = dead;
        if (!mo) return false;
        const int coal = api_.mo_coalition(mo);
        if (!isValidCoalition(coal)) return false;
        cacheEntityFromPointer(mo, id, coal, m_.current_model_time, std::nullopt);
        return true;
    }
    void bindLinkBase(void* link_mem, void* moving_obj) const noexcept {
        memset(link_mem, 0, sizeof(cPointerTemplate<MovingObject>));
        api_.link_ctor(link_mem);
        api_.link_set(link_mem, static_cast<std::byte*>(moving_obj) + kLinkHostOffset);
    }
    void destroyUnitLink(BridgeNode& node) noexcept {
        if (!node.unit_link_init) return;
        if (api_.link_dtor) api_.link_dtor(&node.unit_link);
        node.unit_link_init = false;
    }
    void* resolveNodeObject(const BridgeNode& node) const noexcept {
        if (!node.unit_link_init) return nullptr;
        void* host = nullptr;
        memcpy(&host, reinterpret_cast<const std::byte*>(&node.unit_link) + 0x10u, sizeof(host));
        return host ? (static_cast<std::byte*>(host) - kLinkHostOffset) : nullptr;
    }
    optional<size_t> allocSlot() noexcept {
        for (size_t i = 0u; i < kMaxBridgeSlots; ++i) {
            const uint32_t bit = 1u << static_cast<unsigned>(i);
            if ((m_.slot_used_mask & bit) == 0u) { m_.slot_used_mask |= bit; return i; }
        }
        return std::nullopt;
    }
    void releaseSlot(size_t slot) noexcept {
        if (slot < kMaxBridgeSlots) m_.slot_used_mask &= ~(1u << static_cast<unsigned>(slot));
    }
    void* allocConfiguredTransiver(void* moving_obj, const TransceiverSpec& spec,
                                   bool enable_io) noexcept {
        if (!moving_obj || !api_.ready()) return nullptr;
        void* tr = _aligned_malloc(kTransiverOwnerBytes, 16u);
        if (!tr) return nullptr;
        memset(tr, 0, kTransiverOwnerBytes);
        api_.tr_ctor(tr, false);
        api_.tr_set_pos(tr, moving_obj);
        api_.tr_set_devices(tr, kRxSensitivityVm, kTxPowerW);
        api_.tr_set_exact_freq(tr, spec.freq_hz);
        api_.tr_set_bw(tr, spec.bw_hz);
        api_.tr_set_mod(tr, spec.modulation);
        api_.tr_set_freq_sel(tr, false, false);
        if (enable_io) {
            api_.tr_set_rx(tr, true);
            api_.tr_set_tx(tr, true);
            api_.tr_update(tr);
        }
        return tr;
    }
    void shutdownAndFreeTransiver(void* tr, bool disable_io) noexcept {
        if (!tr) return;
        if (disable_io && api_.tr_set_tx && api_.tr_set_rx) {
            api_.tr_set_tx(tr, false);
            api_.tr_set_rx(tr, false);
        }
        if (api_.tr_dtor) api_.tr_dtor(tr);
        _aligned_free(tr);
    }
    void applyReceiverCountMask(TerminalHandle& term, void* wcomm, int count) const noexcept {
        const uint32_t bits = (count > 0 && count <= kMaxChannelTransivers)
                ? ((1u << static_cast<unsigned>(count)) - 1u) : 0u;
        const std::bitset<32> mask(bits);
        api_.dl_set_rx_bits(term.comm, mask);
        if (wcomm) api_.comm_set_default_bits(wcomm, mask);
        if (!term.owned && is_multiplayer_ && api_.dl_send_all_tr_asyncnet) {
            api_.dl_send_all_tr_asyncnet(term.comm, 0);
        }
    }
    int collectCommFreqs(void* wcomm, double* out_freqs) const noexcept {
        int count = 0;
        for (int idx = 0; idx < kMaxChannelTransivers; ++idx) {
            void* tr = api_.comm_get_transiver(wcomm, idx);
            if (!tr) break;
            out_freqs[count++] = api_.tr_get_freq(tr);
        }
        return count;
    }
    void* queryUnitRawDatalinkTerminal(void* moving_obj, DatalinkTypes dl_type) const noexcept {
        if (!moving_obj || api_.mo_get_dl_term_slot < 40 ||
            !isReadableMemory(moving_obj, sizeof(void*))) { return nullptr; }
        void* const* mo_vtab = *reinterpret_cast<void* const* const*>(moving_obj);
        if (!mo_vtab) return nullptr;
        const ModuleBounds mo_bounds = queryModuleBoundsForAddress(mo_vtab);
        if (!mo_bounds.base || !mo_bounds.contains(&mo_vtab[api_.mo_get_dl_term_slot], sizeof(void*)) ||
            !isExecutableCodePointer(mo_vtab[api_.mo_get_dl_term_slot])) { return nullptr; }
        using GetDlTermFn = void*(__fastcall*)(const void*, unsigned char);
        void* term = reinterpret_cast<GetDlTermFn>(mo_vtab[api_.mo_get_dl_term_slot])(
            moving_obj, static_cast<unsigned char>(dl_type));
        return (term && isReadableMemory(term, sizeof(void*))) ? term : nullptr;
    }
    bool validateDatalinkTerminal(void* term, DatalinkTypes dl_type, bool allow_net,
                                  ModuleBounds& out_bounds, bool& out_is_net) const noexcept {
        out_bounds = {};
        out_is_net = false;
        if (!term || !api_.dl_get_type || !isReadableMemory(term, sizeof(void*))) return false;
        out_bounds = queryModuleBoundsForAddress(*reinterpret_cast<void* const*>(term));
        if (!out_bounds.base) return false;
        if (allow_net && hasMsvcRttiBase(term, ".?AVwNetDatalinkCommunicator@@", out_bounds)) {
            out_is_net = true;
        } else if (!hasMsvcRttiBase(term, ".?AVwDatalinkCommunicator@@", out_bounds) &&
                   !hasMsvcRttiBase(term, ".?AVwDatalinkCommunicatorCmn@@", out_bounds)) {
            return false;
        }
        return api_.dl_get_type(term) == static_cast<int>(dl_type);
    }
    bool createOwnedTerminal(TerminalHandle& out, void* moving_obj, DatalinkTypes dl_type,
                             double freq_hz, double bandwidth_hz, ObjectID node_id,
                             TxChannel channel) noexcept {
        out = TerminalHandle{};
        out.transiver = allocConfiguredTransiver(
            moving_obj, TransceiverSpec{freq_hz, bandwidth_hz, 0}, false);
        out.status = _aligned_malloc(kStatusBytes, alignof(DlinkNetSendTransiverStatusCmn));
        out.comm = _aligned_malloc(kDlCommBytes, 16u);
        if (!out.transiver || !out.status || !out.comm) {
            if (out.comm) _aligned_free(out.comm);
            if (out.status) _aligned_free(out.status);
            shutdownAndFreeTransiver(out.transiver, false);
            out = TerminalHandle{};
            return false;
        }
        memset(out.status, 0, kStatusBytes);
        memset(out.comm, 0, kDlCommBytes);
        out.owned = true;
        alignas(8) cPointerTemplate<MovingObject> status_link{}, comm_link{};
        bindLinkBase(&status_link, moving_obj);
        api_.status_ctor(out.status, dl_type, &status_link);
        bindLinkBase(&comm_link, moving_obj);
        api_.dl_ctor(out.comm, &comm_link, COMM_NET_FLAG_DATALINK, COMM_NET_FLAG_DATALINK,
                     out.transiver, dl_type, out.status);
        const ModuleBounds owner_bounds =
            queryModuleBoundsForAddress(*reinterpret_cast<void* const*>(out.comm));
        if (!out.hook.install(out.comm, api_.dl_recv_target,
                              reinterpret_cast<void*>(&DcsBridgeRuntime::onReceiveThunk),
                              owner_bounds)) {
            dcsLog("Failed to install shadow vtable hook on owned wDatalinkCommunicator");
            destroyTerminal(out);
            return false;
        }
        commDispatchMap()[out.comm] = DispatchEntry{
            this, node_id, channel, api_.dl_recv_target, nullptr, nullptr, true};
        api_.tr_set_rx(out.transiver, true);
        api_.tr_update(out.transiver);
        api_.tr_set_tx(out.transiver, true);
        applyReceiverCountMask(out, api_.dl_get_comm(out.comm), 1);
        return true;
    }
    void resolveGetDatalinkTerminalSlot() noexcept {
        if (api_.mo_get_dl_term_slot >= 40) return;
        HMODULE h_transport = GetModuleHandleW(L"Transport.dll");
        if (!h_transport) return;
        auto* vtab = reinterpret_cast<void* const*>(
            GetProcAddress(h_transport, "??_7woCar@@6BviObject@@@"));
        auto* target_fn = reinterpret_cast<void*>(GetProcAddress(h_transport,
                           "?getDatalinkTerminal@woCar@@UEBAPEAVIwDatalinkTerminal@@E@Z"));
        if (!vtab || !target_fn) return;
        const ModuleBounds bounds = queryModuleBoundsForAddress(target_fn);
        if (!bounds.base) return;
        std::ptrdiff_t matched_slot = -1;
        int match_count = 0;
        for (std::ptrdiff_t slot = 0;
             slot < 96 && bounds.contains(&vtab[slot], sizeof(void*)); ++slot) {
            if (vtab[slot] == target_fn) { matched_slot = slot; ++match_count; }
        }
        if (match_count == 1 && matched_slot >= 40 && matched_slot <= 80) {
            api_.mo_get_dl_term_slot = matched_slot;
            dcsLog(formatStr("Resolved MovingObject::getDatalinkTerminal vtable slot=%lld",
                             static_cast<long long>(matched_slot)));
        }
    }
    bool tryBorrowTerminal(TerminalHandle& out, void* moving_obj, ObjectID node_id,
                           DatalinkTypes dl_type, TxChannel channel,
                           bool* out_permanent_reject = nullptr) noexcept {
        out = TerminalHandle{};
        void* existing = queryUnitRawDatalinkTerminal(moving_obj, dl_type);
        if (!existing || commDispatchMap().contains(existing)) return false;
        ModuleBounds owner_bounds{};
        bool is_net = false;
        if (!validateDatalinkTerminal(existing, dl_type, false, owner_bounds, is_net)) return false;
        const char* label = channelMeta(channel).label;
        if (!out.hook.install(existing, api_.dl_recv_target,
                              reinterpret_cast<void*>(&DcsBridgeRuntime::onReceiveThunk),
                              owner_bounds)) {
            if (out_permanent_reject) *out_permanent_reject = true;
            dcsLog(formatStr(
                "Borrowed %s terminal on unit %u overrides receive_msg or crosses bounds; skipping",
                label, node_id));
            return false;
        }
        void* orig_send_const = nullptr, *orig_send_rvalue = nullptr;
        const bool hc = api_.dl_send_msg && out.hook.hookAdditionalSlot(
            reinterpret_cast<void*>(api_.dl_send_msg),
            reinterpret_cast<void*>(&DcsBridgeRuntime::onSendConstThunk), &orig_send_const);
        const bool hr = api_.dl_send_msg_rvalue && out.hook.hookAdditionalSlot(
            reinterpret_cast<void*>(api_.dl_send_msg_rvalue),
            reinterpret_cast<void*>(&DcsBridgeRuntime::onSendRvalueThunk), &orig_send_rvalue);
        out.comm = existing;
        out.owned = false;
        commDispatchMap()[out.comm] = DispatchEntry{
            this, node_id, channel, api_.dl_recv_target, orig_send_const, orig_send_rvalue, false};
        dcsLog(formatStr("Borrowed existing %s terminal on unit %u (send_const=%d send_rvalue=%d)",
                         label, node_id, hc ? 1 : 0, hr ? 1 : 0));
        return true;
    }
    bool attachOrUpgradeChannel(TerminalHandle& term, void* moving_obj, ObjectID node_id,
                                TxChannel channel, bool is_upgrade) noexcept {
        if (is_upgrade && (!term.owned || term.borrow_rejected)) return false;
        const ChannelMeta meta = channelMeta(channel);
        TerminalHandle candidate{};
        bool rejected = term.borrow_rejected;
        if (tryBorrowTerminal(candidate, moving_obj, node_id, meta.dl_type, channel, &rejected)) {
            if (is_upgrade) {
                destroyTerminal(term, true);
                dcsLog(formatStr("Upgraded BACN node id=%u %s terminal to borrowed",
                                 node_id, meta.label));
            }
            term = std::move(candidate);
            return true;
        }
        if (is_upgrade) { term.borrow_rejected = rejected; return false; }
        if (!createOwnedTerminal(term, moving_obj, meta.dl_type, meta.default_freq_hz,
                                 meta.default_bw_hz, node_id, channel)) { return false; }
        term.borrow_rejected = rejected;
        return true;
    }
    void updateTerminalPositions(TerminalHandle& term, void* moving_obj) const noexcept {
        auto refresh = [&](void* tr) {
            if (!tr) return;
            api_.tr_set_pos(tr, moving_obj);
            api_.tr_update(tr);
        };
        if (term.owned) refresh(term.transiver);
        for (void* extra_tr : term.extra_transivers) refresh(extra_tr);
    }
    void* findMail0x13C9HandlerLocked(std::byte* srv_bytes, void* match_handler) const noexcept {
        if (!isReadableMemory(srv_bytes + 0x40u, 2u * sizeof(void*))) return nullptr;
        const auto* head = *reinterpret_cast<MailHashNode* const*>(srv_bytes + 0x40u);
        const size_t count = *reinterpret_cast<const size_t*>(srv_bytes + 0x48u);
        if (!head || !count || count > 4096u || !isReadableMemory(head, sizeof(MailHashNode))) {
            return nullptr;
        }
        const MailHashNode* cur = head->next;
        for (size_t steps = 0u; cur && cur != head && steps < count; ++steps) {
            if (!isReadableMemory(cur, sizeof(MailHashNode))) return nullptr;
            if (cur->msg_id == 0x13C9u && cur->handler &&
                (!match_handler || cur->handler == match_handler)) { return cur->handler; }
            cur = cur->next;
        }
        return nullptr;
    }
    void installMail0x13C9Hook() noexcept {
        if (mail_hook_installed_ || mail_hook_failed_ || !api_.pp_global_mail ||
            !*api_.pp_global_mail || !api_.ed_mutex_lock || !api_.ed_mutex_unlock ||
            !api_.modules[kDllEdCore] || !api_.modules[kDllWRadio]) { return; }
        auto fail = [&](const char* msg) { dcsLog(msg); mail_hook_failed_ = true; };
        void* srv = *api_.pp_global_mail;
        void* const* srv_vtab = *reinterpret_cast<void* const* const*>(srv);
        if (!srv_vtab) { mail_hook_failed_ = true; return; }
        const ModuleBounds edcore_bounds = queryModuleBoundsForAddress(srv_vtab);
        if (!edcore_bounds.base ||
            reinterpret_cast<HMODULE>(edcore_bounds.base) != api_.modules[kDllEdCore] ||
            !edcore_bounds.contains(&srv_vtab[4], sizeof(void*)) || !srv_vtab[4]) {
            return fail("MP 0x13C9 mail hook skipped: globalMail vtable validation failed");
        }
        using GetFlagsFn = unsigned int(__fastcall*)(void*, unsigned int, unsigned int);
        const unsigned int flags = reinterpret_cast<GetFlagsFn>(srv_vtab[4])(srv, 0x13C9u, 0u);
        if (flags != 0x8000u) {
            dcsLog(formatStr("MP 0x13C9 mail hook deferred: flags=0x%x", flags));
            return;
        }
        auto* srv_bytes = static_cast<std::byte*>(srv);
        EdMutexGuard lock(srv_bytes + 0x08u, api_.ed_mutex_lock, api_.ed_mutex_unlock);
        void* handler = findMail0x13C9HandlerLocked(srv_bytes, nullptr);
        if (!handler || !isReadableMemory(handler, 0x28u)) {
            return fail("MP 0x13C9 mail hook skipped: handler entry not found or invalid");
        }
        auto* h_bytes = static_cast<std::byte*>(handler);
        const ModuleBounds wradio_bounds =
            queryModuleBoundsForAddress(*reinterpret_cast<void* const*>(h_bytes));
        if (!wradio_bounds.base ||
            reinterpret_cast<HMODULE>(wradio_bounds.base) != api_.modules[kDllWRadio]) {
            return fail("MP 0x13C9 mail hook skipped: handler vptr not in wRadio.dll");
        }
        if (*reinterpret_cast<const uint32_t*>(h_bytes + 0x0Cu) != 0x13C9u ||
            *reinterpret_cast<const uint32_t*>(h_bytes + 0x10u) != 0x8000u) {
            return fail("MP 0x13C9 mail hook skipped: handler id/flags mismatch");
        }
        auto* fn_slot = reinterpret_cast<PVOID*>(h_bytes + 0x20u);
        const auto existing_fn = reinterpret_cast<Mail0x13C9CallbackFn>(*fn_slot);
        if (existing_fn == &DcsBridgeRuntime::onMail0x13C9Thunk) {
            mail_0x13c9_handler_ = handler;
            g_mail_hook_runtime.store(this, std::memory_order_release);
            mail_hook_installed_ = true;
            return;
        }
        if (!wradio_bounds.contains(reinterpret_cast<const void*>(existing_fn), 1u)) {
            return fail("MP 0x13C9 mail hook skipped: callback pointer outside wRadio.dll");
        }
        mail_0x13c9_handler_ = handler;
        g_orig_mail_0x13c9_fn.store(existing_fn, std::memory_order_release);
        g_mail_hook_runtime.store(this, std::memory_order_release);
        InterlockedExchangePointer(
            fn_slot, reinterpret_cast<PVOID>(&DcsBridgeRuntime::onMail0x13C9Thunk));
        mail_hook_installed_ = true;
        dcsLog("Installed MP 0x13C9 datalink mail hook");
    }
    void restoreMail0x13C9Hook() noexcept {
        const Mail0x13C9CallbackFn orig_fn = g_orig_mail_0x13c9_fn.load(std::memory_order_acquire);
        if (mail_hook_installed_ && mail_0x13c9_handler_ && orig_fn && api_.pp_global_mail &&
            isReadableMemory(api_.pp_global_mail, sizeof(void*)) && *api_.pp_global_mail &&
            api_.ed_mutex_lock && api_.ed_mutex_unlock) {
            auto* srv_bytes = static_cast<std::byte*>(*api_.pp_global_mail);
            EdMutexGuard lock(srv_bytes + 0x08u, api_.ed_mutex_lock, api_.ed_mutex_unlock);
            if (findMail0x13C9HandlerLocked(srv_bytes, mail_0x13c9_handler_) &&
                isReadableMemory(mail_0x13c9_handler_, 0x28u)) {
                auto* fn_slot = reinterpret_cast<PVOID*>(
                    static_cast<std::byte*>(mail_0x13c9_handler_) + 0x20u);
                if (*fn_slot == reinterpret_cast<PVOID>(&DcsBridgeRuntime::onMail0x13C9Thunk)) {
                    InterlockedExchangePointer(fn_slot, reinterpret_cast<PVOID>(orig_fn));
                }
            }
        }
        mail_hook_installed_ = mail_hook_failed_ = false;
        mail_0x13c9_handler_ = nullptr;
        void* expected = this;
        g_mail_hook_runtime.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
        rx_dedup_.clear();
        mail_tx_dedup_.clear();
    }
    static uint64_t hashDedupKey(uint64_t a, TxChannel channel, uint64_t b, string_view csv) noexcept {
        uint64_t h = 14695981039346656037ull;
        const auto ch = static_cast<uint8_t>(channel);
        h = fnv1a64Update(h, &a, sizeof(a));
        h = fnv1a64Update(h, &ch, sizeof(ch));
        h = fnv1a64Update(h, &b, sizeof(b));
        return fnv1a64Update(h, csv.data(), csv.size());
    }
    bool allowMailTx(int coalition, TxChannel ch, uint64_t target_key, string_view csv) noexcept {
        const uint64_t h = hashDedupKey(static_cast<uint64_t>(coalition), ch, target_key, csv);
        if (mail_tx_dedup_.seenOrRecord(h, m_.current_model_time, kMailTxDedupWindowSec) &&
            cfg_.dedup_mp_mail_across_nodes) {
            core_.recordDedupedMultiBacn();
            return false;
        }
        return true;
    }
    void destroyExtraTransivers(TerminalHandle& term, bool remove_from_comm) noexcept {
        if (term.extra_transivers.empty()) return;
        void* wcomm = (remove_from_comm && term.comm && api_.dl_get_comm && api_.comm_remove_transiver)
                          ? api_.dl_get_comm(term.comm) : nullptr;
        for (void* extra_tr : term.extra_transivers) {
            if (!extra_tr) continue;
            if (wcomm) api_.comm_remove_transiver(wcomm, extra_tr);
            shutdownAndFreeTransiver(extra_tr, true);
        }
        term.extra_transivers.clear();
        if (wcomm && !term.owned && api_.comm_get_transiver) {
            double freqs[kMaxChannelTransivers]{};
            applyReceiverCountMask(term, wcomm, collectCommFreqs(wcomm, freqs));
        }
    }
    bool getUnitDatalinkTermAndComm(void* moving_obj, DatalinkTypes dl_type,
                                    void*& out_term, void*& out_wcomm, bool& out_is_net) const noexcept {
        out_term = out_wcomm = nullptr;
        out_is_net = false;
        if (!api_.dl_get_comm) return false;
        void* term = queryUnitRawDatalinkTerminal(moving_obj, dl_type);
        ModuleBounds owner_bounds{};
        if (!validateDatalinkTerminal(term, dl_type, true, owner_bounds, out_is_net)) return false;
        out_wcomm = out_is_net ? (api_.net_dl_get_comm ? api_.net_dl_get_comm(term) : nullptr)
                               : api_.dl_get_comm(term);
        if (!out_wcomm) return false;
        out_term = term;
        return true;
    }
    void mirrorNetsToChannelTerminals(TxChannel channel) {
        const ChannelMeta meta = channelMeta(channel);
        const size_t ci = chIdx(channel);
        for (auto& [node_id, node] : nodes_) {
            TerminalHandle& term = node->term(channel);
            if (!term.comm || !isValidCoalition(node->coalition)) continue;
            const auto& nets = m_.nets[coalIdx(node->coalition)][ci];
            if (nets.empty()) continue;
            void* mo = resolveNodeObject(*node);
            void* wcomm = api_.dl_get_comm(term.comm);
            if (!mo || !wcomm) continue;
            double existing_freqs[kMaxChannelTransivers]{};
            int existing_count = collectCommFreqs(wcomm, existing_freqs);
            bool added_any = false;
            for (const auto& spec : nets) {
                if (existing_count >= kMaxChannelTransivers ||
                    term.extra_transivers.size() >= kMaxExtraTransivers) break;
                bool found = false;
                for (int i = 0; i < existing_count; ++i) {
                    if (isSameDatalinkNetFreq(existing_freqs[i], spec.freq_hz)) {
                        found = true;
                        break;
                    }
                }
                if (found) continue;
                void* extra_tr = allocConfiguredTransiver(mo, spec, true);
                if (!extra_tr) continue;
                term.extra_transivers.push_back(extra_tr);
                api_.comm_add_transiver(wcomm, extra_tr);
                existing_freqs[existing_count++] = spec.freq_hz;
                added_any = true;
                dcsLog(formatStr("Mirrored %s net onto BACN node id=%u idx=%d freq=%lld bw=%lld",
                                 meta.label, node_id, existing_count - 1,
                                 static_cast<long long>(spec.freq_hz),
                                 static_cast<long long>(spec.bw_hz)));
            }
            if (added_any && existing_count > 0) applyReceiverCountMask(term, wcomm, existing_count);
        }
    }
    void syncTransceivers(double now_sec) {
        if (nodes_.empty() || api_.mo_get_dl_term_slot < 40 || !api_.comm_get_transiver ||
            !api_.comm_add_transiver || !api_.tr_get_freq || !api_.tr_get_bw ||
            !api_.tr_get_mod || !api_.dl_get_comm ||
            !tryFireTimer(m_.last_net_sync_sec, now_sec, kNetSyncIntervalSec)) { return; }
        auto recordNet = [](vector<TransceiverSpec>& nets, int coal, TxChannel ch,
                            double freq_hz, double bw_hz, int mod) {
            const ChannelMeta meta = channelMeta(ch);
            if (!isValidNetSpec(freq_hz, bw_hz, meta) ||
                static_cast<int>(nets.size()) >= kMaxChannelTransivers) return;
            for (const auto& e : nets) { if (isSameDatalinkNetFreq(e.freq_hz, freq_hz)) return; }
            nets.push_back(TransceiverSpec{freq_hz, bw_hz, mod});
            dcsLog(formatStr("Discovered %s net coal=%d freq=%lld bw=%lld mod=%d",
                             meta.label, coal, static_cast<long long>(freq_hz),
                             static_cast<long long>(bw_hz), mod));
        };
        struct AnchorInfo {
            ObjectID object_id = 0u;
            int base_tr_count = 0;
            array<double, kMaxChannelTransivers> base_freqs{};
        };
        array<AnchorInfo, 2> anchors{};
        for (const auto& [nid, n] : nodes_) {
            (void)nid;
            if (isValidCoalition(n->coalition)) {
                recordNet(m_.nets[coalIdx(n->coalition)][chIdx(TxChannel::Sadl)],
                          n->coalition, TxChannel::Sadl, kSadlFreqHz, kSadlBwHz, 0);
            }
        }
        auto probeChannel = [&](void* mo, int coal, TxChannel ch,
                                double* out_freqs = nullptr) -> std::pair<bool, int> {
            void* term = nullptr, *wcomm = nullptr;
            bool is_net = false;
            if (!getUnitDatalinkTermAndComm(mo, channelMeta(ch).dl_type, term, wcomm, is_net)) {
                return {false, 0};
            }
            auto& nets = m_.nets[coalIdx(coal)][chIdx(ch)];
            int tr_count = 0;
            for (int idx = 0; idx < kMaxChannelTransivers; ++idx) {
                void* tr = api_.comm_get_transiver(wcomm, idx);
                if (!tr) break;
                const double freq = api_.tr_get_freq(tr);
                if (out_freqs) out_freqs[tr_count] = freq;
                recordNet(nets, coal, ch, freq, api_.tr_get_bw(tr), api_.tr_get_mod(tr));
                ++tr_count;
            }
            return {is_net, tr_count};
        };
        for (const auto& [id, ce] : entities_) {
            if (nodes_.contains(id) || !ce.has_pos || !isValidCoalition(ce.info.coalition)) continue;
            void* mo = findMovingObjectInBox(id, ce.x, ce.z, ce.y - 2000.0, ce.y + 2000.0, 2000.0);
            if (!mo) continue;
            array<double, kMaxChannelTransivers> sadl_freqs{};
            const auto [sadl_is_net, sadl_tr_count] =
                probeChannel(mo, ce.info.coalition, TxChannel::Sadl, sadl_freqs.data());
            if (!sadl_is_net && !ce.info.is_player && sadl_tr_count > 0) {
                AnchorInfo& anchor = anchors[coalIdx(ce.info.coalition)];
                if (anchor.object_id == 0u) anchor = AnchorInfo{id, sadl_tr_count, sadl_freqs};
            }
            (void)probeChannel(mo, ce.info.coalition, TxChannel::Link16);
        }
        mirrorNetsToChannelTerminals(TxChannel::Sadl);
        mirrorNetsToChannelTerminals(TxChannel::Link16);
        if (is_multiplayer_ && api_.send_dlnk_transceiver && api_.send_dlnk_rx_bits &&
            tryFireTimer(m_.last_mp_sadl_adv_sec, now_sec, kMpSadlAdvIntervalSec)) {
            for (int coal : {kCoalitionBlue, kCoalitionRed}) {
                const AnchorInfo& a = anchors[coalIdx(coal)];
                const auto& nets = m_.nets[coalIdx(coal)][chIdx(TxChannel::Sadl)];
                if (a.object_id == 0u || a.base_tr_count <= 0 || nets.empty()) continue;
                int next_idx = a.base_tr_count;
                const float rx_sens_sq = static_cast<float>(kRxSensitivityVm * kRxSensitivityVm);
                bool sent_any = false;
                for (const auto& spec : nets) {
                    if (!shouldAdvertiseMpSadlFreq(spec.freq_hz, a.base_freqs.data(),
                                                   static_cast<size_t>(a.base_tr_count))) { continue; }
                    if (next_idx >= kMaxChannelTransivers) break;
                    api_.send_dlnk_transceiver(
                        a.object_id, true, false, static_cast<unsigned char>(DATALINK_TYPE_SADL),
                        static_cast<unsigned char>(next_idx), rx_sens_sq,
                        static_cast<float>(kTxPowerW), spec.freq_hz,
                        static_cast<float>(spec.bw_hz), spec.modulation, 0);
                    ++next_idx;
                    sent_any = true;
                }
                if (sent_any) {
                    const std::bitset<32> mask((1u << static_cast<unsigned>(next_idx)) - 1u);
                    api_.send_dlnk_rx_bits(a.object_id, DATALINK_TYPE_SADL, mask, 0);
                    if (!m_.logged_mp_sadl_adv) {
                        m_.logged_mp_sadl_adv = true;
                        dcsLog(formatStr("Advertised MP SADL extra net(s) via anchor id=%u coal=%d tr=%d",
                                         a.object_id, coal, next_idx));
                    }
                }
            }
        }
    }
    void destroyTerminal(TerminalHandle& term, bool owner_alive = true) noexcept {
        if (term.comm) commDispatchMap().erase(term.comm);
        if (!term.owned) {
            destroyExtraTransivers(term, owner_alive);
            owner_alive ? term.hook.restore() : term.hook.abandon();
            term.comm = term.status = term.transiver = nullptr;
            return;
        }
        term.hook.restore();
        destroyExtraTransivers(term, true);
        if (term.transiver && api_.tr_set_tx && api_.tr_set_rx) {
            api_.tr_set_tx(term.transiver, false);
            api_.tr_set_rx(term.transiver, false);
        }
        if (term.comm && api_.dl_dtor) api_.dl_dtor(term.comm);
        if (term.status) {
            void* const* vptr = *reinterpret_cast<void* const* const*>(term.status);
            const ModuleBounds wb = queryModuleBoundsForAddress(vptr);
            if (vptr && wb.contains(vptr, sizeof(void*)) && vptr[0] && wb.contains(vptr[0], 1u) &&
                isExecutableCodePointer(vptr[0])) {
                using ScalarDtorFn = void(__fastcall*)(void*, unsigned int);
                reinterpret_cast<ScalarDtorFn>(vptr[0])(term.status, 0u);
            }
        }
        shutdownAndFreeTransiver(term.transiver, false);
        if (term.comm) _aligned_free(term.comm);
        if (term.status) _aligned_free(term.status);
        term = TerminalHandle{};
    }
    void teardownNode(BridgeNode& node) noexcept {
        void* const mo = resolveNodeObject(node);
        const bool alive = (mo && isReadableMemory(mo, sizeof(void*)));
        destroyTerminal(node.term(TxChannel::Link16), alive);
        destroyTerminal(node.term(TxChannel::Sadl), alive);
        destroyUnitLink(node);
        releaseSlot(node.slot);
    }
    void cacheEntityFromPointer(void* moving_obj, ObjectID id, int coalition,
                                double now_sec, optional<TxChannel> channel) {
        osg::Vec3d pt{};
        api_.mo_get_point(moving_obj, &pt);
        if (!isFiniteVec3(pt)) return;
        const double speed_ms = computeSpeedMs(api_.mo_velocity(moving_obj));
        void* const grp = getGroup(static_cast<const MovingObject*>(moving_obj));
        auto& ce = entities_[id];
        if (!ce.in_mission) {
            ce.info.is_air = (speed_ms >= kAirborneSpeedThresholdMs);
            ce.info.group_key = grp ? static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(grp))
                                    : static_cast<uint64_t>(id);
        }
        ce.info.object_id = id;
        ce.info.coalition = coalition;
        ce.x = pt.x;
        ce.y = pt.y;
        ce.z = pt.z;
        ce.last_pos_sec = ce.last_seen_sec = now_sec;
        ce.has_pos = true;
        if (channel) (*channel == TxChannel::Link16 ? ce.seen_l16 : ce.seen_sadl) = true;
    }
    void updateNodeKinematics(BridgeNode& node, void* moving_obj, double now_sec) {
        osg::Vec3d pt{};
        api_.mo_get_point(moving_obj, &pt);
        if (!isFiniteVec3(pt)) return;
        node.last_x = pt.x;
        node.last_y = pt.y;
        node.last_z = pt.z;
        double lat_deg = 0.0, lon_deg = 0.0;
        MapCoordsSpace::MapCoords::LatLon(pt.x, pt.z, lat_deg, lon_deg);
        if (!isValidGeoCoord(lat_deg, lon_deg)) return;
        const osg::Vec3f* vel = api_.mo_velocity(moving_obj);
        const double speed_ms = computeSpeedMs(vel);
        bool is_air = (speed_ms >= kAirborneSpeedThresholdMs);
        if (const auto me = entities_.find(node.object_id);
            me != entities_.end() && me->second.in_mission) { is_air = me->second.info.is_air; }
        core_.addOrUpdateNode(NodeDescriptor{
            node.object_id, node.coalition, is_air, node.slot, node.sanitized_callsign,
            lat_deg, lon_deg, pt.y * kMetersToFeet, computeCourseDeg(vel), speed_ms * kMsToKnots,
            node.term(TxChannel::Link16).owned,
        });
        cacheEntityFromPointer(moving_obj, node.object_id, node.coalition, now_sec, std::nullopt);
    }
    bool attachNode(const TaggedBacnUnit& unit) {
        if (!isValidCoalition(unit.coalition)) return false;
        bool confirmed_dead = false;
        void* mo = findMovingObjectInBox(unit.object_id, unit.x, unit.z,
                                         unit.y - kAttachHalfExtentM, unit.y + kAttachHalfExtentM,
                                         kAttachHalfExtentM, &confirmed_dead);
        if (!mo) {
            if (confirmed_dead) eraseEntity(unit.object_id);
            return false;
        }
        const int coalition = api_.mo_coalition(mo);
        if (!isValidCoalition(coalition)) return false;
        if (auto ex = nodes_.find(unit.object_id); ex != nodes_.end()) {
            if (resolveNodeObject(*ex->second) == mo && ex->second->coalition == coalition) return true;
            detachNode(unit.object_id);
        }
        const auto slot = allocSlot();
        if (!slot) {
            dcsLog("All 31 BACN bridge slots in use; skipping additional unit");
            return false;
        }
        auto node = std::make_unique<BridgeNode>();
        node->object_id = unit.object_id;
        node->coalition = coalition;
        node->slot = *slot;
        node->sanitized_callsign = sanitizeCallsign(edView(api_.mo_get_name(mo)));
        node->last_x = unit.x;
        node->last_y = unit.y;
        node->last_z = unit.z;
        node->attach_model_time = node->last_borrow_retry_time = m_.current_model_time;
        bindLinkBase(&node->unit_link, mo);
        node->unit_link_init = true;
        if (api_.mo_get_dl_term_slot < 40) resolveGetDatalinkTerminalSlot();
        if (!attachOrUpgradeChannel(node->term(TxChannel::Link16), mo, node->object_id,
                                    TxChannel::Link16, false) ||
            !attachOrUpgradeChannel(node->term(TxChannel::Sadl), mo, node->object_id,
                                    TxChannel::Sadl, false)) {
            teardownNode(*node);
            return false;
        }
        const bool l16_owned = node->term(TxChannel::Link16).owned;
        const bool sadl_owned = node->term(TxChannel::Sadl).owned;
        const ObjectID oid = node->object_id;
        auto [it, inserted] = nodes_.emplace(oid, std::move(node));
        if (!inserted) { teardownNode(*node); return false; }
        updateNodeKinematics(*it->second, mo, m_.current_model_time);
        dcsLog(formatStr("Attached BACN node id=%u coal=%d slot=%zu l16=%s sadl=%s",
                         oid, it->second->coalition, it->second->slot,
                         l16_owned ? "owned" : "borrowed", sadl_owned ? "owned" : "borrowed"));
        return true;
    }
    void detachNode(ObjectID object_id) noexcept {
        auto it = nodes_.find(object_id);
        if (it == nodes_.end()) return;
        core_.removeNode(object_id);
        teardownNode(*it->second);
        nodes_.erase(it);
    }
    void detachAllNodes() noexcept {
        for (auto& [id, node] : nodes_) { (void)id; teardownNode(*node); }
        nodes_.clear();
    }
    void eraseEntity(ObjectID id) noexcept {
        const auto it = entities_.find(id);
        if (it == entities_.end()) return;
        const bool was_player = it->second.in_mission && it->second.info.is_player;
        entities_.erase(it);
        if (was_player && m_.active_players > 0u) --m_.active_players;
    }
    void recountActivePlayers() noexcept {
        uint32_t count = 0u;
        for (const auto& [id, e] : entities_) {
            (void)id;
            if (e.in_mission && e.info.is_player) ++count;
        }
        m_.active_players = count;
    }
    size_t syncBacnUnits(const vector<TaggedBacnUnit>& units) {
        if (!m_.mission_active || !codec_ready_ || !refreshBindings()) return units.size();
        handleModelTimeRewind(wTime::GetModelTime());
        vector<const TaggedBacnUnit*> ordered;
        ordered.reserve(units.size());
        for (const auto& u : units) { if (isValidCoalition(u.coalition)) ordered.push_back(&u); }
        auto nodeScore = [this](const TaggedBacnUnit* u) -> int {
            if (const auto it = entities_.find(u->object_id);
                it != entities_.end() && it->second.in_mission) {
                return it->second.info.is_awacs ? 3 : (it->second.info.is_air ? 2 : 1);
            }
            return (u->y > 500.0) ? 2 : 1;
        };
        std::stable_sort(ordered.begin(), ordered.end(),
                         [&](const auto* a, const auto* b) { return nodeScore(a) > nodeScore(b); });
        size_t unattached_count = 0u, desired_count = 0u, remove_count = 0u;
        array<ObjectID, kMaxBridgeSlots> desired{}, to_remove{};
        array<int, 2> coal_counts{};
        for (const TaggedBacnUnit* u : ordered) {
            int& cc = coal_counts[coalIdx(u->coalition)];
            if (cc >= cfg_.max_active_bacn_nodes_per_coalition) continue;
            if (desired_count < desired.size()) desired[desired_count++] = u->object_id;
            attachNode(*u) ? (++cc) : (++unattached_count);
        }
        for (const auto& [id, node] : nodes_) {
            (void)node;
            bool keep = false;
            for (size_t i = 0u; i < desired_count; ++i) {
                if (desired[i] == id) { keep = true; break; }
            }
            if (!keep && remove_count < to_remove.size()) to_remove[remove_count++] = id;
        }
        for (size_t i = 0u; i < remove_count; ++i) detachNode(to_remove[i]);
        return unattached_count;
    }
    void syncMissionEntities(const vector<EntityInfo>& entities) {
        for (auto& [id, e] : entities_) { (void)id; e.in_mission = false; }
        for (const auto& info : entities) {
            if (info.object_id != 0u && isValidCoalition(info.coalition)) {
                auto& e = entities_[info.object_id];
                e.info = info;
                e.in_mission = true;
            }
        }
        std::erase_if(entities_, [](const auto& kv) {
            return !kv.second.in_mission && !kv.second.has_pos;
        });
        recountActivePlayers();
    }
    void updateMissionEntities(const vector<EntityInfo>& upserts, const vector<uint32_t>& removes) {
        for (uint32_t id : removes) entities_.erase(id);
        for (const auto& info : upserts) {
            if (info.object_id != 0u && isValidCoalition(info.coalition)) {
                auto& e = entities_[info.object_id];
                e.info = info;
                e.in_mission = true;
            }
        }
        recountActivePlayers();
    }
    void runOneTimeSpFallbackScan() {
        if (!m_.mission_active || !codec_ready_ || m_.fallback_scan_done || !refreshBindings()) return;
        if (is_multiplayer_ && !cfg_.allow_unsafe_mp_fallback) {
            dcsLog("Mission hook unavailable in MP; refusing C++ fallback scan");
            m_.fallback_scan_done = true;
            return;
        }
        m_.fallback_scan_done = true;
        const ObjectID human_id = (api_.pp_world_mgr && *api_.pp_world_mgr && api_.id_of_human)
                                      ? api_.id_of_human(*api_.pp_world_mgr) : 0u;
        vector<TaggedBacnUnit> matched;
        forEachMovingObjectInBox<kMaxFallbackCandidates>(
            0.0, 0.0, -5000.0, 30000.0, 500000.0, [&](void* obj) {
                if (api_.mo_is_dead(obj)) return true;
                const ObjectID id = readObjectId(obj);
                if (!cfg_.allow_human_relay && human_id != 0u && id == human_id) return true;
                const int coal = api_.mo_coalition(obj);
                if (!isValidCoalition(coal) ||
                    !matchesBacnTag(edView(api_.mo_get_name(obj)), cfg_.tag_token)) return true;
                osg::Vec3d pt{};
                api_.mo_get_point(obj, &pt);
                if (isFiniteVec3(pt)) matched.push_back(TaggedBacnUnit{id, pt.x, pt.y, pt.z, coal});
                return true;
            });
        dcsLog(formatStr("One-time SP fallback scan matched %zu BACN unit(s)", matched.size()));
        syncBacnUnits(matched);
    }
    void step() {
        if (!m_.mission_active || !codec_ready_ || (!api_.ready() && !refreshBindings())) return;
        const double now_sec = wTime::GetModelTime();
        if (!isfinite(now_sec)) return;
        handleModelTimeRewind(now_sec);
        if (!tryFireTimer(m_.last_step_sec, now_sec, cfg_.step_interval_sec)) return;
        if (is_multiplayer_ && !mail_hook_installed_ && !mail_hook_failed_) installMail0x13C9Hook();
        LARGE_INTEGER t0{}, t1{};
        const bool timing = (qpc_freq_ > 0 && QueryPerformanceCounter(&t0) != 0);
        array<ObjectID, kMaxBridgeSlots> dead_ids{};
        size_t dead_count = 0u;
        for (auto& [id, node] : nodes_) {
            void* mo = resolveNodeObject(*node);
            if (!mo || !isReadableMemory(mo, sizeof(void*)) || api_.mo_is_dead(mo)) {
                if (dead_count < dead_ids.size()) dead_ids[dead_count++] = id;
                continue;
            }
            if (api_.mo_get_dl_term_slot >= 40 &&
                (now_sec - node->attach_model_time) <= kBorrowUpgradeWindowSec &&
                (now_sec - node->last_borrow_retry_time) >= kBorrowUpgradeIntervalSec) {
                node->last_borrow_retry_time = now_sec;
                attachOrUpgradeChannel(node->term(TxChannel::Link16), mo, id, TxChannel::Link16, true);
                attachOrUpgradeChannel(node->term(TxChannel::Sadl), mo, id, TxChannel::Sadl, true);
            }
            updateTerminalPositions(node->term(TxChannel::Sadl), mo);
            updateTerminalPositions(node->term(TxChannel::Link16), mo);
            updateNodeKinematics(*node, mo, now_sec);
        }
        for (size_t i = 0u; i < dead_count; ++i) {
            eraseEntity(dead_ids[i]);
            core_.recordDeadUnitDrop();
            detachNode(dead_ids[i]);
        }
        syncTransceivers(now_sec);
        for (auto it = entities_.begin(); it != entities_.end();) {
            auto& e = it->second;
            if (e.last_seen_sec >= 0.0 && (now_sec - e.last_seen_sec) > kRecipientStaleSec) {
                if (!e.in_mission) { it = entities_.erase(it); continue; }
                e.has_pos = e.seen_l16 = e.seen_sadl = false;
            }
            ++it;
        }
        core_.step(now_sec);
        uint64_t elapsed_us = 0u;
        if (timing && QueryPerformanceCounter(&t1) != 0 && t1.QuadPart >= t0.QuadPart) {
            elapsed_us = static_cast<uint64_t>(((t1.QuadPart - t0.QuadPart) * 1000000LL) / qpc_freq_);
        }
        core_.setRuntimeTelemetry(m_.active_players, elapsed_us);
        const bool first_stats = (m_.last_stats_log_sec < 0.0);
        if (tryFireTimer(m_.last_stats_log_sec, now_sec, kStatsLogIntervalSec)) {
            const BridgeStats& s = core_.stats();
            if (first_stats || statsChanged(s, m_.last_logged_stats)) {
                dcsLog(formatStats(s));
                m_.last_logged_stats = s;
            }
        }
    }
    optional<EntityInfo> lookupSender(uint32_t object_id, double lat_deg, double lon_deg) override {
        if (!api_.ready()) return std::nullopt;
        const bool valid_geo = isValidGeoCoord(lat_deg, lon_deg);
        if (object_id == 0u) {
            if (!valid_geo) return std::nullopt;
            double x = 0.0, z = 0.0;
            MapCoordsSpace::MapCoords::GetCoords(lat_deg, lon_deg, x, z);
            void* mo = findClosestMovingObjectInBox(x, z, -5000.0, 30000.0, kSenderHalfExtentM);
            if (!mo) return std::nullopt;
            const ObjectID real_id = readObjectId(mo);
            const int coalition = api_.mo_coalition(mo);
            if (real_id == 0u || !isValidCoalition(coalition)) return std::nullopt;
            // Do not clobber an already-resolved sender during secondary target-track lookups.
            if (m_.last_resolved_sender_id == 0u) m_.last_resolved_sender_id = real_id;
            cacheEntityFromPointer(mo, real_id, coalition, m_.current_model_time, std::nullopt);
            return entities_[real_id].info;
        }
        const auto cached = entities_.find(object_id);
        const bool needs_pos = valid_geo && (cached == entities_.end() || !cached->second.has_pos ||
                          cached->second.last_pos_sec < 0.0 ||
                          (m_.current_model_time - cached->second.last_pos_sec) > kPosRefreshSec);
        if (needs_pos) {
            double x = 0.0, z = 0.0;
            MapCoordsSpace::MapCoords::GetCoords(lat_deg, lon_deg, x, z);
            TrackedEntity probe{};
            probe.x = x;
            probe.z = z;
            bool confirmed_dead = false;
            if (refreshEntityPos(object_id, probe, kSenderHalfExtentM, &confirmed_dead)) {
                return entities_[object_id].info;
            }
            if (confirmed_dead) {
                eraseEntity(object_id);
                core_.recordDeadUnitDrop();
                return std::nullopt;
            }
        }
        return (cached != entities_.end()) ? optional<EntityInfo>(cached->second.info) : std::nullopt;
    }
    uint32_t lookupTargetObjectNear(int friendly_coalition, double lat_deg,
                                         double lon_deg, double /*alt_ft*/) override {
        if (!api_.ready() || !isValidCoalition(friendly_coalition) ||
            !isValidGeoCoord(lat_deg, lon_deg)) return 0u;
        double x = 0.0, z = 0.0;
        MapCoordsSpace::MapCoords::GetCoords(lat_deg, lon_deg, x, z);
        void* best = findClosestMovingObjectInBox(x, z, -500.0, 25000.0, 600.0, friendly_coalition);
        return best ? readObjectId(best) : 0u;
    }
    static bool passesHorizonCheck(double x1, double y1, double z1,
                                   double x2, double y2, double z2) noexcept {
        const double horizon_km = 4.12 * (std::sqrt(std::max(0.0, y1)) + std::sqrt(std::max(0.0, y2)));
        return (std::hypot(x2 - x1, z2 - z1) / 1000.0) <= horizon_km;
    }
    void send(uint32_t node_object_id, const TxEnvelope& env) override {
        if (!m_.mission_active || !codec_ready_ || env.csv.empty() || !api_.ready()) return;
        auto it = nodes_.find(node_object_id);
        if (it == nodes_.end()) return;
        const BridgeNode& node = *it->second;
        const ObjectID sender_id = env.sender_id ? env.sender_id : node_object_id;
        prepareDatalinkMsg(scratch_msg_, sender_id, env.csv);
        TerminalHandle& term = it->second->term(env.channel);
        ScopedFlag guard(m_.in_bridge_send);
        if (cfg_.mp_mail_fallback != MpMailFallbackMode::ForceOn) {
            if (term.comm) {
                recordCapturedFrame(true, node_object_id, env.channel, sender_id, env.csv);
                api_.dl_send_msg(term.comm, scratch_msg_);
            }
            return;
        }
        scratch_recipients_.clear();
        for (const auto& [target_id, ce] : entities_) {
            if (target_id == node_object_id || target_id == sender_id ||
                ce.info.coalition != node.coalition || ce.last_seen_sec < 0.0 ||
                (m_.current_model_time - ce.last_seen_sec) > kRecipientStaleSec ||
                !(env.channel == TxChannel::Link16 ? ce.seen_l16 : ce.seen_sadl)) continue;
            if (cfg_.mp_mail_los_check &&
                !passesHorizonCheck(node.last_x, node.last_y, node.last_z, ce.x, ce.y, ce.z)) {
                continue;
            }
            const uint64_t target_key = (static_cast<uint64_t>(ce.info.has_link16) << 32) | target_id;
            if (allowMailTx(node.coalition, env.channel, target_key, env.csv)) {
                scratch_recipients_.push_back(target_id);
            }
        }
        if (scratch_recipients_.empty() && cfg_.mp_mail_los_check) return;
        const uint32_t net_mask = channelMeta(env.channel).mail_net_mask;
        memcpy(scratch_msg_._unknown_0x98 + 4u, &net_mask, sizeof(net_mask));
        recordCapturedFrame(true, node_object_id, env.channel, sender_id, env.csv);
        const auto slot = static_cast<unsigned char>(env.channel);
        if (scratch_recipients_.empty()) {
            if (allowMailTx(node.coalition, env.channel, node_object_id, env.csv)) {
                wCommMail::sendDlnkMessage(node_object_id, slot, scratch_msg_, 0);
            }
            return;
        }
        for (ObjectID recipient_id : scratch_recipients_) {
            wCommMail::sendDlnkMessage(recipient_id, slot, scratch_msg_, 0);
        }
    }
    static void dispatchConstThunk(void* self, const datalink_msg& msg,
                                   void* DispatchEntry::*orig_member,
                                   bool default_sender_to_node, bool skip_owning, const char* err_msg) {
        DispatchEntry entry{};
        bool found = false;
        try {
            if (lookupDispatch(self, entry)) {
                found = true;
                static_cast<DcsBridgeRuntime*>(entry.runtime)->ingestCommFrame(
                    entry, msg, default_sender_to_node, skip_owning);
            }
        } catch (...) { dcsLog(err_msg); }
        void* const orig = found ? entry.*orig_member : nullptr;
        if (orig && (skip_owning || !entry.owning)) {
            reinterpret_cast<void(__fastcall*)(void*, const datalink_msg&)>(orig)(self, msg);
        }
    }
    static void __fastcall onReceiveThunk(void* self, const datalink_msg& msg) {
        dispatchConstThunk(self, msg, &DispatchEntry::orig_fn, false, false,
                           "Exception caught in onReceiveThunk");
    }
    static void __fastcall onSendConstThunk(void* self, const datalink_msg& msg) {
        dispatchConstThunk(self, msg, &DispatchEntry::orig_send_const_fn, true, true,
                           "Exception caught in onSendConstThunk");
    }
    static void __fastcall onSendRvalueThunk(void* self, datalink_msg&& msg) {
        DispatchEntry entry{};
        bool found = false;
        try {
            if (lookupDispatch(self, entry)) {
                found = true;
                static_cast<DcsBridgeRuntime*>(entry.runtime)->ingestCommFrame(entry, msg, true, true);
            }
        } catch (...) { dcsLog("Exception caught in onSendRvalueThunk"); }
        if (found && entry.orig_send_rvalue_fn) {
            reinterpret_cast<void(__fastcall*)(void*, datalink_msg&&)>(entry.orig_send_rvalue_fn)(
                self, std::move(msg));
        }
    }
    static void __fastcall onMail0x13C9Thunk(ObjectID recipient_id, unsigned char dl_type,
                                             const datalink_msg& msg) {
        const Mail0x13C9CallbackFn orig_fn = g_orig_mail_0x13c9_fn.load(std::memory_order_acquire);
        if (orig_fn) orig_fn(recipient_id, dl_type, msg);
        auto* const rt = static_cast<DcsBridgeRuntime*>(
            g_mail_hook_runtime.load(std::memory_order_acquire));
        if (!rt || isProcessTerminating() ||
            (rt->sim_thread_id_ != 0u && GetCurrentThreadId() != rt->sim_thread_id_)) return;
        try {
            rt->deliverFromMail0x13C9(recipient_id, dl_type, msg);
        } catch (...) { dcsLog("Exception caught in onMail0x13C9Thunk"); }
    }
    void tryIngestRx(ObjectID node_id, TxChannel channel, ObjectID sender_id, string_view csv) {
        const uint64_t key = hashDedupKey(node_id, channel, sender_id, csv);
        if (rx_dedup_.seenOrRecord(key, m_.current_model_time, kRxDedupWindowSec)) return;
        m_.last_resolved_sender_id = sender_id;
        recordCapturedFrame(false, node_id, channel, sender_id, csv);
        if (channel == TxChannel::Link16) {
            core_.onLink16Message(node_id, sender_id, csv, m_.current_model_time);
        } else { core_.onSadlMessage(node_id, sender_id, csv, m_.current_model_time); }
        const ObjectID effective_id = sender_id ? sender_id : m_.last_resolved_sender_id;
        if (effective_id == 0u) return;
        if (const auto ce = entities_.find(effective_id); ce != entities_.end()) {
            ce->second.last_seen_sec = m_.current_model_time;
            (channel == TxChannel::Link16 ? ce->second.seen_l16 : ce->second.seen_sadl) = true;
        }
    }
    int resolveKnownCoalition(ObjectID id) const noexcept {
        if (id == 0u) return 0;
        const auto it = entities_.find(id);
        return (it != entities_.end()) ? it->second.info.coalition : 0;
    }
    void deliverFromMail0x13C9(ObjectID recipient_id, unsigned char dl_type, const datalink_msg& msg) {
        if (m_.in_bridge_send || !m_.mission_active || !codec_ready_ || nodes_.empty() ||
            !msg.is_text_info || !msg.message.c_str() || !msg.message.size()) return;
        TxChannel channel = TxChannel::Sadl;
        if (dl_type == static_cast<unsigned char>(DATALINK_TYPE_LINK16)) {
            channel = TxChannel::Link16;
        } else if (dl_type != static_cast<unsigned char>(DATALINK_TYPE_SADL)) { return; }
        if (msg.senderID != 0u && nodes_.contains(msg.senderID)) return;
        handleModelTimeRewind(wTime::GetModelTime());
        int known_coal = resolveKnownCoalition(msg.senderID);
        bool has_pos = false;
        double sx = 0.0, sy = 0.0, sz = 0.0;
        if (msg.senderID != 0u) {
            auto ce = entities_.find(msg.senderID);
            if (ce != entities_.end() && ce->second.has_pos) {
                if (ce->second.last_pos_sec < 0.0 ||
                    (m_.current_model_time - ce->second.last_pos_sec) > kPosRefreshSec) {
                    (void)refreshEntityPos(msg.senderID, ce->second, 5000.0);
                    ce = entities_.find(msg.senderID);
                }
                if (ce != entities_.end() && ce->second.has_pos) {
                    has_pos = true;
                    sx = ce->second.x;
                    sy = ce->second.y;
                    sz = ce->second.z;
                }
            }
        }
        if (known_coal == 0) known_coal = resolveKnownCoalition(recipient_id);
        const string_view csv(msg.message.c_str(), msg.message.size());
        array<ObjectID, kMaxBridgeSlots> targets{};
        size_t target_count = 0u;
        for (const auto& [node_id, node] : nodes_) {
            if ((known_coal != 0 && node->coalition != known_coal) || (has_pos &&
                 !passesHorizonCheck(sx, sy, sz, node->last_x, node->last_y, node->last_z))) {
                continue;
            }
            if (target_count < targets.size()) targets[target_count++] = node_id;
        }
        for (size_t i = 0u; i < target_count; ++i) tryIngestRx(targets[i], channel, msg.senderID, csv);
    }
    void ingestCommFrame(const DispatchEntry& entry, const datalink_msg& msg,
                         bool default_sender_to_node, bool skip_owning) {
        if (m_.in_bridge_send || !m_.mission_active || !codec_ready_ || (skip_owning && entry.owning) ||
            !msg.is_text_info || !msg.message.c_str() || !msg.message.size()) return;
        handleModelTimeRewind(wTime::GetModelTime());
        const ObjectID sender_id =
            (default_sender_to_node && msg.senderID == 0u) ? entry.node_id : msg.senderID;
        tryIngestRx(entry.node_id, entry.channel, sender_id,
                    string_view(msg.message.c_str(), msg.message.size()));
    }
private:
    BridgeConfig cfg_{};
    DcsCodecAdapter codec_{};
    BridgeCore core_;
    EngineBindings api_{};
    MissionState m_{};
    bool is_multiplayer_ = false, codec_ready_ = false;
    bool mail_hook_installed_ = false, mail_hook_failed_ = false;
    void* mail_0x13c9_handler_ = nullptr;
    unsigned long sim_thread_id_ = 0u;
    int64_t qpc_freq_ = 0;
    std::unordered_map<ObjectID, std::unique_ptr<BridgeNode>> nodes_;
    std::unordered_map<ObjectID, TrackedEntity> entities_;
    vector<ObjectID> scratch_recipients_;
    array<vector<CapturedFrame>, 2> captured_{};
    TimedHashDedup<kRxDedupSets> rx_dedup_;
    TimedHashDedup<kMailTxDedupSets> mail_tx_dedup_;
    datalink_msg scratch_msg_{};
};
DcsBridgeRuntime g_runtime;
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
template <typename... Args>
inline void logFmt(const char* fmt, Args... args) noexcept {
    char buf[128];
    const int n = std::snprintf(buf, sizeof(buf), fmt, args...);
    if (n > 0) {
        const auto len = (n < static_cast<int>(sizeof(buf)))
                             ? static_cast<size_t>(n) : (sizeof(buf) - 1u);
        dcsLog(string_view(buf, len));
    }
}
int pushErrPair(lua_State* L, bool nil_first, const char* msg) noexcept {
    nil_first ? lua_pushnil(L) : lua_pushboolean(L, 0);
    lua_pushstring(L, msg);
    return 2;
}
template <typename Fn>
int luaWrap(lua_State* L, const char* name, int err_ret, Fn&& fn) noexcept {
    const int base_top = lua_gettop(L);
    try { return fn(L); } catch (...) {
        lua_settop(L, base_top);
        logFmt("Exception caught in Lua %s", name);
        return err_ret;
    }
}
template <typename Fn>
int luaTestHookWrap(lua_State* L, const char* name, bool nil_first, Fn&& fn) noexcept {
    const int base_top = lua_gettop(L);
    try {
        if (!g_runtime.config().enable_test_hooks) {
            return pushErrPair(L, nil_first, "test hooks disabled");
        }
        return fn(L);
    } catch (...) {
        lua_settop(L, base_top);
        logFmt("Exception caught in Lua %s", name);
        return pushErrPair(L, nil_first, "exception");
    }
}
template <typename Fn>
void forEachLuaTable(lua_State* L, int idx, Fn&& fn) {
    if (lua_gettop(L) < idx || lua_type(L, idx) != kLuaTTable) return;
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) { fn(L); luaPop(L, 1); }
}
template <typename Vec, typename PushElem>
int pushLuaArray(lua_State* L, const Vec& items, PushElem&& push_elem) {
    lua_createtable(L, static_cast<int>(items.size()), 0);
    for (size_t i = 0u; i < items.size(); ++i) {
        push_elem(L, items[i]);
        lua_rawseti(L, -2, static_cast<int>(i + 1u));
    }
    return 1;
}
template <typename T>
bool readLuaScalar(lua_State* L, int idx, T& out) noexcept {
    if constexpr (std::is_same_v<T, bool>) {
        if (lua_type(L, idx) != kLuaTBoolean) return false;
        out = lua_toboolean(L, idx) != 0;
        return true;
    } else if constexpr (std::is_same_v<T, double>) {
        if (lua_type(L, idx) != kLuaTNumber) return false;
        out = lua_tonumber(L, idx);
        return true;
    } else {
        if (lua_type(L, idx) != kLuaTNumber) return false;
        const double v = lua_tonumber(L, idx);
        if (!isfinite(v)) return false;
        if constexpr (std::is_same_v<T, int>) {
            constexpr double kMin = static_cast<double>(std::numeric_limits<int>::min());
            constexpr double kMax = static_cast<double>(std::numeric_limits<int>::max());
            out = (v <= kMin) ? std::numeric_limits<int>::min()
                  : (v >= kMax) ? std::numeric_limits<int>::max() : static_cast<int>(v);
            return true;
        } else if constexpr (std::is_same_v<T, uint32_t>) {
            if (v < 0.0 || v > static_cast<double>(std::numeric_limits<uint32_t>::max())) return false;
            out = static_cast<uint32_t>(v);
            return true;
        } else {
            if (v < 0.0 || v > 9007199254740992.0) return false;
            out = static_cast<uint64_t>(v);
            return true;
        }
    }
}
template <typename T>
void readField(lua_State* L, int tbl_idx, const char* key, T& out) {
    lua_getfield(L, tbl_idx, key);
    if constexpr (std::is_same_v<T, std::string>) {
        if (lua_type(L, -1) == kLuaTString) {
            size_t len = 0u;
            if (const char* s = lua_tolstring(L, -1, &len)) out.assign(s, len);
        }
    } else { (void)readLuaScalar(L, -1, out); }
    luaPop(L, 1);
}
void readMailFallbackMode(lua_State* L, int tbl_idx, MpMailFallbackMode& out) {
    lua_getfield(L, tbl_idx, "mp_mail_fallback");
    const int t = lua_type(L, -1);
    if (t == kLuaTBoolean) {
        out = lua_toboolean(L, -1) ? MpMailFallbackMode::ForceOn : MpMailFallbackMode::ForceOff;
    } else if (t == kLuaTString) {
        size_t len = 0u;
        const char* s = lua_tolstring(L, -1, &len);
        const string_view sv(s ? s : "", len);
        if (sv == "auto" || sv == "AUTO") out = MpMailFallbackMode::Auto;
        else if (sv == "on" || sv == "true" || sv == "force_on") {
            out = MpMailFallbackMode::ForceOn;
        } else if (sv == "off" || sv == "false" || sv == "force_off") {
            out = MpMailFallbackMode::ForceOff;
        }
    }
    luaPop(L, 1);
}
vector<EntityInfo> readEntityList(lua_State* L, int idx) {
    vector<EntityInfo> out;
    forEachLuaTable(L, idx, [&](lua_State* s) {
        if (lua_type(s, -1) != kLuaTTable) return;
        const int e = lua_gettop(s);
        EntityInfo info{};
        readField(s, e, "id", info.object_id);
        readField(s, e, "coalition", info.coalition);
        readField(s, e, "group_id", info.group_key);
        readField(s, e, "is_air", info.is_air);
        readField(s, e, "is_awacs", info.is_awacs);
        readField(s, e, "is_player", info.is_player);
        readField(s, e, "has_link16", info.has_link16);
        if (info.group_key == 0u) info.group_key = static_cast<uint64_t>(info.object_id);
        if (info.object_id != 0u) out.push_back(info);
    });
    return out;
}
int l_on_mission_start(lua_State* L) {
    return luaWrap(L, "on_mission_start", 0, [](lua_State* s) {
        g_runtime.onMissionStart(lua_gettop(s) >= 1 && lua_type(s, 1) == kLuaTBoolean &&
                                 lua_toboolean(s, 1) != 0);
        return 0;
    });
}
int l_on_mission_stop(lua_State* L) {
    return luaWrap(L, "on_mission_stop", 0, [](lua_State*) { g_runtime.onMissionStop(); return 0; });
}
int l_notify_mission_hook_unavailable(lua_State* L) {
    return luaWrap(L, "notify_mission_hook_unavailable", 0, [](lua_State*) {
        g_runtime.runOneTimeSpFallbackScan();
        return 0;
    });
}
int l_step(lua_State* L) {
    return luaWrap(L, "step", 0, [](lua_State*) { g_runtime.step(); return 0; });
}
int l_sync_bacn_units(lua_State* L) {
    return luaWrap(L, "sync_bacn_units", 0, [](lua_State* s) {
        if (lua_gettop(s) < 1 || lua_type(s, 1) != kLuaTTable) return 0;
        vector<TaggedBacnUnit> units;
        forEachLuaTable(s, 1, [&](lua_State* ls) {
            if (lua_type(ls, -1) != kLuaTTable) return;
            const int e = lua_gettop(ls);
            TaggedBacnUnit u{};
            readField(ls, e, "id", u.object_id);
            readField(ls, e, "x", u.x);
            readField(ls, e, "y", u.y);
            readField(ls, e, "z", u.z);
            readField(ls, e, "coalition", u.coalition);
            if (u.object_id != 0u && isfinite(u.x) && isfinite(u.y) && isfinite(u.z)) units.push_back(u);
        });
        lua_pushnumber(s, static_cast<double>(g_runtime.syncBacnUnits(units)));
        return 1;
    });
}
int l_sync_mission_entities(lua_State* L) {
    return luaWrap(L, "sync_mission_entities", 0, [](lua_State* s) {
        if (lua_gettop(s) >= 1 && lua_type(s, 1) == kLuaTTable) {
            g_runtime.syncMissionEntities(readEntityList(s, 1));
        }
        return 0;
    });
}
int l_update_mission_entities(lua_State* L) {
    return luaWrap(L, "update_mission_entities", 0, [](lua_State* s) {
        const auto upserts = readEntityList(s, 1);
        vector<uint32_t> removes;
        forEachLuaTable(s, 2, [&](lua_State* ls) {
            uint32_t oid = 0u;
            if (readLuaScalar(ls, -1, oid) && oid != 0u) removes.push_back(oid);
        });
        g_runtime.updateMissionEntities(upserts, removes);
        return 0;
    });
}
int l_configure(lua_State* L) {
    return luaWrap(L, "configure", 0, [](lua_State* s) {
        if (lua_gettop(s) < 1 || lua_type(s, 1) != kLuaTTable) return 0;
        static array<uint64_t, 32> warned_hashes{};
        static size_t warned_count = 0u;
        forEachLuaTable(s, 1, [&](lua_State* ls) {
            if (lua_type(ls, -2) != kLuaTString) return;
            size_t klen = 0u;
            const char* kptr = lua_tolstring(ls, -2, &klen);
            if (!kptr) return;
            const string_view ksv(kptr, klen);
            if (isKnownConfigKey(ksv) || warned_count >= warned_hashes.size()) return;
            const uint64_t h = fnv1a64(ksv);
            for (size_t i = 0u; i < warned_count; ++i) { if (warned_hashes[i] == h) return; }
            warned_hashes[warned_count++] = h;
            logFmt("WARNING: unknown configure key ignored: %.*s",
                   static_cast<int>(ksv.size()), ksv.data());
        });
        BridgeConfig cfg = g_runtime.config();
        readField(s, 1, "tag_token", cfg.tag_token);
        readMailFallbackMode(s, 1, cfg.mp_mail_fallback);
        readField(s, 1, "lock_field_index", cfg.lock_field_index);
        readField(s, 1, "lock_field_mask", cfg.lock_field_mask);
        readField(s, 1, "a10_spi_l16_sorting_env", cfg.a10_spi_l16_sorting_env);
        for (const auto& f : kDoubleConfigFields) readField(s, 1, f.name, cfg.*(f.member));
        for (const auto& f : kIntConfigFields) readField(s, 1, f.name, cfg.*(f.member));
        for (const auto& f : kBoolConfigFields) readField(s, 1, f.name, cfg.*(f.member));
        for (const auto& [old_key, new_key] : kLegacyConfigAliases) {
            lua_getfield(s, 1, new_key);
            const bool has_new = (lua_type(s, -1) != 0);
            luaPop(s, 1);
            if (has_new) continue;
            const string_view canon(new_key);
            for (const auto& f : kBoolConfigFields) {
                if (canon == f.name) readField(s, 1, old_key, cfg.*(f.member));
            }
            for (const auto& f : kIntConfigFields) {
                if (canon == f.name) readField(s, 1, old_key, cfg.*(f.member));
            }
        }
        g_runtime.configure(cfg);
        return 0;
    });
}
int l_get_stats(lua_State* L) {
    return luaWrap(L, "get_stats", 0, [](lua_State* s) {
        const BridgeStats& stats = g_runtime.stats();
        lua_createtable(s, 0, static_cast<int>(kStatFields.size()));
        for (const auto& f : kStatFields) setNum(s, f.name, static_cast<double>(stats.*(f.member)));
        return 1;
    });
}
int l_debug_inject_common(lua_State* L, bool is_tx, const char* name) {
    return luaTestHookWrap(L, name, false, [is_tx](lua_State* s) {
        if (lua_gettop(s) < 4) return pushErrPair(s, false, "expected (node_id, bus, sender_id, csv)");
        uint32_t node_id = 0u, sender_id = 0u;
        if (!readLuaScalar(s, 1, node_id)) return pushErrPair(s, false, "invalid node id");
        if (lua_type(s, 2) != kLuaTString) return pushErrPair(s, false, "invalid bus");
        size_t bus_len = 0u, csv_len = 0u;
        const char* bus_ptr = lua_tolstring(s, 2, &bus_len);
        const string_view bus(bus_ptr ? bus_ptr : "", bus_len);
        TxChannel ch = TxChannel::Sadl;
        if (bus == "l16" || bus == "link16") ch = TxChannel::Link16;
        else if (bus != "sadl") return pushErrPair(s, false, "invalid bus");
        if (!readLuaScalar(s, 3, sender_id)) return pushErrPair(s, false, "invalid sender id");
        if (lua_type(s, 4) != kLuaTString) return pushErrPair(s, false, "invalid csv");
        const char* csv_ptr = lua_tolstring(s, 4, &csv_len);
        string err;
        if (g_runtime.debugInject(node_id, ch, sender_id,
                                  string_view(csv_ptr ? csv_ptr : "", csv_len), is_tx, err)) {
            lua_pushboolean(s, 1);
            return 1;
        }
        return pushErrPair(s, false, err.c_str());
    });
}
int l_debug_inject_rx(lua_State* L) { return l_debug_inject_common(L, false, "debug_inject_rx"); }
int l_debug_inject_tx(lua_State* L) { return l_debug_inject_common(L, true, "debug_inject_tx"); }
int l_debug_drain_common(lua_State* L, bool is_tx, const char* name) {
    return luaTestHookWrap(L, name, true, [is_tx](lua_State* s) {
        return pushLuaArray(s, g_runtime.debugDrainCaptured(is_tx), [](lua_State* ls, const auto& f) {
            lua_createtable(ls, 0, 5);
            setNum(ls, "node_id", static_cast<double>(f.node_id));
            setStr(ls, "bus", (f.channel == TxChannel::Link16) ? "l16" : "sadl");
            setNum(ls, "sender_id", static_cast<double>(f.sender_id));
            setStr(ls, "csv", f.csv.c_str());
            setNum(ls, "model_time", f.model_time);
        });
    });
}
int l_debug_drain_captured_rx(lua_State* L) {
    return l_debug_drain_common(L, false, "debug_drain_captured_rx");
}
int l_debug_drain_captured_tx(lua_State* L) {
    return l_debug_drain_common(L, true, "debug_drain_captured_tx");
}
int l_debug_get_nodes(lua_State* L) {
    return luaTestHookWrap(L, "debug_get_nodes", true, [](lua_State* s) {
        const auto& nodes = g_runtime.nodes();
        lua_createtable(s, static_cast<int>(nodes.size()), 0);
        int i = 1;
        for (const auto& [id, n] : nodes) {
            (void)id;
            lua_createtable(s, 0, 5);
            setNum(s, "object_id", static_cast<double>(n->object_id));
            setNum(s, "coalition", static_cast<double>(n->coalition));
            setNum(s, "slot", static_cast<double>(n->slot));
            setBool(s, "l16_owned", n->term(TxChannel::Link16).owned);
            setBool(s, "sadl_owned", n->term(TxChannel::Sadl).owned);
            lua_rawseti(s, -2, i++);
        }
        return 1;
    });
}
int l_drain_logs(lua_State* L) {
    if (!hasBufferedDcsLogs()) return 0;
    try {
        const auto lines = drainDcsLogs();
        return lines.empty() ? 0 : pushLuaArray(L, lines, [](lua_State* ls, const string& s) {
            lua_pushstring(ls, s.c_str());
        });
    } catch (...) { return 0; }
}
}  // namespace
void notifyProcessTerminating() noexcept { g_process_terminating.store(true, std::memory_order_release); }
int registerLuaModule(lua_State* L) {
    struct LuaReg { const char* name; lua_CFunction fn; };
    static constexpr array<LuaReg, 15> kRegs = {{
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
    lua_createtable(L, 0, static_cast<int>(kRegs.size()) + 1);
    setStr(L, "version", DCS_BRIDGE_VERSION);
    for (const auto& r : kRegs) {
        lua_pushcclosure(L, r.fn, 0);
        lua_setfield(L, -2, r.name);
    }
    return 1;
}
}  // namespace dcs_bridge
BOOL WINAPI DllMain(HINSTANCE /*hinst*/, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_DETACH && lpvReserved != nullptr) dcs_bridge::notifyProcessTerminating();
    return TRUE;
}
extern "C" __declspec(dllexport) int luaopen_DatalinkBridge(lua_State* L) {
    dcs::pinCurrentModule(reinterpret_cast<const void*>(&luaopen_DatalinkBridge));
    return dcs_bridge::registerLuaModule(L);
}
