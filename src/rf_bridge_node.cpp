#include "rf_bridge_node.hpp"

#include "csv_utils.hpp"
#include "dcs_codec_adapter.hpp"
#include "rtti_checker.hpp"
#include "shadow_vtable.hpp"

#include <malloc.h>

#include <algorithm>
#include <atomic>
#include <type_traits>
#include <bitset>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace MapCoordsSpace {
class MapCoords {
public:
    // Exact mangled symbols verified in WorldGeneral.def:
    // ?GetCoords@MapCoords@MapCoordsSpace@@SAXNNAEAN0@Z
    DCS_DLLIMPORT static void GetCoords(double lat_deg, double lon_deg,
                                        double& out_x, double& out_z);
    // ?LatLon@MapCoords@MapCoordsSpace@@SAXNNAEAN0@Z
    DCS_DLLIMPORT static void LatLon(double x, double z,
                                     double& out_lat_deg, double& out_lon_deg);
};
}  // namespace MapCoordsSpace

class wControl;
// ?getGroup@@YAPEAVwControl@@PEBVMovingObject@@@Z
DCS_DLLIMPORT wControl* getGroup(const MovingObject* unit);

// ?GetModelTime@wTime@@SANXZ (World.def)
class wTime {
public:
    DCS_DLLIMPORT static double GetModelTime();
};

namespace dcs_bridge {
namespace {

constexpr std::size_t kTransiverOwnerBytes = wDatalinkCommunicator::kTransiverOwnerSize;
constexpr std::size_t kStatusBytes = sizeof(DlinkNetSendTransiverStatusCmn);
constexpr std::size_t kDlCommBytes = sizeof(wDatalinkCommunicator);

constexpr double kLink16FreqHz = 1092500000.0;
constexpr double kLink16BwHz = 3000000.0;
constexpr double kSadlFreqHz = 422750000.0;
constexpr double kSadlBwHz = 20000.0;
constexpr double kRxSensitivityVm = 2.5e-6;
constexpr double kTxPowerW = 100.0;

constexpr double kAttachHalfExtentM = 25.0;
constexpr double kSenderHalfExtentM = 500.0;
constexpr double kStatsLogIntervalSec = 30.0;
constexpr double kRadToDeg = 57.295779513082320876;
constexpr double kMsToKnots = 1.9438444924406047;
constexpr double kMetersToFeet = 3.280839895013123;
constexpr double kAirborneSpeedThresholdMs = 20.0;  // Safe kinematic heuristic (unverified wsType).
constexpr double kRecipientStaleSec = 60.0;

constexpr int kMaxBoxCandidates = 64;
constexpr int kMaxFallbackCandidates = 4096;
constexpr std::size_t kObjectIdOffset = 0x1Cu;
constexpr std::size_t kLinkHostOffset = 0x100u;

enum DllSlot : std::size_t {
    kDllWRadio = 0,
    kDllEdCore = 1,
    kDllWorldGen = 2,
    kDllEdObjects = 3,
    kDllWorld = 4,
    kDllCount = 5,
};

constexpr const wchar_t* kDllNames[kDllCount] = {
    L"wRadio.dll", L"edCore.dll", L"WorldGeneral.dll", L"edObjects.dll", L"World.dll",
};

struct MailHashNode {
    MailHashNode* next;
    MailHashNode* prev;
    std::uint32_t msg_id;
    std::uint32_t pad;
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
        : mutex_ptr(mtx), unlock_fn(unlock) {
        if (mutex_ptr != nullptr && lock != nullptr) {
            lock(mutex_ptr);
        }
    }
    ~EdMutexGuard() noexcept {
        if (mutex_ptr != nullptr && unlock_fn != nullptr) {
            unlock_fn(mutex_ptr);
        }
    }
    EdMutexGuard(const EdMutexGuard&) = delete;
    EdMutexGuard& operator=(const EdMutexGuard&) = delete;
};

struct PeriodicTimer {
    bool active = false;
    double last_sec = 0.0;

    void reset(double sec = 0.0) noexcept {
        active = false;
        last_sec = sec;
    }
    bool elapsed(double now_sec, double interval_sec) const noexcept {
        return !active || (now_sec - last_sec) >= interval_sec;
    }
    void mark(double now_sec) noexcept {
        active = true;
        last_sec = now_sec;
    }
    bool tryFire(double now_sec, double interval_sec) noexcept {
        if (!elapsed(now_sec, interval_sec)) return false;
        mark(now_sec);
        return true;
    }
};

struct ChannelMeta {
    DatalinkTypes dl_type;
    const char* label;
    double default_freq_hz;
    double default_bw_hz;
    double max_freq_hz;
    double max_bw_hz;
    std::uint32_t mail_net_mask;
};

constexpr ChannelMeta channelMeta(TxChannel ch) noexcept {
    if (ch == TxChannel::Link16) {
        return {DATALINK_TYPE_LINK16, "Link-16", kLink16FreqHz, kLink16BwHz, 5.0e9, 5.0e8, 0x1Fu};
    }
    return {DATALINK_TYPE_SADL, "SADL", kSadlFreqHz, kSadlBwHz, 3.0e9, 5.0e7, 0x0Fu};
}

constexpr std::size_t coalIdx(int coalition) noexcept {
    return (coalition == kCoalitionBlue) ? 1u : 0u;
}

constexpr std::size_t chIdx(TxChannel ch) noexcept {
    return (ch == TxChannel::Link16) ? 1u : 0u;
}

bool statsChanged(const BridgeStats& a, const BridgeStats& b) noexcept {
    for (std::size_t i = 0u; i + 3u < kStatFields.size(); ++i) {
        const auto m = kStatFields[i].member;
        if (a.*m != b.*m) return true;
    }
    return false;
}

std::atomic<bool> g_process_terminating{false};
void* g_mail_hook_runtime = nullptr;

// Function-local leaky singleton avoids cross-TU static destruction order UB at ExitProcess.
std::unordered_map<const void*, DispatchEntry>& commDispatchMap() {
    static auto* map = new std::unordered_map<const void*, DispatchEntry>();
    return *map;
}

bool lookupDispatch(void* self, DispatchEntry& out) noexcept {
    auto& dispatch = commDispatchMap();
    if (const auto it = dispatch.find(self);
        it != dispatch.end() && it->second.runtime != nullptr) {
        out = it->second;
        return true;
    }
    return false;
}

std::uint64_t fnv1a64Update(std::uint64_t hash, const void* data, std::size_t len) noexcept {
    constexpr std::uint64_t kFnvPrime = 1099511628211ull;
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0u; i < len; ++i) {
        hash ^= static_cast<std::uint64_t>(bytes[i]);
        hash *= kFnvPrime;
    }
    return hash;
}

std::string edPtrToStd(const ed::string* s) {
    return (s != nullptr) ? edToStd(*s) : std::string{};
}

ObjectID readObjectId(const void* moving_obj) noexcept {
    ObjectID id = 0u;
    std::memcpy(&id, static_cast<const std::byte*>(moving_obj) + kObjectIdOffset, sizeof(id));
    return id;
}

bool isFiniteVec3(const osg::Vec3d& pt) noexcept {
    return std::isfinite(pt.x) && std::isfinite(pt.y) && std::isfinite(pt.z);
}

bool isFiniteVel(const osg::Vec3f* vel) noexcept {
    return vel != nullptr && std::isfinite(vel->x) && std::isfinite(vel->y) && std::isfinite(vel->z);
}

double computeSpeedMs(const osg::Vec3f* vel) noexcept {
    if (!isFiniteVel(vel)) return 0.0;
    return std::sqrt(static_cast<double>(vel->x) * vel->x +
                     static_cast<double>(vel->y) * vel->y +
                     static_cast<double>(vel->z) * vel->z);
}

double computeCourseDeg(const osg::Vec3f* vel) noexcept {
    if (!isFiniteVel(vel)) return 0.0;
    // DCS world coordinates: X = North, Y = Up, Z = East.
    double deg = std::atan2(static_cast<double>(vel->z), static_cast<double>(vel->x)) * kRadToDeg;
    return (deg < 0.0) ? (deg + 360.0) : deg;
}

bool isValidCoalition(int coalition) noexcept {
    return coalition == kCoalitionRed || coalition == kCoalitionBlue;
}

bool isValidNetSpec(double freq_hz, double bw_hz, const ChannelMeta& meta) noexcept {
    return std::isfinite(freq_hz) && freq_hz >= 1.0e6 && freq_hz <= meta.max_freq_hz &&
           std::isfinite(bw_hz) && bw_hz >= 100.0 && bw_hz <= meta.max_bw_hz;
}

// Single source of truth for DCS engine symbol imports.
// DATA exports return T**; dereference and null-check both levels at call sites.
// Win64 x64 ABI passes >8-byte structs (cPointerTemplate<MovingObject>) by pointer;
// pass &link directly to avoid shallow-copying the intrusive LinkBase list node.
// Hidden sret output pointer is passed in RDX on member calls (e.g. mo_get_point).
#define DCS_ENGINE_SYMBOLS(X)                                                                                                   \
    X(kDllEdObjects, "?instance@viObjectManager@@2PEAV1@EA", pp_vi_obj_mgr, void**, true)                                       \
    X(kDllWorldGen, "?globalWorldManager@@3PEAVWorldManager@@EA", pp_world_mgr, void**, true)                                   \
    X(kDllEdCore, "?globalMail@@3PEAVServer@Mail@@EA", pp_global_mail, void**, false)                                           \
    X(kDllEdCore, "?lock@mutex@ed@@QEAAXXZ", ed_mutex_lock, void(__fastcall*)(void*), false)                                    \
    X(kDllEdCore, "?unlock@mutex@ed@@QEAAXXZ", ed_mutex_unlock, void(__fastcall*)(void*), false)                                \
    X(kDllEdCore, "??0LinkBase@@QEAA@XZ", link_ctor, void(__fastcall*)(void*), true)                                            \
    X(kDllEdCore, "??1LinkBase@@QEAA@XZ", link_dtor, void(__fastcall*)(void*), true)                                            \
    X(kDllEdCore, "?Set@LinkBase@@IEAAXPEAVLinkHost@@@Z", link_set, void(__fastcall*)(void*, void*), true)                      \
    X(kDllEdCore, "?format@?$basic_string@D@ed@@QEAAAEAV12@PEBDZZ", ed_str_format, ed::string*(__cdecl*)(ed::string*, const char*, ...), false) \
    X(kDllEdObjects, "?GetBoxList@viObjectManager@@QEAAHAEBVVec3f@osg@@0PEAPEAVviObject@@HI@Z", get_box_list, int(__fastcall*)(void*, const osg::Vec3f&, const osg::Vec3f&, void**, int, unsigned int), true) \
    X(kDllWorldGen, "?ID_OF_Human@WorldManager@@QEAAIXZ", id_of_human, ObjectID(__fastcall*)(void*), false)                     \
    X(kDllWorldGen, "?Coalition@MovingObject@@QEBA?BW4wcCoalitionName@@XZ", mo_coalition, const int(__fastcall*)(const void*), true) \
    X(kDllWorldGen, "?GetPoint@MovingObject@@UEAA?AVVec3d@osg@@XZ", mo_get_point, osg::Vec3d*(__fastcall*)(void*, osg::Vec3d*), true) \
    X(kDllWorldGen, "?IsDead@MovingObject@@UEBA_NXZ", mo_is_dead, bool(__fastcall*)(const void*), true)                         \
    X(kDllWorldGen, "?VectorVelocity@MovingObject@@UEBAAEBVVec3f@osg@@XZ", mo_velocity, const osg::Vec3f*(__fastcall*)(const void*), true) \
    X(kDllWorldGen, "?getName@MovingObject@@QEBAAEBV?$basic_string@D@ed@@XZ", mo_get_name, const ed::string*(__fastcall*)(const void*), true) \
    X(kDllWRadio, "??0wTransiverOwner@@QEAA@_N@Z", tr_ctor, void(__fastcall*)(void*, bool), true)                               \
    X(kDllWRadio, "??1wTransiverOwner@@UEAA@XZ", tr_dtor, void(__fastcall*)(void*), true)                                       \
    X(kDllWRadio, "?setPosition@wTransiver@@UEAAXPEAVviObject@@@Z", tr_set_pos, void(__fastcall*)(void*, void*), true)          \
    X(kDllWRadio, "?setDevices@wTransiver@@UEAAXNN@Z", tr_set_devices, void(__fastcall*)(void*, double, double), true)          \
    X(kDllWRadio, "?setExactFrequency@wTransiver@@UEAAXN@Z", tr_set_exact_freq, void(__fastcall*)(void*, double), true)         \
    X(kDllWRadio, "?setBandWidth@wTransiver@@UEAAXN@Z", tr_set_bw, void(__fastcall*)(void*, double), true)                      \
    X(kDllWRadio, "?setModulation@wTransiver@@UEAAXW4wModulation@@@Z", tr_set_mod, void(__fastcall*)(void*, int), true)         \
    X(kDllWRadio, "?setUseFrequencySelectivity@wTransiver@@UEAAX_N0@Z", tr_set_freq_sel, void(__fastcall*)(void*, bool, bool), true) \
    X(kDllWRadio, "?setReceiverOnOff@wTransiver@@UEAAX_N@Z", tr_set_rx, void(__fastcall*)(void*, bool), true)                   \
    X(kDllWRadio, "?setTransmitterOnOff@wTransiver@@UEAAX_N@Z", tr_set_tx, void(__fastcall*)(void*, bool), true)                \
    X(kDllWRadio, "?update@wTransiver@@UEAAXXZ", tr_update, void(__fastcall*)(void*), true)                                     \
    X(kDllWRadio, "??0DlinkNetSendTransiverStatusCmn@@QEAA@W4DatalinkTypes@@V?$cPointerTemplate@VMovingObject@@@@@Z", status_ctor, void(__fastcall*)(void*, DatalinkTypes, cPointerTemplate<MovingObject>*), true) \
    X(kDllWRadio, "??0wDatalinkCommunicator@@QEAA@V?$cPointerTemplate@VMovingObject@@@@IIPEAVIwTransiver@@W4DatalinkTypes@@PEAVNetSendTransiverStatus@0@@Z", dl_ctor, void(__fastcall*)(void*, cPointerTemplate<MovingObject>*, unsigned int, unsigned int, void*, DatalinkTypes, void*), true) \
    X(kDllWRadio, "??1wDatalinkCommunicator@@UEAA@XZ", dl_dtor, void(__fastcall*)(void*), true)                                 \
    X(kDllWRadio, "?send_msg@wDatalinkCommunicator@@UEAAXAEBUdatalink_msg@@@Z", dl_send_msg, void(__fastcall*)(void*, const datalink_msg&), true) \
    X(kDllWRadio, "?send_msg@wDatalinkCommunicator@@UEAAX$$QEAUdatalink_msg@@@Z", dl_send_msg_rvalue, void(__fastcall*)(void*, datalink_msg&&), false) \
    X(kDllWRadio, "?getCommunicator@wDatalinkCommunicator@@UEAAAEAVwCommunicator@@XZ", dl_get_comm, void*(__fastcall*)(void*), true) \
    X(kDllWRadio, "?getCommunicator@wNetDatalinkCommunicator@@UEAAAEAVwCommunicator@@XZ", net_dl_get_comm, void*(__fastcall*)(void*), false) \
    X(kDllWRadio, "?getEnabledReceiversBits@wDatalinkCommunicatorCmn@@UEBAAEBV?$bitset@$0CA@@std@@XZ", dl_get_rx_bits, const std::bitset<32>*(__fastcall*)(const void*), false) \
    X(kDllWRadio, "?setEnabledReceiverBits@wDatalinkCommunicator@@UEAAXAEBV?$bitset@$0CA@@std@@@Z", dl_set_rx_bits, void(__fastcall*)(void*, const std::bitset<32>&), true) \
    X(kDllWRadio, "?setDefaultTransceiversBits@wCommunicator@@UEAAXAEBV?$bitset@$0CA@@std@@@Z", comm_set_default_bits, void(__fastcall*)(void*, const std::bitset<32>&), true) \
    X(kDllWRadio, "?getTransiver@wCommunicator@@QEBAPEAVIwTransiver@@H@Z", comm_get_transiver, void*(__fastcall*)(const void*, int), false) \
    X(kDllWRadio, "?addTransiver@wCommunicator@@UEAAXPEAVIwTransiver@@@Z", comm_add_transiver, void(__fastcall*)(void*, void*), false) \
    X(kDllWRadio, "?removeTransiver@wCommunicator@@UEAAXPEAVIwTransiver@@@Z", comm_remove_transiver, void(__fastcall*)(void*, void*), false) \
    X(kDllWRadio, "?getFrequency@wTransiver@@UEBANXZ", tr_get_freq, double(__fastcall*)(const void*), false)                    \
    X(kDllWRadio, "?getBandWidth@wTransiver@@UEBANXZ", tr_get_bw, double(__fastcall*)(const void*), false)                      \
    X(kDllWRadio, "?getModulation@wTransiver@@UEBA?AW4wModulation@@XZ", tr_get_mod, int(__fastcall*)(const void*), false)     \
    X(kDllWRadio, "?sendAllTransceiversAsyncnet@wDatalinkCommunicator@@UEAAXH@Z", dl_send_all_tr_asyncnet, void(__fastcall*)(void*, int), false) \
    X(kDllWRadio, "?sendDlnkTransceiver@wCommMail@@SAXI_N0EEMMNMW4wModulation@@H@Z", send_dlnk_transceiver, void(__fastcall*)(ObjectID, bool, bool, unsigned char, unsigned char, float, float, double, float, int, int), false) \
    X(kDllWRadio, "?sendDlnkEnabledReceiversBits@wCommMail@@SAXIW4DatalinkTypes@@AEBV?$bitset@$0CA@@std@@H@Z", send_dlnk_rx_bits, void(__fastcall*)(ObjectID, DatalinkTypes, const std::bitset<32>&, int), false) \
    X(kDllWRadio, "?getDL_type@wDatalinkCommunicatorCmn@@QEBA?AW4DatalinkTypes@@XZ", dl_get_type, int(__fastcall*)(const void*), false) \
    X(kDllWRadio, "?receive_msg@wDatalinkCommunicator@@UEAAXAEBUdatalink_msg@@@Z", dl_recv_target, void*, true)

struct SymbolBindingDesc {
    std::size_t dll_idx;
    const char* symbol;
    std::size_t offset;
    bool required;
};

}  // namespace

void notifyProcessTerminating() noexcept {
    g_process_terminating.store(true, std::memory_order_release);
}

bool isProcessTerminating() noexcept {
    return g_process_terminating.load(std::memory_order_acquire);
}

struct DcsBridgeRuntime::Impl : public IEntityLookup, public ITxSink {
    struct EngineBindings {
        std::array<HMODULE, kDllCount> modules{};
#define DCS_DECL_FIELD(dll, sym, field, type, req) std::type_identity_t<type> field = nullptr;
        DCS_ENGINE_SYMBOLS(DCS_DECL_FIELD)
#undef DCS_DECL_FIELD
        std::ptrdiff_t mo_get_dl_term_slot = -1;
        bool required_ready = false;

        bool ready() const noexcept { return required_ready; }
    };

    struct TransceiverSpec {
        double freq_hz = 0.0;
        double bw_hz = 20000.0;
        int modulation = 0;
    };

    struct TerminalHandle {
        void* transiver = nullptr;
        void* status = nullptr;
        void* comm = nullptr;
        std::vector<void*> extra_transivers;
        bool owned = false;
        bool borrow_rejected = false;
        ShadowVtableHook hook;
    };

    struct BridgeNode {
        ObjectID object_id = 0;
        cPointerTemplate<MovingObject>* unit_link = nullptr;
        int coalition = 0;
        std::size_t slot = 0;
        std::string sanitized_callsign;
        double last_x = 0.0;
        double last_y = 0.0;
        double last_z = 0.0;
        double attach_model_time = 0.0;
        double last_borrow_retry_time = 0.0;
        std::array<TerminalHandle, 2> terms{};

        TerminalHandle& term(TxChannel ch) noexcept { return terms[chIdx(ch)]; }
        const TerminalHandle& term(TxChannel ch) const noexcept { return terms[chIdx(ch)]; }
    };

    struct CachedEntity {
        EntityInfo info;
        double x = 0.0;
        double y = 0.0;
        double z = 0.0;
        double last_seen_sec = 0.0;
        bool has_pos = false;
        bool seen_l16 = false;
        bool seen_sadl = false;
    };

    template <std::size_t MaxEntries>
    class TimedHashDedup {
    public:
        void clear() noexcept {
            entries_.fill(Entry{});
            write_idx_ = 0u;
        }
        bool has(std::uint64_t key, double now_sec, double window_sec) noexcept {
            bool found = false;
            for (auto& e : entries_) {
                if (!e.valid) continue;
                if (std::abs(now_sec - e.model_time) > window_sec) {
                    e.valid = false;
                    continue;
                }
                if (e.key_hash == key) found = true;
            }
            return found;
        }
        void record(std::uint64_t key, double now_sec) noexcept {
            for (auto& e : entries_) {
                if (e.valid && e.key_hash == key) {
                    e.model_time = now_sec;
                    return;
                }
            }
            entries_[write_idx_] = Entry{key, now_sec, true};
            write_idx_ = (write_idx_ + 1u) % MaxEntries;
        }

    private:
        struct Entry {
            std::uint64_t key_hash = 0u;
            double model_time = 0.0;
            bool valid = false;
        };
        std::array<Entry, MaxEntries> entries_{};
        std::size_t write_idx_ = 0u;
    };

    using Mail0x13C9CallbackFn = void(__fastcall*)(ObjectID recipient_id, unsigned char dl_type,
                                                   const datalink_msg& msg);

    static constexpr std::size_t kMaxCapturedFrames = 64u;
    static constexpr std::size_t kMaxExtraTransivers = 7u;
    static constexpr int kMaxChannelTransivers = 8;
    static constexpr double kRxDedupWindowSec = 0.20;
    static constexpr double kMailTxDedupWindowSec = 0.50;
    static constexpr double kBorrowUpgradeWindowSec = 20.0;
    static constexpr double kBorrowUpgradeIntervalSec = 1.0;
    static constexpr double kNetSyncIntervalSec = 1.0;
    static constexpr double kMpSadlAdvIntervalSec = 4.0;
    static constexpr std::size_t kMaxRxDedupEntries = 512u;
    static constexpr std::size_t kMaxMailTxDedupEntries = 256u;

    Impl() : core_(cfg_, codec_, *this, *this) {
        resetDatalinkMsg(scratch_tx_msg_);
        resetDatalinkMsg(scratch_rx_msg_);
        LARGE_INTEGER freq{};
        if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
            qpc_freq_ = freq.QuadPart;
        }
        core_.setDiagnosticLogger([](std::string_view line) { dcsLog(line); });
    }

    ~Impl() {
        onMissionStop();
    }

    static void resetDatalinkMsg(datalink_msg& msg) noexcept {
        std::memset(&msg, 0, sizeof(msg));
        msg.message.storage.sso_buf[0] = '\0';
        msg.message.length = 0u;
        msg.message.capacity = 15u;
    }

    void prepareDatalinkMsg(datalink_msg& msg, ObjectID sender_id, std::string_view csv) noexcept {
        msg.senderID = sender_id;
        std::memset(msg._unknown_0x04, 0, sizeof(msg._unknown_0x04));
        msg.is_text_info = true;  // +0x75 MUST be true for text datalinks.
        std::memset(msg._pad_0x76, 0, sizeof(msg._pad_0x76));
        std::memset(msg._unknown_0x98, 0, sizeof(msg._unknown_0x98));
        codec_.assignEdString(msg.message, csv);
    }

    void recordCapturedFrame(std::deque<CapturedFrame>& q, ObjectID node_id,
                             TxChannel ch, ObjectID sender_id, std::string_view csv) {
        if (!cfg_.enable_test_hooks) return;
        while (q.size() >= kMaxCapturedFrames) q.pop_front();
        q.push_back(CapturedFrame{node_id, ch, sender_id, std::string(csv), current_model_time_});
    }

    void clearCapturedFrames() noexcept {
        captured_rx_.clear();
        captured_rx_.shrink_to_fit();
        captured_tx_.clear();
        captured_tx_.shrink_to_fit();
    }

    bool refreshBindings() noexcept {
        std::array<HMODULE, kDllCount> cur{};
        bool any_changed = false;
        bool all_modules_loaded = true;
        for (std::size_t i = 0u; i < kDllCount; ++i) {
            cur[i] = GetModuleHandleW(kDllNames[i]);
            any_changed = any_changed || (cur[i] != api_.modules[i]);
            if (cur[i] == nullptr) all_modules_loaded = false;
        }
        if (cur[kDllEdCore] != api_.modules[kDllEdCore]) {
            resetDatalinkMsg(scratch_tx_msg_);
            resetDatalinkMsg(scratch_rx_msg_);
        }
        if (any_changed) clearRttiCache();
        if (!any_changed && api_.ready()) return true;

        api_ = EngineBindings{};
        api_.modules = cur;

        static constexpr SymbolBindingDesc kSymbols[] = {
#define DCS_SYM_DESC(dll, sym, field, type, req) {dll, sym, offsetof(EngineBindings, field), req},
            DCS_ENGINE_SYMBOLS(DCS_SYM_DESC)
#undef DCS_SYM_DESC
        };

        bool required_ok = all_modules_loaded;
        auto* dst_base = reinterpret_cast<std::byte*>(&api_);
        for (const auto& desc : kSymbols) {
            void* addr = nullptr;
            if (api_.modules[desc.dll_idx] != nullptr) {
                addr = reinterpret_cast<void*>(GetProcAddress(api_.modules[desc.dll_idx], desc.symbol));
            }
            if (desc.required && addr == nullptr) {
                required_ok = false;
            }
            std::memcpy(dst_base + desc.offset, &addr, sizeof(addr));
        }
        api_.required_ready = required_ok;

        resolveGetDatalinkTerminalSlot();
        return api_.ready();
    }

    void resetMissionRuntimeState() noexcept {
        mission_active_ = false;
        fallback_scan_done_ = false;
        step_timer_.reset();
        has_model_time_ = false;
        current_model_time_ = 0.0;
        stats_log_timer_.reset();
        last_logged_stats_ = BridgeStats{};
        net_sync_timer_.reset();
        mp_sadl_adv_timer_.reset();
        logged_mp_sadl_adv_ = false;
        for (auto& coal_nets : nets_) {
            for (auto& ch_nets : coal_nets) ch_nets.clear();
        }
        rx_dedup_.clear();
        mail_tx_dedup_.clear();
        slot_used_mask_ = 0u;
        active_players_ = 0u;
        in_bridge_send_ = false;
    }

    void onMissionStart(bool is_multiplayer) {
        onMissionStop();
        sim_thread_id_ = GetCurrentThreadId();
        if (!cfg_.enable_test_hooks) clearCapturedFrames();
        is_multiplayer_ = is_multiplayer;
        mission_active_ = true;
        codec_ready_ = false;

        if (!refreshBindings()) {
            dcsLog("onMissionStart: required DCS engine symbols unavailable; bridging disabled");
            return;
        }
        codec_.refreshModuleHandles();
        std::string report;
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
                node.term(TxChannel::Link16).hook.abandon();
                node.term(TxChannel::Sadl).hook.abandon();
            }
            nodes_.clear();
            if (g_mail_hook_runtime == this) g_mail_hook_runtime = nullptr;
            mission_active_ = false;
            return;
        }
        restoreMail0x13C9Hook();
        detachAllNodes();
        mission_entities_.clear();
        entity_cache_.clear();
        clearCapturedFrames();
        core_.reset();
        resetMissionRuntimeState();
    }

    void handleModelTimeRewind(double now_sec) noexcept {
        if (!std::isfinite(now_sec)) return;
        if (has_model_time_ && now_sec < current_model_time_) {
            entity_cache_.clear();
            rx_dedup_.clear();
            mail_tx_dedup_.clear();
            step_timer_.reset(now_sec);
            stats_log_timer_.reset(now_sec);
            net_sync_timer_.reset(now_sec);
            mp_sadl_adv_timer_.reset(now_sec);
        }
        has_model_time_ = true;
        current_model_time_ = now_sec;
    }

    void configure(const BridgeConfig& cfg) {
        cfg_ = cfg;
        normalizeConfig(cfg_);
        if (!cfg_.enable_test_hooks) clearCapturedFrames();
        core_.configure(cfg_);
    }

    bool debugInject(ObjectID node_object_id, TxChannel channel, ObjectID sender_object_id,
                     std::string_view raw_csv, bool is_tx, std::string& out_error) {
        out_error.clear();
        auto fail = [&](const char* msg) {
            out_error = msg;
            return false;
        };
        if (!cfg_.enable_test_hooks) return fail("test hooks disabled");
        if (!mission_active_) return fail("mission not active");
        if (!codec_ready_) return fail("codec not ready");
        if (raw_csv.empty()) return fail("empty csv");
        auto it = nodes_.find(node_object_id);
        if (it == nodes_.end()) return fail("unknown bacn node");
        if (!is_tx) {
            void* const comm = it->second.term(channel).comm;
            if (comm == nullptr) return fail("terminal comm unavailable");
            if (!commDispatchMap().contains(comm)) return fail("terminal dispatch missing");
            if (!refreshBindings()) return fail("engine bindings unavailable");
            prepareDatalinkMsg(scratch_rx_msg_, sender_object_id, raw_csv);
            ingestCommFrame(comm, channel, scratch_rx_msg_, false, false);
            return true;
        }
        if (!refreshBindings()) return fail("engine bindings unavailable");
        TxEnvelope env{TxPriority::MiniSpiAndHostileGround, channel, sender_object_id, std::string(raw_csv)};
        send(node_object_id, env);
        return true;
    }

    std::vector<CapturedFrame> debugDrainQueue(std::deque<CapturedFrame>& q) {
        if (!cfg_.enable_test_hooks) return {};
        std::vector<CapturedFrame> out(std::make_move_iterator(q.begin()),
                                       std::make_move_iterator(q.end()));
        q.clear();
        return out;
    }

    std::vector<DebugNodeInfo> debugGetNodes() const {
        if (!cfg_.enable_test_hooks) return {};
        std::vector<DebugNodeInfo> out;
        out.reserve(nodes_.size());
        for (const auto& [id, node] : nodes_) {
            (void)id;
            out.push_back(DebugNodeInfo{node.object_id, node.coalition, node.slot,
                                        node.term(TxChannel::Link16).owned,
                                        node.term(TxChannel::Sadl).owned});
        }
        return out;
    }

    template <typename Visitor>
    void forEachMovingObjectInBox(double x, double z, double y_min, double y_max,
                                  double xz_half_extent_m, Visitor&& visitor) const noexcept {
        if (!api_.ready() || !api_.pp_vi_obj_mgr || !*api_.pp_vi_obj_mgr ||
            !std::isfinite(x) || !std::isfinite(z) || !std::isfinite(y_min) || !std::isfinite(y_max)) {
            return;
        }
        const float hx = static_cast<float>(xz_half_extent_m);
        const osg::Vec3f min_pt{static_cast<float>(x) - hx, static_cast<float>(y_min), static_cast<float>(z) - hx};
        const osg::Vec3f max_pt{static_cast<float>(x) + hx, static_cast<float>(y_max), static_cast<float>(z) + hx};
        void* candidates[kMaxBoxCandidates]{};
        const int count = api_.get_box_list(*api_.pp_vi_obj_mgr, min_pt, max_pt,
                                            candidates, kMaxBoxCandidates, 0xFFFFFFFFu);
        for (int i = 0; i < count && i < kMaxBoxCandidates; ++i) {
            void* obj = candidates[i];
            if (obj != nullptr && isMovingObjectRtti(obj) && !visitor(obj)) return;
        }
    }

    void* findMovingObjectInBox(ObjectID id, double x, double z, double y_min, double y_max,
                                double xz_half_extent_m, bool* out_confirmed_dead = nullptr) const noexcept {
        if (out_confirmed_dead != nullptr) *out_confirmed_dead = false;
        void* found = nullptr;
        forEachMovingObjectInBox(x, z, y_min, y_max, xz_half_extent_m, [&](void* obj) {
            if (readObjectId(obj) != id) return true;
            if (api_.mo_is_dead(obj)) {
                if (out_confirmed_dead != nullptr) *out_confirmed_dead = true;
                return false;
            }
            found = obj;
            return false;
        });
        return found;
    }

    void* findClosestMovingObjectInBox(double x, double z, double y_min, double y_max,
                                       double xz_half_extent_m, int exclude_coalition = 0) const noexcept {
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
            if (dist_sq <= best_dist_sq) {
                best_dist_sq = dist_sq;
                best_obj = obj;
            }
            return true;
        });
        return best_obj;
    }

    bool initUnitLink(BridgeNode& node, void* moving_obj) noexcept {
        destroyUnitLink(node);
        if (moving_obj == nullptr || api_.link_ctor == nullptr || api_.link_set == nullptr) return false;
        auto* mem = _aligned_malloc(sizeof(cPointerTemplate<MovingObject>),
                                    alignof(cPointerTemplate<MovingObject>));
        if (mem == nullptr) return false;
        std::memset(mem, 0, sizeof(cPointerTemplate<MovingObject>));
        api_.link_ctor(mem);
        api_.link_set(mem, static_cast<std::byte*>(moving_obj) + kLinkHostOffset);
        node.unit_link = static_cast<cPointerTemplate<MovingObject>*>(mem);
        return true;
    }

    void destroyUnitLink(BridgeNode& node) noexcept {
        if (node.unit_link == nullptr) return;
        if (api_.link_dtor != nullptr) api_.link_dtor(node.unit_link);
        _aligned_free(node.unit_link);
        node.unit_link = nullptr;
    }

    void* resolveNodeObject(const BridgeNode& node) const noexcept {
        if (node.unit_link == nullptr) return nullptr;
        void* host = nullptr;
        std::memcpy(&host, reinterpret_cast<const std::byte*>(node.unit_link) + 0x10u, sizeof(host));
        return (host != nullptr) ? (static_cast<std::byte*>(host) - kLinkHostOffset) : nullptr;
    }

    std::optional<std::size_t> allocSlot() noexcept {
        for (std::size_t i = 0u; i < kMaxBridgeSlots; ++i) {
            const std::uint32_t bit = 1u << static_cast<unsigned>(i);
            if ((slot_used_mask_ & bit) == 0u) {
                slot_used_mask_ |= bit;
                return i;
            }
        }
        return std::nullopt;
    }

    void releaseSlot(std::size_t slot) noexcept {
        if (slot < kMaxBridgeSlots) slot_used_mask_ &= ~(1u << static_cast<unsigned>(slot));
    }

    void* allocConfiguredTransiver(void* moving_obj, const TransceiverSpec& spec,
                                   bool enable_io) noexcept {
        if (moving_obj == nullptr || !api_.ready()) return nullptr;
        void* tr = _aligned_malloc(kTransiverOwnerBytes, 16u);
        if (tr == nullptr) return nullptr;
        std::memset(tr, 0, kTransiverOwnerBytes);
        api_.tr_ctor(tr, false);
        // Snapshot position via setPosition (leaves body_ = nullptr) to avoid _purecall on mid-tick destroy.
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
        if (tr == nullptr) return;
        if (disable_io && api_.tr_set_tx != nullptr && api_.tr_set_rx != nullptr) {
            api_.tr_set_tx(tr, false);
            api_.tr_set_rx(tr, false);
        }
        if (api_.tr_dtor != nullptr) api_.tr_dtor(tr);
        _aligned_free(tr);
    }

    void* queryUnitRawDatalinkTerminal(void* moving_obj, DatalinkTypes dl_type) const noexcept {
        if (moving_obj == nullptr || api_.mo_get_dl_term_slot < 40 ||
            !isReadableMemory(moving_obj, sizeof(void*))) {
            return nullptr;
        }
        void* const* mo_vtab = *reinterpret_cast<void* const* const*>(moving_obj);
        if (mo_vtab == nullptr) return nullptr;
        const ModuleBounds mo_bounds = queryModuleBoundsForAddress(mo_vtab);
        if (mo_bounds.base == 0u ||
            !mo_bounds.contains(&mo_vtab[api_.mo_get_dl_term_slot], sizeof(void*)) ||
            !isExecutableCodePointer(mo_vtab[api_.mo_get_dl_term_slot])) {
            return nullptr;
        }
        using GetDlTermFn = void*(__fastcall*)(const void*, unsigned char);
        void* term = reinterpret_cast<GetDlTermFn>(mo_vtab[api_.mo_get_dl_term_slot])(
            moving_obj, static_cast<unsigned char>(dl_type));
        return (term != nullptr && isReadableMemory(term, sizeof(void*))) ? term : nullptr;
    }

    bool createOwnedTerminal(TerminalHandle& out, void* moving_obj, DatalinkTypes dl_type,
                             double freq_hz, double bandwidth_hz, ObjectID node_id,
                             TxChannel channel) noexcept {
        out = TerminalHandle{};
        out.transiver = allocConfiguredTransiver(moving_obj, TransceiverSpec{freq_hz, bandwidth_hz, 0}, false);
        out.status = _aligned_malloc(kStatusBytes, alignof(DlinkNetSendTransiverStatusCmn));
        out.comm = _aligned_malloc(kDlCommBytes, 16u);
        if (!out.transiver || !out.status || !out.comm) {
            if (out.comm) _aligned_free(out.comm);
            if (out.status) _aligned_free(out.status);
            shutdownAndFreeTransiver(out.transiver, false);
            out = TerminalHandle{};
            return false;
        }
        std::memset(out.status, 0, kStatusBytes);
        std::memset(out.comm, 0, kDlCommBytes);
        out.owned = true;

        auto* const link_host = static_cast<std::byte*>(moving_obj) + kLinkHostOffset;
        alignas(8) cPointerTemplate<MovingObject> status_link{};
        api_.link_ctor(&status_link);
        api_.link_set(&status_link, link_host);
        api_.status_ctor(out.status, dl_type, &status_link);

        alignas(8) cPointerTemplate<MovingObject> comm_link{};
        api_.link_ctor(&comm_link);
        api_.link_set(&comm_link, link_host);
        api_.dl_ctor(out.comm, &comm_link, COMM_NET_FLAG_DATALINK, COMM_NET_FLAG_DATALINK,
                     out.transiver, dl_type, out.status);

        void* const vptr = *reinterpret_cast<void* const*>(out.comm);
        const ModuleBounds owner_bounds = queryModuleBoundsForAddress(vptr);
        if (!out.hook.install(out.comm, api_.dl_recv_target,
                              reinterpret_cast<void*>(&Impl::onReceiveThunk),
                              owner_bounds, true)) {
            dcsLog("Failed to install shadow vtable hook on owned wDatalinkCommunicator");
            destroyTerminal(out);
            return false;
        }

        commDispatchMap()[out.comm] = DispatchEntry{
            this, node_id, channel, out.hook.originalFn(), nullptr, nullptr, true};

        // Enable RX/TX strictly AFTER hook installation and commDispatchMap registration.
        const std::bitset<32> bit0(1u);
        api_.tr_set_rx(out.transiver, true);
        api_.tr_update(out.transiver);
        api_.dl_set_rx_bits(out.comm, bit0);
        api_.tr_set_tx(out.transiver, true);
        if (void* embedded_comm = api_.dl_get_comm(out.comm)) {
            api_.comm_set_default_bits(embedded_comm, bit0);
        }
        return true;
    }

    void resolveGetDatalinkTerminalSlot() noexcept {
        if (api_.mo_get_dl_term_slot >= 40) return;
        HMODULE h_transport = GetModuleHandleW(L"Transport.dll");
        if (h_transport == nullptr) return;
        auto* vtab = reinterpret_cast<void* const*>(
            GetProcAddress(h_transport, "??_7woCar@@6BviObject@@@"));
        auto* target_fn = reinterpret_cast<void*>(
            GetProcAddress(h_transport, "?getDatalinkTerminal@woCar@@UEBAPEAVIwDatalinkTerminal@@E@Z"));
        if (vtab == nullptr || target_fn == nullptr) return;
        const ModuleBounds transport_bounds = queryModuleBoundsForAddress(target_fn);
        if (transport_bounds.base == 0u) return;

        std::ptrdiff_t matched_slot = -1;
        int match_count = 0;
        for (std::ptrdiff_t slot = 0; slot < 96 && transport_bounds.contains(&vtab[slot], sizeof(void*)); ++slot) {
            if (vtab[slot] == target_fn) {
                matched_slot = slot;
                ++match_count;
            }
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
        if (api_.dl_get_type == nullptr) return false;
        void* existing = queryUnitRawDatalinkTerminal(moving_obj, dl_type);
        if (existing == nullptr || commDispatchMap().contains(existing)) return false;

        void* const vptr = *reinterpret_cast<void* const*>(existing);
        const ModuleBounds owner_bounds = queryModuleBoundsForAddress(vptr);
        if (owner_bounds.base == 0u ||
            (!hasMsvcRttiBase(existing, ".?AVwDatalinkCommunicator@@", owner_bounds, true) &&
             !hasMsvcRttiBase(existing, ".?AVwDatalinkCommunicatorCmn@@", owner_bounds, true))) {
            return false;
        }
        if (api_.dl_get_type(existing) != static_cast<int>(dl_type)) return false;

        const char* label = channelMeta(channel).label;
        if (!out.hook.install(existing, api_.dl_recv_target,
                              reinterpret_cast<void*>(&Impl::onReceiveThunk),
                              owner_bounds, false)) {
            if (out_permanent_reject != nullptr) *out_permanent_reject = true;
            dcsLog(formatStr("Borrowed %s terminal on unit %u overrides receive_msg or crosses module bounds; skipping hook safely",
                             label, node_id));
            return false;
        }

        void* orig_send_const = nullptr;
        void* orig_send_rvalue = nullptr;
        const bool hooked_send_const =
            api_.dl_send_msg != nullptr &&
            out.hook.hookAdditionalSlot(reinterpret_cast<void*>(api_.dl_send_msg),
                                        reinterpret_cast<void*>(&Impl::onSendConstThunk),
                                        &orig_send_const);
        const bool hooked_send_rvalue =
            api_.dl_send_msg_rvalue != nullptr &&
            out.hook.hookAdditionalSlot(reinterpret_cast<void*>(api_.dl_send_msg_rvalue),
                                        reinterpret_cast<void*>(&Impl::onSendRvalueThunk),
                                        &orig_send_rvalue);

        out.comm = existing;
        out.owned = false;
        commDispatchMap()[out.comm] = DispatchEntry{
            this, node_id, channel, out.hook.originalFn(), orig_send_const, orig_send_rvalue, false};

        dcsLog(formatStr("Borrowed existing %s terminal on unit %u (send_const=%d send_rvalue=%d)",
                         label, node_id, hooked_send_const ? 1 : 0, hooked_send_rvalue ? 1 : 0));
        return true;
    }

    bool attachChannelTerminal(TerminalHandle& out, void* moving_obj, ObjectID node_id,
                               TxChannel channel) noexcept {
        const ChannelMeta meta = channelMeta(channel);
        if (tryBorrowTerminal(out, moving_obj, node_id, meta.dl_type, channel, &out.borrow_rejected)) {
            return true;
        }
        const bool rejected = out.borrow_rejected;
        if (!createOwnedTerminal(out, moving_obj, meta.dl_type,
                                 meta.default_freq_hz, meta.default_bw_hz, node_id, channel)) {
            return false;
        }
        out.borrow_rejected = rejected;
        return true;
    }

    void tryUpgradeChannelTerminal(BridgeNode& node, void* moving_obj, TxChannel channel) noexcept {
        TerminalHandle& term = node.term(channel);
        if (!term.owned || term.borrow_rejected) return;
        const ChannelMeta meta = channelMeta(channel);
        TerminalHandle upgraded{};
        if (!tryBorrowTerminal(upgraded, moving_obj, node.object_id, meta.dl_type, channel,
                               &term.borrow_rejected)) {
            return;
        }
        destroyTerminal(term, true);
        term = std::move(upgraded);
        dcsLog(formatStr("Upgraded BACN node id=%u %s terminal to borrowed", node.object_id, meta.label));
    }

    void tryUpgradeOwnedTerminals(BridgeNode& node, void* moving_obj, double now_sec) noexcept {
        if (moving_obj == nullptr || api_.mo_get_dl_term_slot < 40) return;
        const auto& l16 = node.term(TxChannel::Link16);
        const auto& sadl = node.term(TxChannel::Sadl);
        if ((!l16.owned || l16.borrow_rejected) && (!sadl.owned || sadl.borrow_rejected)) return;
        if ((now_sec - node.attach_model_time) > kBorrowUpgradeWindowSec ||
            (now_sec - node.last_borrow_retry_time) < kBorrowUpgradeIntervalSec) {
            return;
        }
        node.last_borrow_retry_time = now_sec;
        tryUpgradeChannelTerminal(node, moving_obj, TxChannel::Link16);
        tryUpgradeChannelTerminal(node, moving_obj, TxChannel::Sadl);
    }

    void updateTerminalPositions(TerminalHandle& term, void* moving_obj) const noexcept {
        auto refresh = [&](void* tr) {
            if (tr == nullptr) return;
            api_.tr_set_pos(tr, moving_obj);
            api_.tr_update(tr);
        };
        if (term.owned) refresh(term.transiver);
        for (void* extra_tr : term.extra_transivers) refresh(extra_tr);
    }

    void* findMail0x13C9HandlerLocked(std::byte* srv_bytes, void* match_handler) const noexcept {
        if (!isReadableMemory(srv_bytes + 0x40u, 2u * sizeof(void*))) return nullptr;
        const auto* head = *reinterpret_cast<MailHashNode* const*>(srv_bytes + 0x40u);
        const std::size_t count = *reinterpret_cast<const std::size_t*>(srv_bytes + 0x48u);
        if (head == nullptr || count == 0u || count > 4096u ||
            !isReadableMemory(head, sizeof(MailHashNode))) {
            return nullptr;
        }
        const MailHashNode* cur = head->next;
        for (std::size_t steps = 0u; cur != nullptr && cur != head && steps < count; ++steps) {
            if (!isReadableMemory(cur, sizeof(MailHashNode))) return nullptr;
            if (cur->msg_id == 0x13C9u && cur->handler != nullptr &&
                (match_handler == nullptr || cur->handler == match_handler)) {
                return cur->handler;
            }
            cur = cur->next;
        }
        return nullptr;
    }

    void installMail0x13C9Hook() noexcept {
        if (mail_hook_installed_ || mail_hook_failed_) return;
        if (api_.pp_global_mail == nullptr || *api_.pp_global_mail == nullptr ||
            api_.ed_mutex_lock == nullptr || api_.ed_mutex_unlock == nullptr ||
            api_.modules[kDllEdCore] == nullptr || api_.modules[kDllWRadio] == nullptr) {
            return;
        }

        auto fail = [&](const char* msg) {
            dcsLog(msg);
            mail_hook_failed_ = true;
        };
        void* srv = *api_.pp_global_mail;
        void* const* srv_vtab = *reinterpret_cast<void* const* const*>(srv);
        if (srv_vtab == nullptr) {
            mail_hook_failed_ = true;
            return;
        }
        const ModuleBounds edcore_bounds = queryModuleBoundsForAddress(srv_vtab);
        if (edcore_bounds.base == 0u ||
            reinterpret_cast<HMODULE>(edcore_bounds.base) != api_.modules[kDllEdCore] ||
            !edcore_bounds.contains(&srv_vtab[4], sizeof(void*)) || srv_vtab[4] == nullptr) {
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
        if (handler == nullptr || !isReadableMemory(handler, 0x28u)) {
            return fail("MP 0x13C9 mail hook skipped: handler entry not found or invalid");
        }

        auto* h_bytes = static_cast<std::byte*>(handler);
        const ModuleBounds wradio_bounds = queryModuleBoundsForAddress(*reinterpret_cast<void* const*>(h_bytes));
        if (wradio_bounds.base == 0u ||
            reinterpret_cast<HMODULE>(wradio_bounds.base) != api_.modules[kDllWRadio]) {
            return fail("MP 0x13C9 mail hook skipped: handler vptr not in wRadio.dll");
        }
        const auto h_msg_id = *reinterpret_cast<const std::uint32_t*>(h_bytes + 0x0Cu);
        const auto h_flags = *reinterpret_cast<const std::uint32_t*>(h_bytes + 0x10u);
        if (h_msg_id != 0x13C9u || h_flags != 0x8000u) {
            return fail("MP 0x13C9 mail hook skipped: handler id/flags mismatch");
        }

        auto* fn_slot = reinterpret_cast<Mail0x13C9CallbackFn*>(h_bytes + 0x20u);
        Mail0x13C9CallbackFn existing_fn = *fn_slot;
        if (existing_fn == &Impl::onMail0x13C9Thunk) {
            mail_0x13c9_handler_ = handler;
            g_mail_hook_runtime = this;
            mail_hook_installed_ = true;
            return;
        }
        if (!wradio_bounds.contains(reinterpret_cast<const void*>(existing_fn), 1u)) {
            return fail("MP 0x13C9 mail hook skipped: callback pointer outside wRadio.dll");
        }
        mail_0x13c9_handler_ = handler;
        orig_mail_0x13c9_fn_ = existing_fn;
        g_mail_hook_runtime = this;
        *fn_slot = &Impl::onMail0x13C9Thunk;
        mail_hook_installed_ = true;
        dcsLog("Installed MP 0x13C9 datalink mail hook");
    }

    void restoreMail0x13C9Hook() noexcept {
        if (mail_hook_installed_ && mail_0x13c9_handler_ != nullptr && orig_mail_0x13c9_fn_ != nullptr &&
            api_.pp_global_mail != nullptr && isReadableMemory(api_.pp_global_mail, sizeof(void*)) &&
            *api_.pp_global_mail != nullptr &&
            api_.ed_mutex_lock != nullptr && api_.ed_mutex_unlock != nullptr) {
            auto* srv_bytes = static_cast<std::byte*>(*api_.pp_global_mail);
            EdMutexGuard lock(srv_bytes + 0x08u, api_.ed_mutex_lock, api_.ed_mutex_unlock);
            if (findMail0x13C9HandlerLocked(srv_bytes, mail_0x13c9_handler_) != nullptr &&
                isReadableMemory(mail_0x13c9_handler_, 0x28u)) {
                auto* fn_slot = reinterpret_cast<Mail0x13C9CallbackFn*>(
                    static_cast<std::byte*>(mail_0x13c9_handler_) + 0x20u);
                if (*fn_slot == &Impl::onMail0x13C9Thunk) {
                    *fn_slot = orig_mail_0x13c9_fn_;
                }
            }
        }
        mail_hook_installed_ = false;
        mail_hook_failed_ = false;
        mail_0x13c9_handler_ = nullptr;
        orig_mail_0x13c9_fn_ = nullptr;
        if (g_mail_hook_runtime == this) g_mail_hook_runtime = nullptr;
        rx_dedup_.clear();
        mail_tx_dedup_.clear();
    }

    static std::uint64_t hashDedupKey(std::uint64_t a, TxChannel channel,
                                      std::uint64_t b, std::string_view csv) noexcept {
        std::uint64_t h = 14695981039346656037ull;
        const auto ch = static_cast<std::uint8_t>(channel);
        h = fnv1a64Update(h, &a, sizeof(a));
        h = fnv1a64Update(h, &ch, sizeof(ch));
        h = fnv1a64Update(h, &b, sizeof(b));
        return fnv1a64Update(h, csv.data(), csv.size());
    }

    void destroyExtraTransivers(TerminalHandle& term, bool remove_from_comm) noexcept {
        if (term.extra_transivers.empty()) return;
        void* wcomm = (remove_from_comm && term.comm != nullptr &&
                       api_.dl_get_comm != nullptr && api_.comm_remove_transiver != nullptr)
                          ? api_.dl_get_comm(term.comm)
                          : nullptr;
        for (void* extra_tr : term.extra_transivers) {
            if (extra_tr == nullptr) continue;
            if (wcomm != nullptr) api_.comm_remove_transiver(wcomm, extra_tr);
            shutdownAndFreeTransiver(extra_tr, true);
        }
        term.extra_transivers.clear();
    }

    bool getUnitDatalinkTermAndComm(void* moving_obj, DatalinkTypes dl_type,
                                    void*& out_term, void*& out_wcomm, bool& out_is_net) const noexcept {
        out_term = nullptr;
        out_wcomm = nullptr;
        out_is_net = false;
        if (api_.dl_get_comm == nullptr) return false;
        void* term = queryUnitRawDatalinkTerminal(moving_obj, dl_type);
        if (term == nullptr) return false;
        const ModuleBounds owner_bounds = queryModuleBoundsForAddress(*reinterpret_cast<void* const*>(term));
        if (owner_bounds.base == 0u) return false;
        if (hasMsvcRttiBase(term, ".?AVwNetDatalinkCommunicator@@", owner_bounds, true)) {
            if (api_.net_dl_get_comm == nullptr) return false;
            out_wcomm = api_.net_dl_get_comm(term);
            out_is_net = true;
        } else if (hasMsvcRttiBase(term, ".?AVwDatalinkCommunicator@@", owner_bounds, true) ||
                   hasMsvcRttiBase(term, ".?AVwDatalinkCommunicatorCmn@@", owner_bounds, true)) {
            out_wcomm = api_.dl_get_comm(term);
        } else {
            return false;
        }
        if (out_wcomm == nullptr) return false;
        out_term = term;
        return true;
    }

    void mirrorNetsToChannelTerminals(TxChannel channel) {
        const ChannelMeta meta = channelMeta(channel);
        const std::size_t ci = chIdx(channel);
        for (auto& [node_id, node] : nodes_) {
            TerminalHandle& term = node.term(channel);
            if (term.comm == nullptr || !isValidCoalition(node.coalition)) continue;
            const auto& nets = nets_[coalIdx(node.coalition)][ci];
            if (nets.empty()) continue;
            void* mo = resolveNodeObject(node);
            void* wcomm = api_.dl_get_comm(term.comm);
            if (mo == nullptr || wcomm == nullptr) continue;

            double existing_freqs[kMaxChannelTransivers]{};
            int existing_count = 0;
            for (int idx = 0; idx < kMaxChannelTransivers; ++idx) {
                void* tr = api_.comm_get_transiver(wcomm, idx);
                if (tr == nullptr) break;
                existing_freqs[existing_count++] = api_.tr_get_freq(tr);
            }

            bool added_any = false;
            for (const auto& spec : nets) {
                if (existing_count >= kMaxChannelTransivers ||
                    term.extra_transivers.size() >= kMaxExtraTransivers) {
                    break;
                }
                bool found = false;
                for (int i = 0; i < existing_count; ++i) {
                    if (isSameDatalinkNetFreq(existing_freqs[i], spec.freq_hz)) {
                        found = true;
                        break;
                    }
                }
                if (found) continue;
                void* extra_tr = allocConfiguredTransiver(mo, spec, true);
                if (extra_tr == nullptr) continue;
                term.extra_transivers.push_back(extra_tr);
                api_.comm_add_transiver(wcomm, extra_tr);
                existing_freqs[existing_count++] = spec.freq_hz;
                added_any = true;
                dcsLog(formatStr("Mirrored %s net onto BACN node id=%u idx=%d freq=%lld bw=%lld",
                                 meta.label, node_id, existing_count - 1,
                                 static_cast<long long>(spec.freq_hz),
                                 static_cast<long long>(spec.bw_hz)));
            }

            if (added_any && existing_count > 0 && existing_count <= kMaxChannelTransivers) {
                const std::bitset<32> mask((1u << static_cast<unsigned>(existing_count)) - 1u);
                api_.dl_set_rx_bits(term.comm, mask);
                api_.comm_set_default_bits(wcomm, mask);
                if (!term.owned && is_multiplayer_ && api_.dl_send_all_tr_asyncnet != nullptr) {
                    api_.dl_send_all_tr_asyncnet(term.comm, 0);
                }
            }
        }
    }

    void syncTransceivers(double now_sec) {
        if (nodes_.empty() || api_.mo_get_dl_term_slot < 40 ||
            api_.comm_get_transiver == nullptr || api_.comm_add_transiver == nullptr ||
            api_.tr_get_freq == nullptr || api_.tr_get_bw == nullptr ||
            api_.tr_get_mod == nullptr || api_.dl_get_comm == nullptr) {
            return;
        }
        if (!net_sync_timer_.tryFire(now_sec, kNetSyncIntervalSec)) return;

        auto recordNet = [](std::vector<TransceiverSpec>& nets, int coal, TxChannel ch,
                            double freq_hz, double bw_hz, int mod) {
            const ChannelMeta meta = channelMeta(ch);
            if (!isValidNetSpec(freq_hz, bw_hz, meta) ||
                static_cast<int>(nets.size()) >= kMaxChannelTransivers) {
                return;
            }
            for (const auto& existing : nets) {
                if (isSameDatalinkNetFreq(existing.freq_hz, freq_hz)) return;
            }
            nets.push_back(TransceiverSpec{freq_hz, bw_hz, mod});
            dcsLog(formatStr("Discovered %s net coal=%d freq=%lld bw=%lld mod=%d",
                             meta.label, coal, static_cast<long long>(freq_hz),
                             static_cast<long long>(bw_hz), mod));
        };

        struct AnchorInfo {
            ObjectID object_id = 0u;
            int base_tr_count = 0;
            std::array<double, kMaxChannelTransivers> base_freqs{};
        };
        std::array<AnchorInfo, 2> anchors{};

        for (const auto& [nid, n] : nodes_) {
            (void)nid;
            if (isValidCoalition(n.coalition)) {
                recordNet(nets_[coalIdx(n.coalition)][chIdx(TxChannel::Sadl)],
                          n.coalition, TxChannel::Sadl, kSadlFreqHz, kSadlBwHz, 0);
            }
        }

        auto probeChannel = [&](void* mo, int coal, TxChannel ch,
                                std::array<double, kMaxChannelTransivers>* out_freqs = nullptr)
                                -> std::pair<bool, int> {
            void* term = nullptr;
            void* wcomm = nullptr;
            bool is_net = false;
            if (!getUnitDatalinkTermAndComm(mo, channelMeta(ch).dl_type, term, wcomm, is_net)) {
                return {false, 0};
            }
            auto& nets = nets_[coalIdx(coal)][chIdx(ch)];
            int tr_count = 0;
            for (int idx = 0; idx < kMaxChannelTransivers; ++idx) {
                void* tr = api_.comm_get_transiver(wcomm, idx);
                if (tr == nullptr) break;
                const double freq_hz = api_.tr_get_freq(tr);
                if (out_freqs != nullptr) (*out_freqs)[static_cast<std::size_t>(idx)] = freq_hz;
                ++tr_count;
                recordNet(nets, coal, ch, freq_hz, api_.tr_get_bw(tr), api_.tr_get_mod(tr));
            }
            return {is_net, tr_count};
        };

        for (const auto& [id, ce] : entity_cache_) {
            if (nodes_.contains(id) || !ce.has_pos || !isValidCoalition(ce.info.coalition)) continue;
            void* mo = findMovingObjectInBox(id, ce.x, ce.z, ce.y - 2000.0, ce.y + 2000.0, 2000.0);
            if (mo == nullptr) continue;
            std::array<double, kMaxChannelTransivers> sadl_freqs{};
            const auto [sadl_is_net, sadl_tr_count] = probeChannel(mo, ce.info.coalition, TxChannel::Sadl, &sadl_freqs);
            if (!sadl_is_net && !ce.info.is_player && sadl_tr_count > 0) {
                AnchorInfo& anchor = anchors[coalIdx(ce.info.coalition)];
                if (anchor.object_id == 0u) anchor = AnchorInfo{id, sadl_tr_count, sadl_freqs};
            }
            (void)probeChannel(mo, ce.info.coalition, TxChannel::Link16);
        }

        mirrorNetsToChannelTerminals(TxChannel::Sadl);
        mirrorNetsToChannelTerminals(TxChannel::Link16);

        // In MP, advertise missing SADL nets (including 422.75 MHz) onto an alive AI SADL anchor.
        if (is_multiplayer_ && api_.send_dlnk_transceiver != nullptr && api_.send_dlnk_rx_bits != nullptr &&
            mp_sadl_adv_timer_.tryFire(now_sec, kMpSadlAdvIntervalSec)) {
            for (int coal : {kCoalitionBlue, kCoalitionRed}) {
                const AnchorInfo& anchor = anchors[coalIdx(coal)];
                const auto& nets = nets_[coalIdx(coal)][chIdx(TxChannel::Sadl)];
                if (anchor.object_id == 0u || anchor.base_tr_count <= 0 || nets.empty()) continue;
                int next_idx = anchor.base_tr_count;
                const float rx_sens_sq = static_cast<float>(kRxSensitivityVm * kRxSensitivityVm);
                bool sent_any = false;
                for (const auto& spec : nets) {
                    if (!shouldAdvertiseMpSadlFreq(spec.freq_hz, anchor.base_freqs.data(),
                                                   static_cast<std::size_t>(anchor.base_tr_count))) {
                        continue;
                    }
                    if (next_idx >= kMaxChannelTransivers) break;
                    api_.send_dlnk_transceiver(
                        anchor.object_id, true, false,
                        static_cast<unsigned char>(DATALINK_TYPE_SADL),
                        static_cast<unsigned char>(next_idx),
                        rx_sens_sq, static_cast<float>(kTxPowerW),
                        spec.freq_hz, static_cast<float>(spec.bw_hz), spec.modulation, 0);
                    ++next_idx;
                    sent_any = true;
                }
                if (sent_any) {
                    const std::bitset<32> mask((1u << static_cast<unsigned>(next_idx)) - 1u);
                    api_.send_dlnk_rx_bits(anchor.object_id, DATALINK_TYPE_SADL, mask, 0);
                    if (!logged_mp_sadl_adv_) {
                        logged_mp_sadl_adv_ = true;
                        dcsLog(formatStr("Advertised MP SADL extra net(s) via anchor id=%u coal=%d total_tr=%d",
                                         anchor.object_id, coal, next_idx));
                    }
                }
            }
        }
    }

    void destroyTerminal(TerminalHandle& term, bool owner_alive = true) noexcept {
        if (term.comm != nullptr) commDispatchMap().erase(term.comm);
        if (!term.owned) {
            destroyExtraTransivers(term, owner_alive);
            if (owner_alive) {
                term.hook.restore();
            } else {
                term.hook.abandon();
            }
            term.comm = nullptr;
            term.status = nullptr;
            term.transiver = nullptr;
            return;
        }

        term.hook.restore();
        destroyExtraTransivers(term, true);
        if (term.transiver != nullptr && api_.tr_set_tx != nullptr && api_.tr_set_rx != nullptr) {
            api_.tr_set_tx(term.transiver, false);
            api_.tr_set_rx(term.transiver, false);
        }
        if (term.comm != nullptr && api_.dl_dtor != nullptr) api_.dl_dtor(term.comm);
        if (term.status != nullptr) {
            // Invoke scalar deleting dtor slot 0 with flag=0 (no cross-DLL operator delete).
            void* const* vptr = *reinterpret_cast<void* const* const*>(term.status);
            const ModuleBounds wradio_bounds = queryModuleBoundsForAddress(vptr);
            if (vptr != nullptr && wradio_bounds.contains(vptr, sizeof(void*)) &&
                vptr[0] != nullptr && wradio_bounds.contains(vptr[0], 1u) &&
                isExecutableCodePointer(vptr[0])) {
                using ScalarDtorFn = void(__fastcall*)(void*, unsigned int);
                reinterpret_cast<ScalarDtorFn>(vptr[0])(term.status, 0u);
            }
        }
        shutdownAndFreeTransiver(term.transiver, false);
        if (term.comm != nullptr) _aligned_free(term.comm);
        if (term.status != nullptr) _aligned_free(term.status);
        term = TerminalHandle{};
    }

    void teardownNode(BridgeNode& node) noexcept {
        void* const mo = resolveNodeObject(node);
        // Gameplay-dead wrecks remain allocated C++ objects; restore borrowed vtables if readable.
        const bool cpp_object_alive = (mo != nullptr && isReadableMemory(mo, sizeof(void*)));
        destroyTerminal(node.term(TxChannel::Link16), cpp_object_alive);
        destroyTerminal(node.term(TxChannel::Sadl), cpp_object_alive);
        destroyUnitLink(node);
        releaseSlot(node.slot);
    }

    void cacheEntityFromPointer(void* moving_obj, ObjectID id, int coalition,
                                double now_sec, std::optional<TxChannel> channel) {
        osg::Vec3d pt{};
        api_.mo_get_point(moving_obj, &pt);
        if (!isFiniteVec3(pt)) return;
        const double speed_ms = computeSpeedMs(api_.mo_velocity(moving_obj));
        void* const grp = getGroup(static_cast<const MovingObject*>(moving_obj));

        auto& ce = entity_cache_[id];
        if (const auto me = mission_entities_.find(id); me != mission_entities_.end()) {
            ce.info = me->second;
        } else {
            ce.info.is_air = (speed_ms >= kAirborneSpeedThresholdMs);
            ce.info.group_key = (grp != nullptr)
                                    ? static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(grp))
                                    : static_cast<std::uint64_t>(id);
        }
        ce.info.object_id = id;
        ce.info.coalition = coalition;
        ce.x = pt.x;
        ce.y = pt.y;
        ce.z = pt.z;
        ce.last_seen_sec = now_sec;
        ce.has_pos = true;
        if (channel.has_value()) {
            (*channel == TxChannel::Link16 ? ce.seen_l16 : ce.seen_sadl) = true;
        }
    }

    void updateNodeKinematics(BridgeNode& node, void* moving_obj, double now_sec) {
        osg::Vec3d pt{};
        api_.mo_get_point(moving_obj, &pt);
        if (!isFiniteVec3(pt)) return;
        node.last_x = pt.x;
        node.last_y = pt.y;
        node.last_z = pt.z;

        double lat_deg = 0.0;
        double lon_deg = 0.0;
        MapCoordsSpace::MapCoords::LatLon(pt.x, pt.z, lat_deg, lon_deg);
        if (!isValidGeoCoord(lat_deg, lon_deg)) return;
        const osg::Vec3f* vel = api_.mo_velocity(moving_obj);
        const double speed_ms = computeSpeedMs(vel);
        if (node.sanitized_callsign.empty()) {
            node.sanitized_callsign = sanitizeCallsign(edPtrToStd(api_.mo_get_name(moving_obj)));
        }
        bool is_air = (speed_ms >= kAirborneSpeedThresholdMs);
        if (const auto me = mission_entities_.find(node.object_id); me != mission_entities_.end()) {
            is_air = me->second.is_air;
        }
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
        void* moving_obj = findMovingObjectInBox(
            unit.object_id, unit.x, unit.z,
            unit.y - kAttachHalfExtentM, unit.y + kAttachHalfExtentM,
            kAttachHalfExtentM, &confirmed_dead);
        if (moving_obj == nullptr) {
            if (confirmed_dead) entity_cache_.erase(unit.object_id);
            return false;
        }
        const int coalition = api_.mo_coalition(moving_obj);
        if (!isValidCoalition(coalition)) return false;
        if (auto existing = nodes_.find(unit.object_id); existing != nodes_.end()) {
            if (resolveNodeObject(existing->second) == moving_obj &&
                existing->second.coalition == coalition) {
                return true;
            }
            detachNode(unit.object_id);
        }

        const auto slot = allocSlot();
        if (!slot.has_value()) {
            dcsLog("All 31 BACN bridge slots in use; skipping additional unit");
            return false;
        }

        BridgeNode node{};
        node.object_id = unit.object_id;
        node.coalition = coalition;
        node.slot = *slot;
        node.sanitized_callsign = sanitizeCallsign(edPtrToStd(api_.mo_get_name(moving_obj)));
        node.last_x = unit.x;
        node.last_y = unit.y;
        node.last_z = unit.z;
        node.attach_model_time = current_model_time_;
        node.last_borrow_retry_time = current_model_time_;
        if (!initUnitLink(node, moving_obj)) {
            releaseSlot(*slot);
            return false;
        }
        if (api_.mo_get_dl_term_slot < 40) resolveGetDatalinkTerminalSlot();

        const bool ok_l16 = attachChannelTerminal(node.term(TxChannel::Link16), moving_obj, node.object_id, TxChannel::Link16);
        const bool ok_sadl = attachChannelTerminal(node.term(TxChannel::Sadl), moving_obj, node.object_id, TxChannel::Sadl);
        if (!ok_l16 || !ok_sadl) {
            teardownNode(node);
            return false;
        }

        const bool l16_owned = node.term(TxChannel::Link16).owned;
        const bool sadl_owned = node.term(TxChannel::Sadl).owned;
        auto [it, inserted] = nodes_.emplace(node.object_id, std::move(node));
        if (!inserted) {
            teardownNode(node);
            return false;
        }
        updateNodeKinematics(it->second, moving_obj, current_model_time_);
        dcsLog(formatStr("Attached BACN node id=%u coal=%d slot=%zu l16=%s sadl=%s",
                         it->second.object_id, it->second.coalition, it->second.slot,
                         l16_owned ? "owned" : "borrowed", sadl_owned ? "owned" : "borrowed"));
        return true;
    }

    void detachNode(ObjectID object_id) noexcept {
        auto it = nodes_.find(object_id);
        if (it == nodes_.end()) return;
        core_.removeNode(object_id);
        teardownNode(it->second);
        nodes_.erase(it);
    }

    void detachAllNodes() noexcept {
        for (auto& [id, node] : nodes_) {
            (void)id;
            teardownNode(node);
        }
        nodes_.clear();
    }

    void recountActivePlayers() noexcept {
        std::uint32_t count = 0u;
        for (const auto& [id, info] : mission_entities_) {
            (void)id;
            if (info.is_player) ++count;
        }
        active_players_ = count;
    }

    std::size_t syncBacnUnits(const std::vector<TaggedBacnUnit>& units) {
        if (!mission_active_ || !codec_ready_ || !refreshBindings()) return units.size();
        handleModelTimeRewind(wTime::GetModelTime());

        // Prioritize AWACS and airborne nodes when enforcing max_active_bacn_nodes_per_coalition.
        std::vector<const TaggedBacnUnit*> ordered;
        ordered.reserve(units.size());
        for (const auto& u : units) {
            if (isValidCoalition(u.coalition)) ordered.push_back(&u);
        }
        auto nodeScore = [this](const TaggedBacnUnit* u) -> int {
            if (const auto it = mission_entities_.find(u->object_id); it != mission_entities_.end()) {
                return it->second.is_awacs ? 3 : (it->second.is_air ? 2 : 1);
            }
            return (u->y > 500.0) ? 2 : 1;
        };
        std::stable_sort(ordered.begin(), ordered.end(), [&](const TaggedBacnUnit* a, const TaggedBacnUnit* b) {
            return nodeScore(a) > nodeScore(b);
        });

        std::size_t unattached_count = 0u;
        std::unordered_map<ObjectID, bool> desired;
        std::array<int, 2> coal_counts{};
        desired.reserve(ordered.size());
        for (const TaggedBacnUnit* u : ordered) {
            int& coal_count = coal_counts[coalIdx(u->coalition)];
            if (coal_count >= cfg_.max_active_bacn_nodes_per_coalition) continue;
            desired[u->object_id] = true;
            if (attachNode(*u)) {
                ++coal_count;
            } else {
                ++unattached_count;
            }
        }

        std::array<ObjectID, kMaxBridgeSlots> to_remove{};
        std::size_t remove_count = 0u;
        for (const auto& [id, node] : nodes_) {
            (void)node;
            if (!desired.contains(id) && remove_count < to_remove.size()) {
                to_remove[remove_count++] = id;
            }
        }
        for (std::size_t i = 0u; i < remove_count; ++i) detachNode(to_remove[i]);
        return unattached_count;
    }

    void syncMissionEntities(const std::vector<EntityInfo>& entities) {
        mission_entities_.clear();
        mission_entities_.reserve(entities.size());
        for (const auto& info : entities) {
            if (info.object_id != 0u && isValidCoalition(info.coalition)) {
                mission_entities_[info.object_id] = info;
            }
        }
        recountActivePlayers();
    }

    void updateMissionEntities(const std::vector<EntityInfo>& upserts,
                               const std::vector<std::uint32_t>& removes) {
        for (std::uint32_t id : removes) {
            mission_entities_.erase(id);
            entity_cache_.erase(id);
        }
        for (const auto& info : upserts) {
            if (info.object_id != 0u && isValidCoalition(info.coalition)) {
                mission_entities_[info.object_id] = info;
                if (const auto ce = entity_cache_.find(info.object_id); ce != entity_cache_.end()) {
                    ce->second.info = info;
                }
            }
        }
        recountActivePlayers();
    }

    void runOneTimeSpFallbackScan() {
        if (!mission_active_ || !codec_ready_ || fallback_scan_done_ || !refreshBindings()) return;
        if (is_multiplayer_ && !cfg_.allow_unsafe_mp_fallback) {
            dcsLog("Mission hook unavailable in MP; refusing C++ fallback scan (allow_unsafe_mp_fallback=false)");
            fallback_scan_done_ = true;
            return;
        }
        fallback_scan_done_ = true;
        if (!api_.pp_vi_obj_mgr || !*api_.pp_vi_obj_mgr) return;

        const ObjectID human_id = (api_.pp_world_mgr && *api_.pp_world_mgr && api_.id_of_human)
                                      ? api_.id_of_human(*api_.pp_world_mgr)
                                      : 0u;
        const osg::Vec3f min_pt{-500000.0f, -5000.0f, -500000.0f};
        const osg::Vec3f max_pt{500000.0f, 30000.0f, 500000.0f};
        std::vector<void*> candidates(kMaxFallbackCandidates, nullptr);
        const int count = api_.get_box_list(*api_.pp_vi_obj_mgr, min_pt, max_pt,
                                            candidates.data(), kMaxFallbackCandidates, 0xFFFFFFFFu);

        std::vector<TaggedBacnUnit> matched;
        for (int i = 0; i < count && i < kMaxFallbackCandidates; ++i) {
            void* obj = candidates[i];
            if (obj == nullptr || !isMovingObjectRtti(obj) || api_.mo_is_dead(obj)) continue;
            const ObjectID id = readObjectId(obj);
            if (!cfg_.allow_human_relay && human_id != 0u && id == human_id) continue;
            const int coalition = api_.mo_coalition(obj);
            if (!isValidCoalition(coalition) ||
                !matchesBacnTag(edPtrToStd(api_.mo_get_name(obj)), cfg_.tag_token)) {
                continue;
            }
            osg::Vec3d pt{};
            api_.mo_get_point(obj, &pt);
            if (isFiniteVec3(pt)) matched.push_back(TaggedBacnUnit{id, pt.x, pt.y, pt.z, coalition});
        }
        dcsLog(formatStr("One-time SP fallback scan matched %zu BACN unit(s)", matched.size()));
        syncBacnUnits(matched);
    }

    void step() {
        if (!mission_active_ || !codec_ready_) return;
        if (api_.modules[kDllWorld] != nullptr) {
            const double fast_now = wTime::GetModelTime();
            if (std::isfinite(fast_now) && step_timer_.active &&
                fast_now >= current_model_time_ &&
                !step_timer_.elapsed(fast_now, cfg_.step_interval_sec)) {
                return;
            }
        }
        if (!refreshBindings()) return;
        if (is_multiplayer_ && !mail_hook_installed_ && !mail_hook_failed_) {
            installMail0x13C9Hook();
        }

        const double now_sec = wTime::GetModelTime();
        if (!std::isfinite(now_sec)) return;
        handleModelTimeRewind(now_sec);
        if (!step_timer_.tryFire(now_sec, cfg_.step_interval_sec)) return;

        LARGE_INTEGER t0{};
        LARGE_INTEGER t1{};
        const bool timing = (qpc_freq_ > 0 && QueryPerformanceCounter(&t0) != 0);

        std::array<ObjectID, kMaxBridgeSlots> dead_ids{};
        std::size_t dead_count = 0u;
        for (auto& [id, node] : nodes_) {
            void* mo = resolveNodeObject(node);
            if (mo == nullptr || !isReadableMemory(mo, sizeof(void*)) || api_.mo_is_dead(mo)) {
                if (dead_count < dead_ids.size()) dead_ids[dead_count++] = id;
                continue;
            }
            tryUpgradeOwnedTerminals(node, mo, now_sec);
            updateTerminalPositions(node.term(TxChannel::Sadl), mo);
            updateTerminalPositions(node.term(TxChannel::Link16), mo);
            updateNodeKinematics(node, mo, now_sec);
        }
        for (std::size_t i = 0u; i < dead_count; ++i) {
            entity_cache_.erase(dead_ids[i]);
            core_.recordDeadUnitDrop();
            detachNode(dead_ids[i]);
        }

        syncTransceivers(now_sec);

        std::erase_if(entity_cache_, [&](const auto& kv) {
            return (now_sec - kv.second.last_seen_sec) > kRecipientStaleSec;
        });

        core_.step(now_sec);

        std::uint64_t elapsed_us = 0u;
        if (timing && QueryPerformanceCounter(&t1) != 0 && t1.QuadPart >= t0.QuadPart) {
            elapsed_us = static_cast<std::uint64_t>(((t1.QuadPart - t0.QuadPart) * 1000000LL) / qpc_freq_);
        }
        core_.setRuntimeTelemetry(active_players_, elapsed_us);

        if (stats_log_timer_.elapsed(now_sec, kStatsLogIntervalSec)) {
            const BridgeStats& s = core_.stats();
            if (!stats_log_timer_.active || statsChanged(s, last_logged_stats_)) {
                auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
                dcsLog(formatStr(
                    "Stats(nodes=%llu tier=%llu players=%llu step_us=%llu/%llu "
                    "rx_l16=%llu rx_sadl=%llu tx_l16=%llu tx_sadl=%llu "
                    "drop_coal=%llu drop_echo=%llu drop_frnd=%llu drop_j91=%llu "
                    "drop_budg=%llu drop_flow=%llu drop_rng=%llu evict_trk=%llu "
                    "shed=%llu dedup_mail=%llu reclaim_tn=%llu drop_dead=%llu)",
                    u(s.active_nodes), u(s.load_tier), u(s.active_players),
                    u(s.last_step_us), u(s.max_step_us),
                    u(s.rx_l16), u(s.rx_sadl), u(s.tx_l16), u(s.tx_sadl),
                    u(s.dropped_coalition), u(s.dropped_echo), u(s.dropped_friendly_track),
                    u(s.dropped_malformed_j91), u(s.dropped_tx_budget), u(s.dropped_flow_disabled),
                    u(s.dropped_range_gate), u(s.evicted_low_priority_track), u(s.shed_load_tier),
                    u(s.deduped_multi_bacn), u(s.reclaimed_tns), u(s.dropped_dead_unit)));
                last_logged_stats_ = s;
            }
            stats_log_timer_.mark(now_sec);
        }
    }

    std::optional<EntityInfo> lookupSender(std::uint32_t object_id, double lat_deg,
                                           double lon_deg) override {
        if (!api_.ready()) return std::nullopt;
        const bool valid_geo = isValidGeoCoord(lat_deg, lon_deg);
        if (object_id == 0u) {
            last_resolved_sender_id_ = 0u;
            if (!valid_geo) return std::nullopt;
            double x = 0.0;
            double z = 0.0;
            MapCoordsSpace::MapCoords::GetCoords(lat_deg, lon_deg, x, z);
            void* mo = findClosestMovingObjectInBox(x, z, -5000.0, 30000.0, kSenderHalfExtentM);
            if (mo == nullptr) return std::nullopt;
            const ObjectID real_id = readObjectId(mo);
            const int coalition = api_.mo_coalition(mo);
            if (real_id == 0u || !isValidCoalition(coalition)) return std::nullopt;
            last_resolved_sender_id_ = real_id;
            cacheEntityFromPointer(mo, real_id, coalition, current_model_time_, std::nullopt);
            const auto me = mission_entities_.find(real_id);
            return (me != mission_entities_.end()) ? me->second : entity_cache_[real_id].info;
        }

        const auto me = mission_entities_.find(object_id);
        const auto cached = entity_cache_.find(object_id);
        const bool needs_pos_refresh =
            valid_geo && (cached == entity_cache_.end() || !cached->second.has_pos ||
                          (current_model_time_ - cached->second.last_seen_sec) > 5.0);
        if (needs_pos_refresh) {
            double x = 0.0;
            double z = 0.0;
            MapCoordsSpace::MapCoords::GetCoords(lat_deg, lon_deg, x, z);
            bool confirmed_dead = false;
            if (void* mo = findMovingObjectInBox(object_id, x, z, -5000.0, 30000.0,
                                                 kSenderHalfExtentM, &confirmed_dead)) {
                const int coalition = api_.mo_coalition(mo);
                if (isValidCoalition(coalition)) {
                    cacheEntityFromPointer(mo, object_id, coalition, current_model_time_, std::nullopt);
                    return entity_cache_[object_id].info;
                }
            } else if (confirmed_dead) {
                entity_cache_.erase(object_id);
                if (mission_entities_.erase(object_id) > 0u) recountActivePlayers();
                core_.recordDeadUnitDrop();
                return std::nullopt;
            }
        }
        if (me != mission_entities_.end()) return me->second;
        if (cached != entity_cache_.end()) return cached->second.info;
        return std::nullopt;
    }

    std::uint32_t lookupTargetObjectNear(int friendly_coalition, double lat_deg,
                                         double lon_deg, double /*alt_ft*/) override {
        if (!api_.ready() || !isValidCoalition(friendly_coalition) || !isValidGeoCoord(lat_deg, lon_deg)) {
            return 0u;
        }
        double x = 0.0;
        double z = 0.0;
        MapCoordsSpace::MapCoords::GetCoords(lat_deg, lon_deg, x, z);
        void* best = findClosestMovingObjectInBox(x, z, -500.0, 25000.0, 600.0, friendly_coalition);
        return (best != nullptr) ? readObjectId(best) : 0u;
    }

    static bool passesHorizonCheck(double x1, double y1, double z1,
                                   double x2, double y2, double z2) noexcept {
        const double horizon_km = 4.12 * (std::sqrt(std::max(0.0, y1)) + std::sqrt(std::max(0.0, y2)));
        return (std::hypot(x2 - x1, z2 - z1) / 1000.0) <= horizon_km;
    }

    void send(std::uint32_t node_object_id, const TxEnvelope& env) override {
        if (!mission_active_ || !codec_ready_ || env.csv.empty() || !api_.ready()) return;
        auto it = nodes_.find(node_object_id);
        if (it == nodes_.end()) return;

        const BridgeNode& node = it->second;
        const ObjectID sender_id = (env.sender_id != 0u) ? env.sender_id : node_object_id;
        prepareDatalinkMsg(scratch_tx_msg_, sender_id, env.csv);

        TerminalHandle& term = it->second.term(env.channel);
        const bool use_mail =
            (cfg_.mp_mail_fallback == MpMailFallbackMode::ForceOn) ||
            (cfg_.mp_mail_fallback == MpMailFallbackMode::Auto && term.comm == nullptr);

        // Guard both dl_send_msg and synchronous wCommMail::sendDlnkMessage against loopback re-ingest.
        ScopedFlag guard(in_bridge_send_);
        if (!use_mail) {
            if (term.comm != nullptr) {
                recordCapturedFrame(captured_tx_, node_object_id, env.channel, sender_id, env.csv);
                api_.dl_send_msg(term.comm, scratch_tx_msg_);
            }
            return;
        }

        const std::uint64_t tx_hash = hashDedupKey(static_cast<std::uint64_t>(node.coalition),
                                                   env.channel, 0u, env.csv);
        if (cfg_.dedup_mp_mail_across_nodes &&
            mail_tx_dedup_.has(tx_hash, current_model_time_, kMailTxDedupWindowSec)) {
            core_.recordDedupedMultiBacn();
            return;
        }

        scratch_recipients_.clear();
        for (const auto& [target_id, ce] : entity_cache_) {
            if (target_id == node_object_id || target_id == sender_id ||
                ce.info.coalition != node.coalition ||
                (current_model_time_ - ce.last_seen_sec) > kRecipientStaleSec) {
                continue;
            }
            const bool band_match = (env.channel == TxChannel::Link16) ? ce.seen_l16 : ce.seen_sadl;
            if (!band_match) continue;
            if (cfg_.mp_mail_los_check &&
                !passesHorizonCheck(node.last_x, node.last_y, node.last_z, ce.x, ce.y, ce.z)) {
                continue;
            }
            scratch_recipients_.push_back(target_id);
        }

        if (scratch_recipients_.empty() && cfg_.mp_mail_los_check) return;
        const std::uint32_t net_mask = channelMeta(env.channel).mail_net_mask;
        std::memcpy(scratch_tx_msg_._unknown_0x98 + 4u, &net_mask, sizeof(net_mask));
        recordCapturedFrame(captured_tx_, node_object_id, env.channel, sender_id, env.csv);
        mail_tx_dedup_.record(tx_hash, current_model_time_);
        const auto slot = static_cast<unsigned char>(env.channel);
        if (scratch_recipients_.empty()) {
            wCommMail::sendDlnkMessage(node_object_id, slot, scratch_tx_msg_, 0);
            return;
        }
        for (ObjectID recipient_id : scratch_recipients_) {
            wCommMail::sendDlnkMessage(recipient_id, slot, scratch_tx_msg_, 0);
        }
    }

    static void dispatchConstThunk(void* self, const datalink_msg& msg,
                                   void* DispatchEntry::*orig_member,
                                   bool default_sender_to_node, bool skip_owning,
                                   const char* err_msg) {
        DispatchEntry entry{};
        bool found = false;
        try {
            if (lookupDispatch(self, entry)) {
                found = true;
                static_cast<Impl*>(entry.runtime)->ingestCommFrame(
                    self, entry.channel, msg, default_sender_to_node, skip_owning);
            }
        } catch (...) {
            dcsLog(err_msg);
        }
        void* const orig = found ? entry.*orig_member : nullptr;
        if (orig != nullptr && (skip_owning || !entry.owning)) {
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
                // Inspect msg BEFORE orig_send_rvalue may move msg.message.
                static_cast<Impl*>(entry.runtime)->ingestCommFrame(self, entry.channel, msg, true, true);
            }
        } catch (...) {
            dcsLog("Exception caught in onSendRvalueThunk");
        }
        if (found && entry.orig_send_rvalue_fn != nullptr) {
            reinterpret_cast<void(__fastcall*)(void*, datalink_msg&&)>(entry.orig_send_rvalue_fn)(
                self, std::move(msg));
        }
    }

    static void __fastcall onMail0x13C9Thunk(ObjectID recipient_id, unsigned char dl_type,
                                             const datalink_msg& msg) {
        Impl* const runtime = static_cast<Impl*>(g_mail_hook_runtime);
        const Mail0x13C9CallbackFn orig_fn = (runtime != nullptr) ? runtime->orig_mail_0x13c9_fn_ : nullptr;
        if (orig_fn != nullptr) orig_fn(recipient_id, dl_type, msg);
        if (runtime == nullptr || isProcessTerminating()) return;
        if (runtime->sim_thread_id_ != 0u && GetCurrentThreadId() != runtime->sim_thread_id_) return;
        try {
            runtime->deliverFromMail0x13C9(recipient_id, dl_type, msg);
        } catch (...) {
            dcsLog("Exception caught in onMail0x13C9Thunk");
        }
    }

    void dispatchInboundMessage(ObjectID node_id, TxChannel channel,
                                ObjectID sender_id, std::string_view csv) {
        last_resolved_sender_id_ = sender_id;
        recordCapturedFrame(captured_rx_, node_id, channel, sender_id, csv);
        if (channel == TxChannel::Link16) {
            core_.onLink16Message(node_id, sender_id, csv, current_model_time_);
        } else {
            core_.onSadlMessage(node_id, sender_id, csv, current_model_time_);
        }
        const ObjectID effective_id = (sender_id != 0u) ? sender_id : last_resolved_sender_id_;
        if (effective_id == 0u) return;
        auto ce = entity_cache_.find(effective_id);
        if (ce == entity_cache_.end()) {
            if (const auto me = mission_entities_.find(effective_id); me != mission_entities_.end()) {
                CachedEntity entry{};
                entry.info = me->second;
                entry.last_seen_sec = current_model_time_;
                ce = entity_cache_.emplace(effective_id, entry).first;
            }
        }
        if (ce != entity_cache_.end()) {
            ce->second.last_seen_sec = current_model_time_;
            (channel == TxChannel::Link16 ? ce->second.seen_l16 : ce->second.seen_sadl) = true;
        }
    }

    int resolveKnownCoalition(ObjectID id) const noexcept {
        if (id == 0u) return 0;
        if (const auto me = mission_entities_.find(id); me != mission_entities_.end()) {
            return me->second.coalition;
        }
        if (const auto ce = entity_cache_.find(id); ce != entity_cache_.end()) {
            return ce->second.info.coalition;
        }
        return 0;
    }

    void deliverFromMail0x13C9(ObjectID recipient_id, unsigned char dl_type,
                               const datalink_msg& msg) {
        if (in_bridge_send_ || !mission_active_ || !codec_ready_ || nodes_.empty() ||
            !msg.is_text_info || msg.message.c_str() == nullptr || msg.message.size() == 0u) {
            return;
        }
        TxChannel channel = TxChannel::Sadl;
        if (dl_type == static_cast<unsigned char>(DATALINK_TYPE_SADL)) {
            channel = TxChannel::Sadl;
        } else if (dl_type == static_cast<unsigned char>(DATALINK_TYPE_LINK16)) {
            channel = TxChannel::Link16;
        } else {
            return;
        }
        if (msg.senderID != 0u && nodes_.contains(msg.senderID)) return;
        handleModelTimeRewind(wTime::GetModelTime());

        int known_coal = resolveKnownCoalition(msg.senderID);
        bool has_pos = false;
        double sx = 0.0;
        double sy = 0.0;
        double sz = 0.0;
        if (msg.senderID != 0u) {
            auto ce = entity_cache_.find(msg.senderID);
            if (ce != entity_cache_.end()) {
                if (ce->second.has_pos && (current_model_time_ - ce->second.last_seen_sec) > 5.0) {
                    if (void* mo = findMovingObjectInBox(msg.senderID, ce->second.x, ce->second.z,
                                                         -5000.0, 30000.0, 5000.0)) {
                        const int coal = api_.mo_coalition(mo);
                        if (isValidCoalition(coal)) {
                            cacheEntityFromPointer(mo, msg.senderID, coal, current_model_time_, std::nullopt);
                            ce = entity_cache_.find(msg.senderID);
                        }
                    }
                }
                if (ce != entity_cache_.end() && ce->second.has_pos) {
                    has_pos = true;
                    sx = ce->second.x;
                    sy = ce->second.y;
                    sz = ce->second.z;
                }
            }
        }
        if (known_coal == 0) known_coal = resolveKnownCoalition(recipient_id);

        const std::string_view csv(msg.message.c_str(), msg.message.size());
        struct PendingTarget {
            ObjectID node_id = 0u;
            std::uint64_t dedup_key = 0u;
        };
        std::array<PendingTarget, kMaxBridgeSlots> targets{};
        std::size_t target_count = 0u;
        for (const auto& [node_id, node] : nodes_) {
            if ((known_coal != 0 && node.coalition != known_coal) ||
                (has_pos && !passesHorizonCheck(sx, sy, sz, node.last_x, node.last_y, node.last_z))) {
                continue;
            }
            const std::uint64_t key = hashDedupKey(node_id, channel, msg.senderID, csv);
            if (rx_dedup_.has(key, current_model_time_, kRxDedupWindowSec)) continue;
            if (target_count < targets.size()) targets[target_count++] = {node_id, key};
        }
        for (std::size_t i = 0u; i < target_count; ++i) {
            rx_dedup_.record(targets[i].dedup_key, current_model_time_);
            dispatchInboundMessage(targets[i].node_id, channel, msg.senderID, csv);
        }
    }

    void ingestCommFrame(const void* comm, TxChannel channel, const datalink_msg& msg,
                         bool default_sender_to_node, bool skip_owning) {
        if (in_bridge_send_ || !mission_active_ || !codec_ready_ ||
            !msg.is_text_info || msg.message.c_str() == nullptr || msg.message.size() == 0u) {
            return;
        }
        auto& dispatch = commDispatchMap();
        const auto it = dispatch.find(comm);
        if (it == dispatch.end() || (skip_owning && it->second.owning)) return;
        handleModelTimeRewind(wTime::GetModelTime());

        const ObjectID node_id = it->second.node_id;
        const ObjectID sender_id =
            (default_sender_to_node && msg.senderID == 0u) ? node_id : msg.senderID;
        const std::string_view csv(msg.message.c_str(), msg.message.size());
        const std::uint64_t key = hashDedupKey(node_id, channel, sender_id, csv);
        if (rx_dedup_.has(key, current_model_time_, kRxDedupWindowSec)) return;
        rx_dedup_.record(key, current_model_time_);
        dispatchInboundMessage(node_id, channel, sender_id, csv);
    }

    BridgeConfig cfg_{};
    DcsCodecAdapter codec_{};
    BridgeCore core_;
    EngineBindings api_{};
    bool mission_active_ = false;
    bool is_multiplayer_ = false;
    bool codec_ready_ = false;
    bool fallback_scan_done_ = false;
    bool has_model_time_ = false;
    double current_model_time_ = 0.0;
    PeriodicTimer step_timer_{};
    PeriodicTimer stats_log_timer_{};
    PeriodicTimer net_sync_timer_{};
    PeriodicTimer mp_sadl_adv_timer_{};
    bool logged_mp_sadl_adv_ = false;
    BridgeStats last_logged_stats_{};
    std::array<std::array<std::vector<TransceiverSpec>, 2>, 2> nets_{};
    bool mail_hook_installed_ = false;
    bool mail_hook_failed_ = false;
    void* mail_0x13c9_handler_ = nullptr;
    Mail0x13C9CallbackFn orig_mail_0x13c9_fn_ = nullptr;
    unsigned long sim_thread_id_ = 0u;
    bool in_bridge_send_ = false;
    std::uint32_t active_players_ = 0u;
    std::int64_t qpc_freq_ = 0;
    std::uint32_t slot_used_mask_ = 0u;
    ObjectID last_resolved_sender_id_ = 0u;
    std::unordered_map<ObjectID, BridgeNode> nodes_;
    std::unordered_map<ObjectID, EntityInfo> mission_entities_;
    std::unordered_map<ObjectID, CachedEntity> entity_cache_;
    std::vector<ObjectID> scratch_recipients_;
    std::deque<CapturedFrame> captured_rx_;
    std::deque<CapturedFrame> captured_tx_;
    TimedHashDedup<kMaxRxDedupEntries> rx_dedup_;
    TimedHashDedup<kMaxMailTxDedupEntries> mail_tx_dedup_;
    datalink_msg scratch_tx_msg_{};
    datalink_msg scratch_rx_msg_{};
};

DcsBridgeRuntime::DcsBridgeRuntime() : impl_(std::make_unique<Impl>()) {}
DcsBridgeRuntime::~DcsBridgeRuntime() = default;
void DcsBridgeRuntime::onMissionStart(bool is_multiplayer) { impl_->onMissionStart(is_multiplayer); }
void DcsBridgeRuntime::onMissionStop() { impl_->onMissionStop(); }
std::size_t DcsBridgeRuntime::syncBacnUnits(const std::vector<TaggedBacnUnit>& units) {
    return impl_->syncBacnUnits(units);
}
void DcsBridgeRuntime::syncMissionEntities(const std::vector<EntityInfo>& entities) {
    impl_->syncMissionEntities(entities);
}
void DcsBridgeRuntime::updateMissionEntities(const std::vector<EntityInfo>& upserts,
                                             const std::vector<std::uint32_t>& removes) {
    impl_->updateMissionEntities(upserts, removes);
}
void DcsBridgeRuntime::runOneTimeSpFallbackScan() { impl_->runOneTimeSpFallbackScan(); }
void DcsBridgeRuntime::step() { impl_->step(); }
void DcsBridgeRuntime::configure(const BridgeConfig& cfg) { impl_->configure(cfg); }
const BridgeConfig& DcsBridgeRuntime::config() const noexcept { return impl_->cfg_; }
const BridgeStats& DcsBridgeRuntime::stats() const noexcept { return impl_->core_.stats(); }
bool DcsBridgeRuntime::debugInject(ObjectID node_object_id, TxChannel channel,
                                   ObjectID sender_object_id, std::string_view raw_csv,
                                   bool is_tx, std::string& out_error) {
    return impl_->debugInject(node_object_id, channel, sender_object_id, raw_csv, is_tx, out_error);
}
std::vector<CapturedFrame> DcsBridgeRuntime::debugDrainCaptured(bool is_tx) {
    return impl_->debugDrainQueue(is_tx ? impl_->captured_tx_ : impl_->captured_rx_);
}
std::vector<DebugNodeInfo> DcsBridgeRuntime::debugGetNodes() const {
    return impl_->debugGetNodes();
}
std::optional<EntityInfo> DcsBridgeRuntime::lookupSender(std::uint32_t object_id, double lat_deg,
                                                         double lon_deg) {
    return impl_->lookupSender(object_id, lat_deg, lon_deg);
}
std::uint32_t DcsBridgeRuntime::lookupTargetObjectNear(int friendly_coalition, double lat_deg,
                                                       double lon_deg, double alt_ft) {
    return impl_->lookupTargetObjectNear(friendly_coalition, lat_deg, lon_deg, alt_ft);
}
void DcsBridgeRuntime::send(std::uint32_t node_object_id, const TxEnvelope& env) {
    impl_->send(node_object_id, env);
}

}  // namespace dcs_bridge
