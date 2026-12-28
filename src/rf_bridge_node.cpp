#include "rf_bridge_node.hpp"

#include "rtti_checker.hpp"

#include <malloc.h>

#include <algorithm>
#include <bitset>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <sstream>
#include <string>
#include <string_view>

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

constexpr std::size_t kMaxBridgeSlots = 31u;  // Slots 0..30 -> 7741..7777 / 77701..77737.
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

bool statsChanged(const BridgeStats& a, const BridgeStats& b) noexcept {
    return a.active_nodes != b.active_nodes ||
           a.rx_l16 != b.rx_l16 ||
           a.rx_sadl != b.rx_sadl ||
           a.tx_l16 != b.tx_l16 ||
           a.tx_sadl != b.tx_sadl ||
           a.dropped_coalition != b.dropped_coalition ||
           a.dropped_neutral != b.dropped_neutral ||
           a.dropped_echo != b.dropped_echo ||
           a.dropped_malformed_j91 != b.dropped_malformed_j91 ||
           a.dropped_friendly_track != b.dropped_friendly_track ||
           a.dropped_group_cap != b.dropped_group_cap ||
           a.dropped_air_track_cap != b.dropped_air_track_cap ||
           a.dropped_tx_budget != b.dropped_tx_budget ||
           a.dropped_dead_unit != b.dropped_dead_unit;
}
constexpr double kRadToDeg = 57.295779513082320876;
constexpr double kMsToKnots = 1.9438444924406047;
constexpr double kMetersToFeet = 3.280839895013123;
constexpr double kAirborneSpeedThresholdMs = 20.0;  // Safe kinematic heuristic (unverified wsType).
constexpr double kRecipientStaleSec = 60.0;

constexpr int kMaxBoxCandidates = 64;
constexpr int kMaxFallbackCandidates = 4096;
constexpr std::size_t kObjectIdOffset = 0x1Cu;
constexpr std::size_t kLinkHostOffset = 0x100u;

struct DispatchEntry {
    DcsBridgeRuntime* runtime = nullptr;
    ObjectID node_id = 0;
    TxChannel channel = TxChannel::Sadl;
    void* orig_fn = nullptr;
    bool owning = false;
};

// Accessed strictly on DCS's main simulation thread (no background threads).
std::unordered_map<const void*, DispatchEntry> g_comm_dispatch;
DcsBridgeRuntime* g_mail_hook_runtime = nullptr;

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

std::string edToStd(const ed::string* s) {
    if (s == nullptr || s->c_str() == nullptr || s->size() == 0u) {
        return {};
    }
    return std::string(s->c_str(), s->size());
}

ObjectID readObjectId(const void* moving_obj) noexcept {
    const auto* bytes = static_cast<const std::byte*>(moving_obj);
    ObjectID id = 0u;
    std::memcpy(&id, bytes + kObjectIdOffset, sizeof(id));
    return id;
}

double computeSpeedMs(const osg::Vec3f* vel) noexcept {
    if (vel == nullptr) {
        return 0.0;
    }
    return std::sqrt(static_cast<double>(vel->x) * vel->x +
                     static_cast<double>(vel->y) * vel->y +
                     static_cast<double>(vel->z) * vel->z);
}

double computeCourseDeg(const osg::Vec3f* vel) noexcept {
    if (vel == nullptr) {
        return 0.0;
    }
    // DCS world coordinates: X = North, Y = Up, Z = East.
    double deg = std::atan2(static_cast<double>(vel->z), static_cast<double>(vel->x)) * kRadToDeg;
    if (deg < 0.0) {
        deg += 360.0;
    }
    return deg;
}

bool isValidCoalition(int coalition) noexcept {
    return coalition == kCoalitionRed || coalition == kCoalitionBlue;
}

}  // namespace

bool DcsBridgeRuntime::EngineBindings::ready() const noexcept {
    return h_wradio != nullptr &&
           h_edcore != nullptr &&
           h_worldgen != nullptr &&
           h_edobjects != nullptr &&
           h_world != nullptr &&
           pp_vi_obj_mgr != nullptr &&
           pp_world_mgr != nullptr &&
           link_ctor != nullptr &&
           link_dtor != nullptr &&
           link_set != nullptr &&
           get_box_list != nullptr &&
           mo_coalition != nullptr &&
           mo_get_point != nullptr &&
           mo_is_dead != nullptr &&
           mo_velocity != nullptr &&
           mo_get_name != nullptr &&
           tr_ctor != nullptr &&
           tr_dtor != nullptr &&
           tr_set_pos != nullptr &&
           tr_set_devices != nullptr &&
           tr_set_exact_freq != nullptr &&
           tr_set_bw != nullptr &&
           tr_set_mod != nullptr &&
           tr_set_freq_sel != nullptr &&
           tr_set_rx != nullptr &&
           tr_set_tx != nullptr &&
           tr_update != nullptr &&
           status_ctor != nullptr &&
           dl_ctor != nullptr &&
           dl_dtor != nullptr &&
           dl_send_msg != nullptr &&
           dl_get_comm != nullptr &&
           dl_set_rx_bits != nullptr &&
           comm_set_default_bits != nullptr &&
           dl_recv_target != nullptr;
}

DcsBridgeRuntime::DcsBridgeRuntime()
    : core_(cfg_, codec_, *this, *this) {
    resetDatalinkMsg(scratch_tx_msg_);
    resetDatalinkMsg(scratch_rx_msg_);
    core_.setDiagnosticLogger([](std::string_view line) { dcsLog(line); });
}

DcsBridgeRuntime::~DcsBridgeRuntime() {
    onMissionStop();
}

void DcsBridgeRuntime::resetDatalinkMsg(datalink_msg& msg) noexcept {
    std::memset(&msg, 0, sizeof(msg));
    msg.message.storage.sso_buf[0] = '\0';
    msg.message.length = 0u;
    msg.message.capacity = 15u;
}

void DcsBridgeRuntime::prepareDatalinkMsg(datalink_msg& msg, ObjectID sender_id,
                                          std::string_view csv) noexcept {
    msg.senderID = sender_id;
    std::memset(msg._unknown_0x04, 0, sizeof(msg._unknown_0x04));
    msg.is_text_info = true;  // +0x75 MUST be true for text datalinks.
    std::memset(msg._pad_0x76, 0, sizeof(msg._pad_0x76));
    std::memset(msg._unknown_0x98, 0, sizeof(msg._unknown_0x98));

    std::string z(csv);
    msg.message.assign_via_edcore(z.c_str());
}

void DcsBridgeRuntime::recordCapturedFrame(std::deque<CapturedFrame>& q, ObjectID node_id,
                                           TxChannel ch, ObjectID sender_id,
                                           std::string_view csv) {
    if (!cfg_.enable_test_hooks) {
        return;
    }
    while (q.size() >= kMaxCapturedFrames) {
        q.pop_front();
    }
    CapturedFrame frame{};
    frame.node_id = node_id;
    frame.channel = ch;
    frame.sender_id = sender_id;
    frame.csv.assign(csv.data(), csv.size());
    frame.model_time = current_model_time_;
    q.push_back(std::move(frame));
}

void DcsBridgeRuntime::clearCapturedFrames() noexcept {
    captured_rx_.clear();
    captured_rx_.shrink_to_fit();
    captured_tx_.clear();
    captured_tx_.shrink_to_fit();
}

bool DcsBridgeRuntime::refreshBindings() noexcept {
    const HMODULE h_wradio = GetModuleHandleW(L"wRadio.dll");
    const HMODULE h_edcore = GetModuleHandleW(L"edCore.dll");
    const HMODULE h_worldgen = GetModuleHandleW(L"WorldGeneral.dll");
    const HMODULE h_edobjects = GetModuleHandleW(L"edObjects.dll");
    const HMODULE h_world = GetModuleHandleW(L"World.dll");

    const bool edcore_changed = (h_edcore != api_.h_edcore);
    if (edcore_changed) {
        resetDatalinkMsg(scratch_tx_msg_);
        resetDatalinkMsg(scratch_rx_msg_);
    }

    const bool any_changed =
        h_wradio != api_.h_wradio ||
        h_edcore != api_.h_edcore ||
        h_worldgen != api_.h_worldgen ||
        h_edobjects != api_.h_edobjects ||
        h_world != api_.h_world;

    if (!any_changed && api_.ready()) {
        return true;
    }

    api_ = EngineBindings{};
    api_.h_wradio = h_wradio;
    api_.h_edcore = h_edcore;
    api_.h_worldgen = h_worldgen;
    api_.h_edobjects = h_edobjects;
    api_.h_world = h_world;

    // DATA exports return T**; always dereference and null-check both levels at call sites.
    (void)dcs::resolveSymbol(L"edObjects.dll", "?instance@viObjectManager@@2PEAV1@EA",
                             api_.pp_vi_obj_mgr);
    (void)dcs::resolveSymbol(L"WorldGeneral.dll", "?globalWorldManager@@3PEAVWorldManager@@EA",
                             api_.pp_world_mgr);
    (void)dcs::resolveSymbol(L"edCore.dll", "?globalMail@@3PEAVServer@Mail@@EA",
                             api_.pp_global_mail);
    (void)dcs::resolveSymbol(L"edCore.dll", "?lock@mutex@ed@@QEAAXXZ", api_.ed_mutex_lock);
    (void)dcs::resolveSymbol(L"edCore.dll", "?unlock@mutex@ed@@QEAAXXZ", api_.ed_mutex_unlock);

    (void)dcs::resolveSymbol(L"edCore.dll", "??0LinkBase@@QEAA@XZ", api_.link_ctor);
    (void)dcs::resolveSymbol(L"edCore.dll", "??1LinkBase@@QEAA@XZ", api_.link_dtor);
    (void)dcs::resolveSymbol(L"edCore.dll", "?Set@LinkBase@@IEAAXPEAVLinkHost@@@Z", api_.link_set);

    (void)dcs::resolveSymbol(L"edObjects.dll",
                             "?GetBoxList@viObjectManager@@QEAAHAEBVVec3f@osg@@0PEAPEAVviObject@@HI@Z",
                             api_.get_box_list);
    (void)dcs::resolveSymbol(L"WorldGeneral.dll", "?ID_OF_Human@WorldManager@@QEAAIXZ",
                             api_.id_of_human);
    (void)dcs::resolveSymbol(L"WorldGeneral.dll",
                             "?Coalition@MovingObject@@QEBA?BW4wcCoalitionName@@XZ",
                             api_.mo_coalition);
    (void)dcs::resolveSymbol(L"WorldGeneral.dll",
                             "?GetPoint@MovingObject@@UEAA?AVVec3d@osg@@XZ",
                             api_.mo_get_point);
    (void)dcs::resolveSymbol(L"WorldGeneral.dll", "?IsDead@MovingObject@@UEBA_NXZ",
                             api_.mo_is_dead);
    (void)dcs::resolveSymbol(L"WorldGeneral.dll",
                             "?VectorVelocity@MovingObject@@UEBAAEBVVec3f@osg@@XZ",
                             api_.mo_velocity);
    (void)dcs::resolveSymbol(L"WorldGeneral.dll",
                             "?getName@MovingObject@@QEBAAEBV?$basic_string@D@ed@@XZ",
                             api_.mo_get_name);

    (void)dcs::resolveSymbol(L"wRadio.dll", "??0wTransiverOwner@@QEAA@_N@Z", api_.tr_ctor);
    (void)dcs::resolveSymbol(L"wRadio.dll", "??1wTransiverOwner@@UEAA@XZ", api_.tr_dtor);
    (void)dcs::resolveSymbol(L"wRadio.dll", "?setPosition@wTransiver@@UEAAXPEAVviObject@@@Z",
                             api_.tr_set_pos);
    (void)dcs::resolveSymbol(L"wRadio.dll", "?setDevices@wTransiver@@UEAAXNN@Z",
                             api_.tr_set_devices);
    (void)dcs::resolveSymbol(L"wRadio.dll", "?setExactFrequency@wTransiver@@UEAAXN@Z",
                             api_.tr_set_exact_freq);
    (void)dcs::resolveSymbol(L"wRadio.dll", "?setBandWidth@wTransiver@@UEAAXN@Z",
                             api_.tr_set_bw);
    (void)dcs::resolveSymbol(L"wRadio.dll", "?setModulation@wTransiver@@UEAAXW4wModulation@@@Z",
                             api_.tr_set_mod);
    (void)dcs::resolveSymbol(L"wRadio.dll", "?setUseFrequencySelectivity@wTransiver@@UEAAX_N0@Z",
                             api_.tr_set_freq_sel);
    (void)dcs::resolveSymbol(L"wRadio.dll", "?setReceiverOnOff@wTransiver@@UEAAX_N@Z",
                             api_.tr_set_rx);
    (void)dcs::resolveSymbol(L"wRadio.dll", "?setTransmitterOnOff@wTransiver@@UEAAX_N@Z",
                             api_.tr_set_tx);
    (void)dcs::resolveSymbol(L"wRadio.dll", "?update@wTransiver@@UEAAXXZ", api_.tr_update);

    (void)dcs::resolveSymbol(
        L"wRadio.dll",
        "??0DlinkNetSendTransiverStatusCmn@@QEAA@W4DatalinkTypes@@V?$cPointerTemplate@VMovingObject@@@@@Z",
        api_.status_ctor);
    (void)dcs::resolveSymbol(
        L"wRadio.dll",
        "??0wDatalinkCommunicator@@QEAA@V?$cPointerTemplate@VMovingObject@@@@IIPEAVIwTransiver@@W4DatalinkTypes@@PEAVNetSendTransiverStatus@0@@Z",
        api_.dl_ctor);
    (void)dcs::resolveSymbol(L"wRadio.dll", "??1wDatalinkCommunicator@@UEAA@XZ", api_.dl_dtor);
    (void)dcs::resolveSymbol(L"wRadio.dll",
                             "?send_msg@wDatalinkCommunicator@@UEAAXAEBUdatalink_msg@@@Z",
                             api_.dl_send_msg);
    (void)dcs::resolveSymbol(L"wRadio.dll",
                             "?getCommunicator@wDatalinkCommunicator@@UEAAAEAVwCommunicator@@XZ",
                             api_.dl_get_comm);
    (void)dcs::resolveSymbol(L"wRadio.dll",
                             "?setEnabledReceiverBits@wDatalinkCommunicator@@UEAAXAEBV?$bitset@$0CA@@std@@@Z",
                             api_.dl_set_rx_bits);
    (void)dcs::resolveSymbol(L"wRadio.dll",
                             "?setDefaultTransceiversBits@wCommunicator@@UEAAXAEBV?$bitset@$0CA@@std@@@Z",
                             api_.comm_set_default_bits);
    (void)dcs::resolveSymbol(L"wRadio.dll",
                             "?getDL_type@wDatalinkCommunicatorCmn@@QEBA?AW4DatalinkTypes@@XZ",
                             api_.dl_get_type);
    (void)dcs::resolveSymbol(L"wRadio.dll",
                             "?receive_msg@wDatalinkCommunicator@@UEAAXAEBUdatalink_msg@@@Z",
                             api_.dl_recv_target);

    resolveGetDatalinkTerminalSlot();
    return api_.ready();
}

void DcsBridgeRuntime::onMissionStart(bool is_multiplayer) {
    onMissionStop();
    if (!cfg_.enable_test_hooks) {
        clearCapturedFrames();
    }
    is_multiplayer_ = is_multiplayer;
    mission_active_ = true;
    fallback_scan_done_ = false;
    has_last_step_time_ = false;
    last_step_time_ = 0.0;
    has_model_time_ = false;
    current_model_time_ = 0.0;
    has_last_stats_log_ = false;
    last_stats_log_time_ = 0.0;
    last_logged_stats_ = BridgeStats{};
    codec_ready_ = false;

    if (!refreshBindings()) {
        dcsLog("onMissionStart: required DCS engine symbols unavailable; bridging disabled");
        return;
    }

    codec_.refreshModuleHandles();
    std::string report;
    codec_ready_ = codec_.runCodecSelfTest(report);
    if (!codec_ready_) {
        return;
    }
    core_.reset();
    if (is_multiplayer_) {
        installMail0x13C9Hook();
    }
    dcsLog(is_multiplayer_ ? "Started in MP mode" : "Started in SP mode");
}

void DcsBridgeRuntime::onMissionStop() {
    restoreMail0x13C9Hook();
    detachAllNodes();
    mission_entities_.clear();
    entity_cache_.clear();
    clearCapturedFrames();
    recent_rx_dedup_.clear();
    core_.reset();
    mission_active_ = false;
    fallback_scan_done_ = false;
    has_last_step_time_ = false;
    last_step_time_ = 0.0;
    has_model_time_ = false;
    current_model_time_ = 0.0;
    has_last_stats_log_ = false;
    last_stats_log_time_ = 0.0;
    last_logged_stats_ = BridgeStats{};
    slot_used_mask_ = 0u;
}

void DcsBridgeRuntime::handleModelTimeRewind(double now_sec) noexcept {
    if (!std::isfinite(now_sec)) {
        return;
    }
    if (has_model_time_ && now_sec < current_model_time_) {
        entity_cache_.clear();
        recent_rx_dedup_.clear();
        has_last_step_time_ = false;
        last_step_time_ = now_sec;
        has_last_stats_log_ = false;
        last_stats_log_time_ = now_sec;
    }
    has_model_time_ = true;
    current_model_time_ = now_sec;
}

void DcsBridgeRuntime::configure(const BridgeConfig& cfg) {
    cfg_ = cfg;
    normalizeConfig(cfg_);
    if (!cfg_.enable_test_hooks) {
        clearCapturedFrames();
    }
    core_.configure(cfg_);
}

bool DcsBridgeRuntime::debugInjectRx(ObjectID node_object_id, TxChannel channel,
                                     ObjectID sender_object_id, std::string_view raw_csv,
                                     std::string& out_error) {
    out_error.clear();
    if (!cfg_.enable_test_hooks) {
        out_error = "test hooks disabled";
        return false;
    }
    if (!mission_active_) {
        out_error = "mission not active";
        return false;
    }
    if (!codec_ready_) {
        out_error = "codec not ready";
        return false;
    }
    if (raw_csv.empty()) {
        out_error = "empty csv";
        return false;
    }
    auto it = nodes_.find(node_object_id);
    if (it == nodes_.end()) {
        out_error = "unknown bacn node";
        return false;
    }
    void* const comm = (channel == TxChannel::Link16)
                           ? it->second.l16.comm
                           : it->second.sadl.comm;
    if (comm == nullptr) {
        out_error = "terminal comm unavailable";
        return false;
    }
    if (g_comm_dispatch.find(comm) == g_comm_dispatch.end()) {
        out_error = "terminal dispatch missing";
        return false;
    }
    if (!refreshBindings()) {
        out_error = "engine bindings unavailable";
        return false;
    }
    prepareDatalinkMsg(scratch_rx_msg_, sender_object_id, raw_csv);
    handleReceive(comm, channel, scratch_rx_msg_);
    return true;
}

std::vector<CapturedFrame> DcsBridgeRuntime::debugDrainCapturedRx() {
    if (!cfg_.enable_test_hooks) {
        return {};
    }
    std::vector<CapturedFrame> out;
    out.reserve(captured_rx_.size());
    while (!captured_rx_.empty()) {
        out.push_back(std::move(captured_rx_.front()));
        captured_rx_.pop_front();
    }
    return out;
}

std::vector<CapturedFrame> DcsBridgeRuntime::debugDrainCapturedTx() {
    if (!cfg_.enable_test_hooks) {
        return {};
    }
    std::vector<CapturedFrame> out;
    out.reserve(captured_tx_.size());
    while (!captured_tx_.empty()) {
        out.push_back(std::move(captured_tx_.front()));
        captured_tx_.pop_front();
    }
    return out;
}

std::vector<DebugNodeInfo> DcsBridgeRuntime::debugGetNodes() const {
    if (!cfg_.enable_test_hooks) {
        return {};
    }
    std::vector<DebugNodeInfo> out;
    out.reserve(nodes_.size());
    for (const auto& [id, node] : nodes_) {
        (void)id;
        out.push_back(DebugNodeInfo{
            node.object_id,
            node.coalition,
            node.slot,
            node.l16.owned,
            node.sadl.owned,
        });
    }
    return out;
}

void* DcsBridgeRuntime::findMovingObjectInBox(ObjectID id, double x, double z,
                                              double y_min, double y_max,
                                              double xz_half_extent_m,
                                              bool* out_confirmed_dead) const noexcept {
    if (out_confirmed_dead != nullptr) {
        *out_confirmed_dead = false;
    }
    if (!api_.ready() || !api_.pp_vi_obj_mgr || !*api_.pp_vi_obj_mgr) {
        return nullptr;
    }

    const float hx = static_cast<float>(xz_half_extent_m);
    const osg::Vec3f min_pt{static_cast<float>(x) - hx,
                            static_cast<float>(y_min),
                            static_cast<float>(z) - hx};
    const osg::Vec3f max_pt{static_cast<float>(x) + hx,
                            static_cast<float>(y_max),
                            static_cast<float>(z) + hx};

    void* candidates[kMaxBoxCandidates]{};
    const int count = api_.get_box_list(*api_.pp_vi_obj_mgr, min_pt, max_pt,
                                        candidates, kMaxBoxCandidates, 0xFFFFFFFFu);
    for (int i = 0; i < count && i < kMaxBoxCandidates; ++i) {
        void* obj = candidates[i];
        if (obj == nullptr || !isMovingObjectRtti(obj)) {
            continue;
        }
        if (readObjectId(obj) != id) {
            continue;
        }
        if (api_.mo_is_dead(obj)) {
            if (out_confirmed_dead != nullptr) {
                *out_confirmed_dead = true;
            }
            return nullptr;
        }
        return obj;
    }
    return nullptr;
}

void* DcsBridgeRuntime::findClosestMovingObjectInBox(double x, double z,
                                                     double y_min, double y_max,
                                                     double xz_half_extent_m) const noexcept {
    if (!api_.ready() || !api_.pp_vi_obj_mgr || !*api_.pp_vi_obj_mgr) {
        return nullptr;
    }

    const float hx = static_cast<float>(xz_half_extent_m);
    const osg::Vec3f min_pt{static_cast<float>(x) - hx,
                            static_cast<float>(y_min),
                            static_cast<float>(z) - hx};
    const osg::Vec3f max_pt{static_cast<float>(x) + hx,
                            static_cast<float>(y_max),
                            static_cast<float>(z) + hx};

    void* candidates[kMaxBoxCandidates]{};
    const int count = api_.get_box_list(*api_.pp_vi_obj_mgr, min_pt, max_pt,
                                        candidates, kMaxBoxCandidates, 0xFFFFFFFFu);
    void* best_obj = nullptr;
    double best_dist_sq = xz_half_extent_m * xz_half_extent_m;
    for (int i = 0; i < count && i < kMaxBoxCandidates; ++i) {
        void* obj = candidates[i];
        if (obj == nullptr || !isMovingObjectRtti(obj) || api_.mo_is_dead(obj)) {
            continue;
        }
        if (readObjectId(obj) == 0u || !isValidCoalition(api_.mo_coalition(obj))) {
            continue;
        }
        osg::Vec3d pt{};
        api_.mo_get_point(obj, &pt);
        const double dx = pt.x - x;
        const double dz = pt.z - z;
        const double dist_sq = dx * dx + dz * dz;
        if (dist_sq <= best_dist_sq) {
            best_dist_sq = dist_sq;
            best_obj = obj;
        }
    }
    return best_obj;
}

bool DcsBridgeRuntime::initUnitLink(BridgeNode& node, void* moving_obj) noexcept {
    destroyUnitLink(node);
    if (moving_obj == nullptr || api_.link_ctor == nullptr || api_.link_set == nullptr) {
        return false;
    }
    auto* mem = _aligned_malloc(sizeof(cPointerTemplate<MovingObject>),
                                alignof(cPointerTemplate<MovingObject>));
    if (mem == nullptr) {
        return false;
    }
    std::memset(mem, 0, sizeof(cPointerTemplate<MovingObject>));
    api_.link_ctor(mem);
    api_.link_set(mem, static_cast<std::byte*>(moving_obj) + kLinkHostOffset);
    node.unit_link = static_cast<cPointerTemplate<MovingObject>*>(mem);
    return true;
}

void DcsBridgeRuntime::destroyUnitLink(BridgeNode& node) noexcept {
    if (node.unit_link == nullptr) {
        return;
    }
    if (api_.link_dtor != nullptr) {
        api_.link_dtor(node.unit_link);
    }
    _aligned_free(node.unit_link);
    node.unit_link = nullptr;
}

void* DcsBridgeRuntime::resolveNodeObject(const BridgeNode& node) const noexcept {
    if (node.unit_link == nullptr) {
        return nullptr;
    }
    void* host = nullptr;
    std::memcpy(&host, reinterpret_cast<const std::byte*>(node.unit_link) + 0x10u, sizeof(host));
    if (host == nullptr) {
        return nullptr;
    }
    return static_cast<std::byte*>(host) - kLinkHostOffset;
}

std::optional<std::size_t> DcsBridgeRuntime::allocSlot() noexcept {
    for (std::size_t i = 0u; i < kMaxBridgeSlots; ++i) {
        const std::uint32_t bit = 1u << static_cast<unsigned>(i);
        if ((slot_used_mask_ & bit) == 0u) {
            slot_used_mask_ |= bit;
            return i;
        }
    }
    return std::nullopt;
}

void DcsBridgeRuntime::releaseSlot(std::size_t slot) noexcept {
    if (slot < kMaxBridgeSlots) {
        slot_used_mask_ &= ~(1u << static_cast<unsigned>(slot));
    }
}

bool DcsBridgeRuntime::createOwnedTerminal(TerminalHandle& out, void* moving_obj,
                                           DatalinkTypes dl_type, double freq_hz,
                                           double bandwidth_hz, ObjectID node_id,
                                           TxChannel channel, void* thunk_fn) noexcept {
    out = TerminalHandle{};
    out.transiver = _aligned_malloc(kTransiverOwnerBytes, 16u);
    out.status = _aligned_malloc(kStatusBytes, alignof(DlinkNetSendTransiverStatusCmn));
    out.comm = _aligned_malloc(kDlCommBytes, 16u);
    if (!out.transiver || !out.status || !out.comm) {
        if (out.comm) _aligned_free(out.comm);
        if (out.status) _aligned_free(out.status);
        if (out.transiver) _aligned_free(out.transiver);
        out = TerminalHandle{};
        return false;
    }

    std::memset(out.transiver, 0, kTransiverOwnerBytes);
    std::memset(out.status, 0, kStatusBytes);
    std::memset(out.comm, 0, kDlCommBytes);
    out.owned = true;

    api_.tr_ctor(out.transiver, false);
    // Use setPosition (snapshots wPosition3 and leaves body_ = nullptr) so mid-tick
    // Group:destroy() / MovingObject::~MovingObject() can never cause a _purecall in
    // wRadioDevice::Position() during wRadioPropagationInterface::update().
    api_.tr_set_pos(out.transiver, moving_obj);
    api_.tr_set_devices(out.transiver, kRxSensitivityVm, kTxPowerW);
    api_.tr_set_exact_freq(out.transiver, freq_hz);
    api_.tr_set_bw(out.transiver, bandwidth_hz);
    api_.tr_set_mod(out.transiver, 0);
    // Match stock FA-18C MIDS_RT / DCS-F22: disable frequency selectivity on datalink terminals.
    api_.tr_set_freq_sel(out.transiver, false, false);

    // Construct each intrusive LinkBase in-place and pass its address directly so LinkHost's
    // doubly-linked list never receives a shallow memcpy copy (Day-1: confirm callee owns/unlinks).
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
    if (!out.hook.install(out.comm, api_.dl_recv_target, thunk_fn, owner_bounds, true)) {
        dcsLog("Failed to install shadow vtable hook on owned wDatalinkCommunicator");
        destroyTerminal(out);
        return false;
    }

    g_comm_dispatch[out.comm] = DispatchEntry{
        this, node_id, channel, out.hook.originalFn(), true};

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

void DcsBridgeRuntime::resolveGetDatalinkTerminalSlot() noexcept {
    if (api_.mo_get_dl_term_slot >= 40) {
        return;
    }
    HMODULE h_transport = GetModuleHandleW(L"Transport.dll");
    if (h_transport == nullptr) {
        return;
    }
    auto* vtab = reinterpret_cast<void* const*>(
        GetProcAddress(h_transport, "??_7woCar@@6BviObject@@@"));
    auto* target_fn = reinterpret_cast<void*>(
        GetProcAddress(h_transport, "?getDatalinkTerminal@woCar@@UEBAPEAVIwDatalinkTerminal@@E@Z"));
    if (vtab == nullptr || target_fn == nullptr) {
        return;
    }
    const ModuleBounds transport_bounds = queryModuleBoundsForAddress(target_fn);
    if (transport_bounds.base == 0u) {
        return;
    }
    std::ptrdiff_t matched_slot = -1;
    int match_count = 0;
    for (std::ptrdiff_t slot = 0; slot < 96; ++slot) {
        if (!transport_bounds.contains(&vtab[slot], sizeof(void*))) {
            break;
        }
        if (vtab[slot] == target_fn) {
            matched_slot = slot;
            ++match_count;
        }
    }
    if (match_count == 1 && matched_slot >= 40 && matched_slot <= 80) {
        api_.mo_get_dl_term_slot = matched_slot;
        std::ostringstream oss;
        oss << "Resolved MovingObject::getDatalinkTerminal vtable slot=" << matched_slot;
        dcsLog(oss.str());
    }
}

bool DcsBridgeRuntime::tryBorrowTerminal(TerminalHandle& out, void* moving_obj, ObjectID node_id,
                                         DatalinkTypes dl_type, TxChannel channel,
                                         void* thunk_fn) noexcept {
    out = TerminalHandle{};
    if (moving_obj == nullptr || api_.mo_get_dl_term_slot < 40 || api_.dl_get_type == nullptr) {
        return false;
    }

    void* const* mo_vtab = *reinterpret_cast<void* const* const*>(moving_obj);
    if (mo_vtab == nullptr || mo_vtab[api_.mo_get_dl_term_slot] == nullptr) {
        return false;
    }

    using GetDlTermFn = void*(__fastcall*)(const void*, unsigned char);
    auto get_term = reinterpret_cast<GetDlTermFn>(mo_vtab[api_.mo_get_dl_term_slot]);
    void* existing = get_term(moving_obj, static_cast<unsigned char>(dl_type));
    if (existing == nullptr) {
        return false;
    }

    void* const vptr = *reinterpret_cast<void* const*>(existing);
    const ModuleBounds owner_bounds = queryModuleBoundsForAddress(vptr);
    if (owner_bounds.base == 0u ||
        (!hasMsvcRttiBase(existing, ".?AVwDatalinkCommunicator@@", owner_bounds, true) &&
         !hasMsvcRttiBase(existing, ".?AVwDatalinkCommunicatorCmn@@", owner_bounds, true))) {
        return false;
    }

    if (api_.dl_get_type(existing) != static_cast<int>(dl_type)) {
        return false;
    }

    const char* label = (channel == TxChannel::Link16) ? "Link-16" : "SADL";
    if (!out.hook.install(existing, api_.dl_recv_target, thunk_fn, owner_bounds, false)) {
        std::ostringstream oss;
        oss << "Borrowed " << label << " terminal on unit " << node_id
            << " overrides receive_msg or crosses module bounds; skipping hook safely";
        dcsLog(oss.str());
        return false;
    }

    out.comm = existing;
    out.owned = false;
    g_comm_dispatch[out.comm] = DispatchEntry{
        this, node_id, channel, out.hook.originalFn(), false};

    std::ostringstream oss;
    oss << "Borrowed existing " << label << " terminal on unit " << node_id;
    dcsLog(oss.str());
    return true;
}

void DcsBridgeRuntime::installMail0x13C9Hook() noexcept {
    if (mail_hook_installed_ || mail_hook_failed_) {
        return;
    }
    if (api_.pp_global_mail == nullptr || *api_.pp_global_mail == nullptr ||
        api_.ed_mutex_lock == nullptr || api_.ed_mutex_unlock == nullptr ||
        api_.h_edcore == nullptr || api_.h_wradio == nullptr) {
        return;
    }

    void* srv = *api_.pp_global_mail;
    void* const* srv_vtab = *reinterpret_cast<void* const* const*>(srv);
    if (srv_vtab == nullptr) {
        mail_hook_failed_ = true;
        return;
    }

    const ModuleBounds edcore_bounds = queryModuleBoundsForAddress(srv_vtab);
    if (edcore_bounds.base == 0u ||
        reinterpret_cast<HMODULE>(edcore_bounds.base) != api_.h_edcore ||
        !edcore_bounds.contains(&srv_vtab[4], sizeof(void*)) ||
        srv_vtab[4] == nullptr) {
        dcsLog("MP 0x13C9 mail hook skipped: globalMail vtable validation failed");
        mail_hook_failed_ = true;
        return;
    }

    using GetFlagsFn = unsigned int(__fastcall*)(void*, unsigned int, unsigned int);
    auto get_flags = reinterpret_cast<GetFlagsFn>(srv_vtab[4]);
    const unsigned int flags = get_flags(srv, 0x13C9u, 0u);
    if (flags != 0x8000u) {
        std::ostringstream oss;
        oss << "MP 0x13C9 mail hook deferred: flags=0x" << std::hex << flags;
        dcsLog(oss.str());
        return;
    }

    auto* srv_bytes = static_cast<std::byte*>(srv);
    EdMutexGuard lock(srv_bytes + 0x08u, api_.ed_mutex_lock, api_.ed_mutex_unlock);

    struct MailHashNode {
        MailHashNode* next;
        MailHashNode* prev;
        std::uint32_t msg_id;
        std::uint32_t pad;
        void* handler;
    };

    const auto* head = *reinterpret_cast<MailHashNode* const*>(srv_bytes + 0x40u);
    const std::size_t count = *reinterpret_cast<const std::size_t*>(srv_bytes + 0x48u);
    if (head == nullptr || count == 0u || count > 4096u) {
        dcsLog("MP 0x13C9 mail hook skipped: handler map bounds invalid");
        mail_hook_failed_ = true;
        return;
    }

    const MailHashNode* cur = head->next;
    std::size_t steps = 0u;
    while (cur != nullptr && cur != head && steps < count) {
        if (cur->msg_id == 0x13C9u && cur->handler != nullptr) {
            auto* h_bytes = static_cast<std::byte*>(cur->handler);
            void* const h_vptr = *reinterpret_cast<void* const*>(h_bytes);
            const ModuleBounds wradio_bounds = queryModuleBoundsForAddress(h_vptr);
            if (wradio_bounds.base == 0u ||
                reinterpret_cast<HMODULE>(wradio_bounds.base) != api_.h_wradio) {
                dcsLog("MP 0x13C9 mail hook skipped: handler vptr not in wRadio.dll");
                mail_hook_failed_ = true;
                return;
            }
            const std::uint32_t h_msg_id =
                *reinterpret_cast<const std::uint32_t*>(h_bytes + 0x0Cu);
            const std::uint32_t h_flags =
                *reinterpret_cast<const std::uint32_t*>(h_bytes + 0x10u);
            if (h_msg_id != 0x13C9u || h_flags != 0x8000u) {
                dcsLog("MP 0x13C9 mail hook skipped: handler id/flags mismatch");
                mail_hook_failed_ = true;
                return;
            }
            auto* fn_slot = reinterpret_cast<Mail0x13C9CallbackFn*>(h_bytes + 0x20u);
            Mail0x13C9CallbackFn existing_fn = *fn_slot;
            if (existing_fn == &DcsBridgeRuntime::onMail0x13C9Thunk) {
                mail_0x13c9_handler_ = cur->handler;
                g_mail_hook_runtime = this;
                mail_hook_installed_ = true;
                return;
            }
            if (!wradio_bounds.contains(reinterpret_cast<const void*>(existing_fn), 1u)) {
                dcsLog("MP 0x13C9 mail hook skipped: callback pointer outside wRadio.dll");
                mail_hook_failed_ = true;
                return;
            }
            mail_0x13c9_handler_ = cur->handler;
            orig_mail_0x13c9_fn_ = existing_fn;
            g_mail_hook_runtime = this;
            *fn_slot = &DcsBridgeRuntime::onMail0x13C9Thunk;
            mail_hook_installed_ = true;
            dcsLog("Installed MP 0x13C9 datalink mail hook");
            return;
        }
        cur = cur->next;
        ++steps;
    }

    dcsLog("MP 0x13C9 mail hook skipped: handler entry not found");
    mail_hook_failed_ = true;
}

void DcsBridgeRuntime::restoreMail0x13C9Hook() noexcept {
    if (mail_hook_installed_ && mail_0x13c9_handler_ != nullptr && orig_mail_0x13c9_fn_ != nullptr) {
        if (api_.pp_global_mail != nullptr && *api_.pp_global_mail != nullptr &&
            api_.ed_mutex_lock != nullptr && api_.ed_mutex_unlock != nullptr) {
            auto* srv_bytes = static_cast<std::byte*>(*api_.pp_global_mail);
            EdMutexGuard lock(srv_bytes + 0x08u, api_.ed_mutex_lock, api_.ed_mutex_unlock);
            auto* fn_slot = reinterpret_cast<Mail0x13C9CallbackFn*>(
                static_cast<std::byte*>(mail_0x13c9_handler_) + 0x20u);
            if (*fn_slot == &DcsBridgeRuntime::onMail0x13C9Thunk) {
                *fn_slot = orig_mail_0x13c9_fn_;
            }
        }
    }
    mail_hook_installed_ = false;
    mail_hook_failed_ = false;
    mail_0x13c9_handler_ = nullptr;
    orig_mail_0x13c9_fn_ = nullptr;
    if (g_mail_hook_runtime == this) {
        g_mail_hook_runtime = nullptr;
    }
    recent_rx_dedup_.clear();
}

void DcsBridgeRuntime::pruneRecentRxDedup(double now_sec) noexcept {
    while (!recent_rx_dedup_.empty()) {
        const double age = now_sec - recent_rx_dedup_.front().model_time;
        if (age > kRxDedupWindowSec || age < -kRxDedupWindowSec) {
            recent_rx_dedup_.pop_front();
        } else {
            break;
        }
    }
}

bool DcsBridgeRuntime::hasRecentRxDedup(ObjectID node_id, TxChannel channel, ObjectID sender_id,
                                        std::string_view csv, double now_sec) noexcept {
    pruneRecentRxDedup(now_sec);
    for (const auto& entry : recent_rx_dedup_) {
        if (entry.node_id == node_id && entry.channel == channel &&
            entry.sender_id == sender_id && entry.csv == csv) {
            return true;
        }
    }
    return false;
}

void DcsBridgeRuntime::recordRecentRxDedup(ObjectID node_id, TxChannel channel, ObjectID sender_id,
                                           std::string_view csv, double now_sec) {
    pruneRecentRxDedup(now_sec);
    while (recent_rx_dedup_.size() >= kMaxRxDedupEntries) {
        recent_rx_dedup_.pop_front();
    }
    recent_rx_dedup_.push_back(RecentRxEntry{
        node_id, channel, sender_id, std::string(csv), now_sec});
}

void DcsBridgeRuntime::destroyTerminal(TerminalHandle& term) noexcept {
    if (term.comm != nullptr) {
        g_comm_dispatch.erase(term.comm);
    }
    term.hook.restore();

    if (!term.owned) {
        // Borrowed terminals are engine-owned: never disable transceivers or invoke dtors.
        term.comm = nullptr;
        term.status = nullptr;
        term.transiver = nullptr;
        return;
    }

    if (term.transiver != nullptr && api_.tr_set_tx != nullptr && api_.tr_set_rx != nullptr) {
        api_.tr_set_tx(term.transiver, false);
        api_.tr_set_rx(term.transiver, false);
    }
    if (term.comm != nullptr && api_.dl_dtor != nullptr) {
        api_.dl_dtor(term.comm);
    }
    if (term.status != nullptr) {
        // DlinkNetSendTransiverStatusCmn dtor is not exported in wRadio.def; invoke scalar
        // deleting dtor slot 0 with flag=0 (no cross-DLL operator delete).
        void* const* vptr = *reinterpret_cast<void* const* const*>(term.status);
        const ModuleBounds wradio_bounds = queryModuleBoundsForAddress(vptr);
        if (vptr != nullptr && wradio_bounds.contains(vptr, sizeof(void*)) &&
            vptr[0] != nullptr && wradio_bounds.contains(vptr[0], 1u)) {
            using ScalarDtorFn = void(__fastcall*)(void*, unsigned int);
            reinterpret_cast<ScalarDtorFn>(vptr[0])(term.status, 0u);
        }
    }
    if (term.transiver != nullptr && api_.tr_dtor != nullptr) {
        api_.tr_dtor(term.transiver);
    }

    if (term.comm != nullptr) _aligned_free(term.comm);
    if (term.status != nullptr) _aligned_free(term.status);
    if (term.transiver != nullptr) _aligned_free(term.transiver);

    term = TerminalHandle{};
}

void DcsBridgeRuntime::cacheEntityFromPointer(void* moving_obj, ObjectID id, int coalition,
                                              double now_sec, std::optional<TxChannel> channel) {
    osg::Vec3d pt{};
    api_.mo_get_point(moving_obj, &pt);
    const osg::Vec3f* vel = api_.mo_velocity(moving_obj);
    const double speed_ms = computeSpeedMs(vel);
    void* const grp = getGroup(static_cast<const MovingObject*>(moving_obj));

    auto& ce = entity_cache_[id];
    ce.info.object_id = id;
    ce.info.coalition = coalition;
    if (const auto me = mission_entities_.find(id); me != mission_entities_.end()) {
        ce.info.is_air = me->second.is_air;
        ce.info.is_awacs = me->second.is_awacs;
        ce.info.group_key = me->second.group_key;
        ce.info.is_player = me->second.is_player;
        ce.info.has_link16 = me->second.has_link16;
    } else {
        ce.info.is_air = (speed_ms >= kAirborneSpeedThresholdMs);
        ce.info.group_key = (grp != nullptr)
                                ? static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(grp))
                                : static_cast<std::uint64_t>(id);
    }
    ce.x = pt.x;
    ce.y = pt.y;
    ce.z = pt.z;
    ce.last_seen_sec = now_sec;
    ce.has_pos = true;
    if (channel.has_value()) {
        if (*channel == TxChannel::Link16) {
            ce.seen_l16 = true;
        } else {
            ce.seen_sadl = true;
        }
    }
}

void DcsBridgeRuntime::updateNodeKinematics(BridgeNode& node, void* moving_obj, double now_sec) {
    osg::Vec3d pt{};
    api_.mo_get_point(moving_obj, &pt);
    node.last_x = pt.x;
    node.last_y = pt.y;
    node.last_z = pt.z;

    double lat_deg = 0.0;
    double lon_deg = 0.0;
    MapCoordsSpace::MapCoords::LatLon(pt.x, pt.z, lat_deg, lon_deg);
    const osg::Vec3f* vel = api_.mo_velocity(moving_obj);
    const double speed_ms = computeSpeedMs(vel);

    NodeDescriptor desc{};
    desc.object_id = node.object_id;
    desc.coalition = node.coalition;
    desc.is_air = (speed_ms >= kAirborneSpeedThresholdMs);
    desc.slot = node.slot;
    desc.callsign = sanitizeCallsign(edToStd(api_.mo_get_name(moving_obj)));
    desc.lat_deg = lat_deg;
    desc.lon_deg = lon_deg;
    desc.alt_ft = pt.y * kMetersToFeet;
    desc.course_deg = computeCourseDeg(vel);
    desc.speed_kt = speed_ms * kMsToKnots;
    core_.addOrUpdateNode(desc);

    cacheEntityFromPointer(moving_obj, node.object_id, node.coalition, now_sec, std::nullopt);
}

bool DcsBridgeRuntime::attachNode(const TaggedBacnUnit& unit) {
    if (!isValidCoalition(unit.coalition)) {
        return false;
    }

    bool confirmed_dead = false;
    void* moving_obj = findMovingObjectInBox(
        unit.object_id, unit.x, unit.z,
        unit.y - kAttachHalfExtentM, unit.y + kAttachHalfExtentM,
        kAttachHalfExtentM, &confirmed_dead);
    if (moving_obj == nullptr) {
        if (confirmed_dead) {
            entity_cache_.erase(unit.object_id);
        }
        return false;
    }

    const int coalition = api_.mo_coalition(moving_obj);
    if (!isValidCoalition(coalition)) {
        return false;
    }

    auto existing = nodes_.find(unit.object_id);
    if (existing != nodes_.end()) {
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
    node.last_x = unit.x;
    node.last_y = unit.y;
    node.last_z = unit.z;
    if (!initUnitLink(node, moving_obj)) {
        releaseSlot(*slot);
        return false;
    }

    if (api_.mo_get_dl_term_slot < 40) {
        resolveGetDatalinkTerminalSlot();
    }

    // Attempt borrowing existing engine datalink terminals (e.g., stock E-3A Link-16 or M1097 SADL)
    // BEFORE creating owned terminals.
    const bool borrowed_l16 = tryBorrowTerminal(
        node.l16, moving_obj, node.object_id, DATALINK_TYPE_LINK16, TxChannel::Link16,
        reinterpret_cast<void*>(&DcsBridgeRuntime::onLink16ReceiveThunk));
    const bool borrowed_sadl = tryBorrowTerminal(
        node.sadl, moving_obj, node.object_id, DATALINK_TYPE_SADL, TxChannel::Sadl,
        reinterpret_cast<void*>(&DcsBridgeRuntime::onSadlReceiveThunk));

    if (!borrowed_sadl) {
        if (!createOwnedTerminal(node.sadl, moving_obj, DATALINK_TYPE_SADL,
                                 kSadlFreqHz, kSadlBwHz, node.object_id,
                                 TxChannel::Sadl,
                                 reinterpret_cast<void*>(&DcsBridgeRuntime::onSadlReceiveThunk))) {
            destroyTerminal(node.l16);
            destroyUnitLink(node);
            releaseSlot(*slot);
            return false;
        }
    }

    if (!borrowed_l16) {
        if (!createOwnedTerminal(
                node.l16, moving_obj, DATALINK_TYPE_LINK16,
                kLink16FreqHz, kLink16BwHz, node.object_id,
                TxChannel::Link16,
                reinterpret_cast<void*>(&DcsBridgeRuntime::onLink16ReceiveThunk))) {
            destroyTerminal(node.sadl);
            destroyUnitLink(node);
            releaseSlot(*slot);
            return false;
        }
    }

    auto [it, inserted] = nodes_.emplace(node.object_id, std::move(node));
    if (!inserted) {
        destroyTerminal(node.l16);
        destroyTerminal(node.sadl);
        destroyUnitLink(node);
        releaseSlot(node.slot);
        return false;
    }
    updateNodeKinematics(it->second, moving_obj, current_model_time_);

    std::ostringstream oss;
    oss << "Attached BACN node id=" << it->second.object_id
        << " coal=" << it->second.coalition
        << " slot=" << it->second.slot
        << " l16=" << (borrowed_l16 ? "borrowed" : "owned")
        << " sadl=" << (borrowed_sadl ? "borrowed" : "owned");
    dcsLog(oss.str());
    return true;
}

void DcsBridgeRuntime::detachNode(ObjectID object_id) noexcept {
    auto it = nodes_.find(object_id);
    if (it == nodes_.end()) {
        return;
    }
    core_.removeNode(object_id);
    destroyTerminal(it->second.l16);
    destroyTerminal(it->second.sadl);
    destroyUnitLink(it->second);
    releaseSlot(it->second.slot);
    nodes_.erase(it);
}

void DcsBridgeRuntime::detachAllNodes() noexcept {
    for (auto& [id, node] : nodes_) {
        (void)id;
        destroyTerminal(node.l16);
        destroyTerminal(node.sadl);
        destroyUnitLink(node);
        releaseSlot(node.slot);
    }
    nodes_.clear();
}

std::size_t DcsBridgeRuntime::syncBacnUnits(const std::vector<TaggedBacnUnit>& units) {
    if (!mission_active_ || !codec_ready_ || !refreshBindings()) {
        return units.size();
    }
    const double now_sec = wTime::GetModelTime();
    handleModelTimeRewind(now_sec);

    std::size_t unattached_count = 0u;
    std::unordered_map<ObjectID, bool> desired;
    desired.reserve(units.size());
    for (const auto& u : units) {
        if (isValidCoalition(u.coalition)) {
            desired[u.object_id] = true;
            if (!attachNode(u)) {
                ++unattached_count;
            }
        }
    }

    std::vector<ObjectID> to_remove;
    for (const auto& [id, node] : nodes_) {
        (void)node;
        if (desired.find(id) == desired.end()) {
            to_remove.push_back(id);
        }
    }
    for (ObjectID id : to_remove) {
        detachNode(id);
    }
    return unattached_count;
}

void DcsBridgeRuntime::syncMissionEntities(const std::vector<EntityInfo>& entities) {
    mission_entities_.clear();
    mission_entities_.reserve(entities.size());
    for (const auto& info : entities) {
        if (info.object_id != 0u && isValidCoalition(info.coalition)) {
            mission_entities_[info.object_id] = info;
        }
    }
}

void DcsBridgeRuntime::runOneTimeSpFallbackScan() {
    if (!mission_active_ || !codec_ready_ || fallback_scan_done_ || !refreshBindings()) {
        return;
    }
    if (is_multiplayer_ && !cfg_.allow_unsafe_mp_fallback) {
        dcsLog("Mission hook unavailable in MP; refusing C++ fallback scan (allow_unsafe_mp_fallback=false)");
        fallback_scan_done_ = true;
        return;
    }
    fallback_scan_done_ = true;

    if (!api_.pp_vi_obj_mgr || !*api_.pp_vi_obj_mgr) {
        return;
    }

    const ObjectID human_id =
        (api_.pp_world_mgr && *api_.pp_world_mgr && api_.id_of_human)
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
        if (obj == nullptr || !isMovingObjectRtti(obj) || api_.mo_is_dead(obj)) {
            continue;
        }
        const ObjectID id = readObjectId(obj);
        if (!cfg_.allow_human_relay && human_id != 0u && id == human_id) {
            continue;
        }
        const int coalition = api_.mo_coalition(obj);
        if (!isValidCoalition(coalition)) {
            continue;
        }
        const std::string name = edToStd(api_.mo_get_name(obj));
        if (!matchesBacnTag(name, cfg_.tag_token)) {
            continue;
        }
        osg::Vec3d pt{};
        api_.mo_get_point(obj, &pt);
        matched.push_back(TaggedBacnUnit{id, pt.x, pt.y, pt.z, coalition});
    }

    std::ostringstream oss;
    oss << "One-time SP fallback scan matched " << matched.size() << " BACN unit(s)";
    dcsLog(oss.str());
    syncBacnUnits(matched);
}

void DcsBridgeRuntime::step() {
    if (!mission_active_ || !codec_ready_ || !refreshBindings()) {
        return;
    }

    if (is_multiplayer_ && !mail_hook_installed_ && !mail_hook_failed_) {
        installMail0x13C9Hook();
    }

    const double now_sec = wTime::GetModelTime();
    if (!std::isfinite(now_sec)) {
        return;
    }
    handleModelTimeRewind(now_sec);
    if (has_last_step_time_ && (now_sec - last_step_time_) < cfg_.step_interval_sec) {
        return;
    }
    has_last_step_time_ = true;
    last_step_time_ = now_sec;

    std::vector<ObjectID> dead_ids;
    for (auto& [id, node] : nodes_) {
        void* mo = resolveNodeObject(node);
        if (mo == nullptr || api_.mo_is_dead(mo)) {
            dead_ids.push_back(id);
            continue;
        }
        if (node.sadl.owned && node.sadl.transiver != nullptr) {
            api_.tr_set_pos(node.sadl.transiver, mo);
            api_.tr_update(node.sadl.transiver);
        }
        if (node.l16.owned && node.l16.transiver != nullptr) {
            api_.tr_set_pos(node.l16.transiver, mo);
            api_.tr_update(node.l16.transiver);
        }
        updateNodeKinematics(node, mo, now_sec);
    }

    for (ObjectID id : dead_ids) {
        entity_cache_.erase(id);
        detachNode(id);
    }

    for (auto it = entity_cache_.begin(); it != entity_cache_.end();) {
        if ((now_sec - it->second.last_seen_sec) > kRecipientStaleSec) {
            it = entity_cache_.erase(it);
        } else {
            ++it;
        }
    }

    core_.step(now_sec);

    if (!has_last_stats_log_ || (now_sec - last_stats_log_time_) >= kStatsLogIntervalSec) {
        const BridgeStats& s = core_.stats();
        if (!has_last_stats_log_ || statsChanged(s, last_logged_stats_)) {
            std::ostringstream oss;
            oss << "Stats(nodes=" << s.active_nodes
                << " rx_l16=" << s.rx_l16
                << " rx_sadl=" << s.rx_sadl
                << " tx_l16=" << s.tx_l16
                << " tx_sadl=" << s.tx_sadl
                << " drop_coal=" << s.dropped_coalition
                << " drop_echo=" << s.dropped_echo
                << " drop_frnd=" << s.dropped_friendly_track
                << " drop_j91=" << s.dropped_malformed_j91
                << " drop_budg=" << s.dropped_tx_budget << ")";
            dcsLog(oss.str());
            last_logged_stats_ = s;
        }
        has_last_stats_log_ = true;
        last_stats_log_time_ = now_sec;
    }
}

std::optional<EntityInfo> DcsBridgeRuntime::lookupSender(std::uint32_t object_id,
                                                         double lat_deg, double lon_deg) {
    last_resolved_sender_id_ = object_id;
    if (!api_.ready()) {
        return std::nullopt;
    }

    if (object_id == 0u) {
        if (lat_deg == 0.0 && lon_deg == 0.0) {
            return std::nullopt;
        }
        double x = 0.0;
        double z = 0.0;
        MapCoordsSpace::MapCoords::GetCoords(lat_deg, lon_deg, x, z);
        void* mo = findClosestMovingObjectInBox(x, z, -5000.0, 30000.0, kSenderHalfExtentM);
        if (mo == nullptr) {
            return std::nullopt;
        }
        const ObjectID real_id = readObjectId(mo);
        const int coalition = api_.mo_coalition(mo);
        if (real_id == 0u || !isValidCoalition(coalition)) {
            return std::nullopt;
        }
        last_resolved_sender_id_ = real_id;
        cacheEntityFromPointer(mo, real_id, coalition, current_model_time_, std::nullopt);
        if (const auto me = mission_entities_.find(real_id); me != mission_entities_.end()) {
            return me->second;
        }
        return entity_cache_[real_id].info;
    }

    const auto me = mission_entities_.find(object_id);
    auto cached = entity_cache_.find(object_id);
    const bool has_coords = (lat_deg != 0.0 || lon_deg != 0.0);
    const bool needs_pos_refresh =
        has_coords &&
        (cached == entity_cache_.end() || !cached->second.has_pos ||
         (current_model_time_ - cached->second.last_seen_sec) > 5.0);

    if (!needs_pos_refresh) {
        if (me != mission_entities_.end()) {
            return me->second;
        }
        if (cached != entity_cache_.end()) {
            return cached->second.info;
        }
    }

    if (has_coords) {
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
            mission_entities_.erase(object_id);
            return std::nullopt;
        }
    }

    if (me != mission_entities_.end()) {
        return me->second;
    }
    if (cached != entity_cache_.end()) {
        return cached->second.info;
    }
    return std::nullopt;
}

bool DcsBridgeRuntime::passesHorizonCheck(double x1, double y1, double z1,
                                          double x2, double y2, double z2) noexcept {
    const double h1 = std::max(0.0, y1);
    const double h2 = std::max(0.0, y2);
    const double horizon_km = 4.12 * (std::sqrt(h1) + std::sqrt(h2));
    const double dist_km = std::hypot(x2 - x1, z2 - z1) / 1000.0;
    return dist_km <= horizon_km;
}

void DcsBridgeRuntime::send(std::uint32_t node_object_id, const TxEnvelope& env) {
    if (!mission_active_ || !codec_ready_ || env.csv.empty() || !api_.ready()) {
        return;
    }
    auto it = nodes_.find(node_object_id);
    if (it == nodes_.end()) {
        return;
    }

    const BridgeNode& node = it->second;
    const ObjectID sender_id = (env.sender_id != 0u) ? env.sender_id : node_object_id;
    prepareDatalinkMsg(scratch_tx_msg_, sender_id, env.csv);

    TerminalHandle* term = (env.channel == TxChannel::Link16)
                               ? &it->second.l16
                               : &it->second.sadl;

    // Auto uses dl_send_msg whenever term->comm != nullptr (no duplication) and falls back to
    // wCommMail::sendDlnkMessage only when term->comm == nullptr. ForceOn always uses
    // sendDlnkMessage; ForceOff never does.
    const bool use_mail =
        (cfg_.mp_mail_fallback == MpMailFallbackMode::ForceOn) ||
        (cfg_.mp_mail_fallback == MpMailFallbackMode::Auto && term->comm == nullptr);

    if (!use_mail) {
        if (term->comm != nullptr) {
            recordCapturedFrame(captured_tx_, node_object_id, env.channel, sender_id, env.csv);
            api_.dl_send_msg(term->comm, scratch_tx_msg_);
        }
        return;
    }

    if (cfg_.mp_mail_los_check) {
        bool any_in_horizon = false;
        for (const auto& [target_id, ce] : entity_cache_) {
            if (target_id == node_object_id || target_id == sender_id ||
                ce.info.coalition != node.coalition ||
                (current_model_time_ - ce.last_seen_sec) > kRecipientStaleSec) {
                continue;
            }
            const bool band_match =
                (env.channel == TxChannel::Link16) ? ce.seen_l16 : ce.seen_sadl;
            if (band_match &&
                passesHorizonCheck(node.last_x, node.last_y, node.last_z, ce.x, ce.y, ce.z)) {
                any_in_horizon = true;
                break;
            }
        }
        if (!any_in_horizon) {
            return;
        }
    }

    recordCapturedFrame(captured_tx_, node_object_id, env.channel, sender_id, env.csv);
    const auto slot = static_cast<unsigned char>(env.channel);
    wCommMail::sendDlnkMessage(node_object_id, slot, scratch_tx_msg_, 0);
}

void __fastcall DcsBridgeRuntime::onLink16ReceiveThunk(void* self, const datalink_msg& msg) {
    DispatchEntry entry{};
    bool found = false;
    try {
        auto it = g_comm_dispatch.find(self);
        if (it == g_comm_dispatch.end() || it->second.runtime == nullptr) {
            return;
        }
        entry = it->second;
        found = true;
        entry.runtime->handleReceive(self, TxChannel::Link16, msg);
    } catch (...) {
        dcsLog("Exception caught in onLink16ReceiveThunk");
    }
    if (found && !entry.owning && entry.orig_fn != nullptr) {
        using RecvFn = void(__fastcall*)(void*, const datalink_msg&);
        reinterpret_cast<RecvFn>(entry.orig_fn)(self, msg);
    }
}

void __fastcall DcsBridgeRuntime::onSadlReceiveThunk(void* self, const datalink_msg& msg) {
    DispatchEntry entry{};
    bool found = false;
    try {
        auto it = g_comm_dispatch.find(self);
        if (it == g_comm_dispatch.end() || it->second.runtime == nullptr) {
            return;
        }
        entry = it->second;
        found = true;
        entry.runtime->handleReceive(self, TxChannel::Sadl, msg);
    } catch (...) {
        dcsLog("Exception caught in onSadlReceiveThunk");
    }
    if (found && !entry.owning && entry.orig_fn != nullptr) {
        using RecvFn = void(__fastcall*)(void*, const datalink_msg&);
        reinterpret_cast<RecvFn>(entry.orig_fn)(self, msg);
    }
}

void __fastcall DcsBridgeRuntime::onMail0x13C9Thunk(ObjectID recipient_id,
                                                       unsigned char dl_type,
                                                       const datalink_msg& msg) {
    DcsBridgeRuntime* const runtime = g_mail_hook_runtime;
    const Mail0x13C9CallbackFn orig_fn = (runtime != nullptr) ? runtime->orig_mail_0x13c9_fn_ : nullptr;
    if (orig_fn != nullptr) {
        orig_fn(recipient_id, dl_type, msg);
    }
    if (runtime == nullptr) {
        return;
    }
    try {
        runtime->deliverFromMail0x13C9(recipient_id, dl_type, msg);
    } catch (...) {
        dcsLog("Exception caught in onMail0x13C9Thunk");
    }
}

void DcsBridgeRuntime::dispatchInboundMessage(ObjectID node_id, TxChannel channel,
                                              ObjectID sender_id, std::string_view csv) {
    last_resolved_sender_id_ = sender_id;
    recordCapturedFrame(captured_rx_, node_id, channel, sender_id, csv);
    if (channel == TxChannel::Link16) {
        core_.onLink16Message(node_id, sender_id, csv, current_model_time_);
    } else {
        core_.onSadlMessage(node_id, sender_id, csv, current_model_time_);
    }

    // Update band flags after core_ calls lookupSender so newly cached senders are tagged immediately.
    const ObjectID effective_id = (sender_id != 0u) ? sender_id : last_resolved_sender_id_;
    if (effective_id != 0u) {
        auto ce = entity_cache_.find(effective_id);
        if (ce == entity_cache_.end()) {
            if (const auto me = mission_entities_.find(effective_id);
                me != mission_entities_.end()) {
                CachedEntity entry{};
                entry.info = me->second;
                entry.last_seen_sec = current_model_time_;
                ce = entity_cache_.emplace(effective_id, entry).first;
            }
        }
        if (ce != entity_cache_.end()) {
            ce->second.last_seen_sec = current_model_time_;
            if (channel == TxChannel::Link16) {
                ce->second.seen_l16 = true;
            } else {
                ce->second.seen_sadl = true;
            }
        }
    }
}

void DcsBridgeRuntime::deliverFromMail0x13C9(ObjectID recipient_id, unsigned char dl_type,
                                             const datalink_msg& msg) {
    if (!mission_active_ || !codec_ready_ || nodes_.empty()) {
        return;
    }
    if (!msg.is_text_info || msg.message.c_str() == nullptr || msg.message.size() == 0u) {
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
    if (msg.senderID != 0u && nodes_.contains(msg.senderID)) {
        return;
    }

    const double now_sec = wTime::GetModelTime();
    handleModelTimeRewind(now_sec);

    int known_coal = 0;
    bool has_pos = false;
    double sx = 0.0;
    double sy = 0.0;
    double sz = 0.0;

    if (msg.senderID != 0u) {
        if (const auto me = mission_entities_.find(msg.senderID); me != mission_entities_.end()) {
            known_coal = me->second.coalition;
        }
        auto ce = entity_cache_.find(msg.senderID);
        if (ce != entity_cache_.end()) {
            if (known_coal == 0) {
                known_coal = ce->second.info.coalition;
            }
            if (ce->second.has_pos) {
                if ((current_model_time_ - ce->second.last_seen_sec) > 5.0) {
                    if (void* mo = findMovingObjectInBox(msg.senderID, ce->second.x, ce->second.z,
                                                         -5000.0, 30000.0, 5000.0)) {
                        const int coal = api_.mo_coalition(mo);
                        if (isValidCoalition(coal)) {
                            cacheEntityFromPointer(mo, msg.senderID, coal, current_model_time_,
                                                   std::nullopt);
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
    }

    if (known_coal == 0 && recipient_id != 0u) {
        if (const auto me = mission_entities_.find(recipient_id); me != mission_entities_.end()) {
            known_coal = me->second.coalition;
        } else if (const auto ce = entity_cache_.find(recipient_id); ce != entity_cache_.end()) {
            known_coal = ce->second.info.coalition;
        }
    }

    const std::string_view csv(msg.message.c_str(), msg.message.size());
    std::vector<ObjectID> targets;
    targets.reserve(nodes_.size());
    for (const auto& [node_id, node] : nodes_) {
        if (known_coal != 0 && node.coalition != known_coal) {
            continue;
        }
        if (has_pos && !passesHorizonCheck(sx, sy, sz, node.last_x, node.last_y, node.last_z)) {
            continue;
        }
        if (hasRecentRxDedup(node_id, channel, msg.senderID, csv, current_model_time_)) {
            continue;
        }
        targets.push_back(node_id);
    }

    for (ObjectID node_id : targets) {
        recordRecentRxDedup(node_id, channel, msg.senderID, csv, current_model_time_);
        dispatchInboundMessage(node_id, channel, msg.senderID, csv);
    }
}

void DcsBridgeRuntime::handleReceive(const void* comm, TxChannel channel,
                                     const datalink_msg& msg) {
    auto it = g_comm_dispatch.find(comm);
    if (it == g_comm_dispatch.end() || !mission_active_ || !codec_ready_) {
        return;
    }
    if (!msg.is_text_info || msg.message.c_str() == nullptr || msg.message.size() == 0u) {
        return;
    }

    const double now_sec = wTime::GetModelTime();
    handleModelTimeRewind(now_sec);

    const std::string_view csv(msg.message.c_str(), msg.message.size());
    const ObjectID node_id = it->second.node_id;
    dispatchInboundMessage(node_id, channel, msg.senderID, csv);
    recordRecentRxDedup(node_id, channel, msg.senderID, csv, current_model_time_);
}

}  // namespace dcs_bridge
