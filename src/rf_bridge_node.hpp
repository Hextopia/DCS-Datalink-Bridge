#pragma once

#include "bridge_config.hpp"
#include "bridge_core.hpp"
#include "bridge_types.hpp"
#include "dcs_codec_adapter.hpp"
#include "shadow_vtable.hpp"

#include "dcs_sdk_abi.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dcs_bridge {

struct CapturedFrame {
    ObjectID node_id = 0;
    TxChannel channel = TxChannel::Sadl;
    ObjectID sender_id = 0;
    std::string csv;
    double model_time = 0.0;
};

struct DebugNodeInfo {
    ObjectID object_id = 0;
    int coalition = 0;
    std::size_t slot = 0;
    bool l16_owned = false;
    bool sadl_owned = false;
};

class DcsBridgeRuntime : public IEntityLookup, public ITxSink {
public:
    DcsBridgeRuntime();
    ~DcsBridgeRuntime();

    DcsBridgeRuntime(const DcsBridgeRuntime&) = delete;
    DcsBridgeRuntime& operator=(const DcsBridgeRuntime&) = delete;

    void onMissionStart(bool is_multiplayer);
    void onMissionStop();
    std::size_t syncBacnUnits(const std::vector<TaggedBacnUnit>& units);
    void syncMissionEntities(const std::vector<EntityInfo>& entities);
    void runOneTimeSpFallbackScan();
    void step();
    void configure(const BridgeConfig& cfg);

    const BridgeConfig& config() const noexcept { return cfg_; }
    const BridgeStats& stats() const noexcept { return core_.stats(); }

    bool debugInjectRx(ObjectID node_object_id, TxChannel channel,
                       ObjectID sender_object_id, std::string_view raw_csv,
                       std::string& out_error);
    std::vector<CapturedFrame> debugDrainCapturedRx();
    std::vector<CapturedFrame> debugDrainCapturedTx();
    std::vector<DebugNodeInfo> debugGetNodes() const;

    std::optional<EntityInfo> lookupSender(std::uint32_t object_id, double lat_deg,
                                           double lon_deg) override;
    void send(std::uint32_t node_object_id, const TxEnvelope& env) override;

private:
    struct EngineBindings {
        HMODULE h_wradio = nullptr;
        HMODULE h_edcore = nullptr;
        HMODULE h_worldgen = nullptr;
        HMODULE h_edobjects = nullptr;
        HMODULE h_world = nullptr;

        void** pp_vi_obj_mgr = nullptr;
        void** pp_world_mgr = nullptr;
        void** pp_global_mail = nullptr;

        using LinkBaseCtorFn = void(__fastcall*)(void*);
        using LinkBaseDtorFn = void(__fastcall*)(void*);
        using LinkBaseSetFn = void(__fastcall*)(void*, void*);

        using GetBoxListFn = int(__fastcall*)(void*, const osg::Vec3f&, const osg::Vec3f&,
                                              void**, int, unsigned int);
        using IdOfHumanFn = ObjectID(__fastcall*)(void*);
        using CoalitionFn = const int(__fastcall*)(const void*);
        using GetPointFn = osg::Vec3d*(__fastcall*)(void*, osg::Vec3d*);
        using IsDeadFn = bool(__fastcall*)(const void*);
        using VectorVelocityFn = const osg::Vec3f*(__fastcall*)(const void*);
        using GetNameFn = const ed::string*(__fastcall*)(const void*);

        using TransiverCtorFn = void(__fastcall*)(void*, bool);
        using TransiverDtorFn = void(__fastcall*)(void*);
        using TransiverSetPosFn = void(__fastcall*)(void*, void*);
        using TransiverSetDevicesFn = void(__fastcall*)(void*, double, double);
        using TransiverSetDoubleFn = void(__fastcall*)(void*, double);
        using TransiverSetModFn = void(__fastcall*)(void*, int);
        using TransiverSetBool2Fn = void(__fastcall*)(void*, bool, bool);
        using TransiverSetBoolFn = void(__fastcall*)(void*, bool);
        using TransiverUpdateFn = void(__fastcall*)(void*);

        // Win64 x64 ABI passes >8-byte structs by pointer; pass &link directly to avoid
        // shallow-copying the intrusive LinkBase list node.
        using StatusCtorFn = void(__fastcall*)(void*, DatalinkTypes,
                                               cPointerTemplate<MovingObject>*);
        using DlCommCtorFn = void(__fastcall*)(void*, cPointerTemplate<MovingObject>*,
                                               unsigned int, unsigned int, void*,
                                               DatalinkTypes, void*);
        using DlCommDtorFn = void(__fastcall*)(void*);
        using DlCommSendMsgFn = void(__fastcall*)(void*, const datalink_msg&);
        using DlCommGetCommFn = void*(__fastcall*)(void*);
        using DlCommSetBitsFn = void(__fastcall*)(void*, const std::bitset<32>&);
        using CommSetDefaultBitsFn = void(__fastcall*)(void*, const std::bitset<32>&);
        using GetDlTypeFn = int(__fastcall*)(const void*);
        using EdMutexFn = void(__fastcall*)(void*);

        LinkBaseCtorFn link_ctor = nullptr;
        LinkBaseDtorFn link_dtor = nullptr;
        LinkBaseSetFn link_set = nullptr;

        GetBoxListFn get_box_list = nullptr;
        IdOfHumanFn id_of_human = nullptr;
        CoalitionFn mo_coalition = nullptr;
        GetPointFn mo_get_point = nullptr;
        IsDeadFn mo_is_dead = nullptr;
        VectorVelocityFn mo_velocity = nullptr;
        GetNameFn mo_get_name = nullptr;

        TransiverCtorFn tr_ctor = nullptr;
        TransiverDtorFn tr_dtor = nullptr;
        TransiverSetPosFn tr_set_pos = nullptr;
        TransiverSetDevicesFn tr_set_devices = nullptr;
        TransiverSetDoubleFn tr_set_exact_freq = nullptr;
        TransiverSetDoubleFn tr_set_bw = nullptr;
        TransiverSetModFn tr_set_mod = nullptr;
        TransiverSetBool2Fn tr_set_freq_sel = nullptr;
        TransiverSetBoolFn tr_set_rx = nullptr;
        TransiverSetBoolFn tr_set_tx = nullptr;
        TransiverUpdateFn tr_update = nullptr;

        StatusCtorFn status_ctor = nullptr;
        DlCommCtorFn dl_ctor = nullptr;
        DlCommDtorFn dl_dtor = nullptr;
        DlCommSendMsgFn dl_send_msg = nullptr;
        DlCommGetCommFn dl_get_comm = nullptr;
        DlCommSetBitsFn dl_set_rx_bits = nullptr;
        CommSetDefaultBitsFn comm_set_default_bits = nullptr;
        GetDlTypeFn dl_get_type = nullptr;
        void* dl_recv_target = nullptr;

        std::ptrdiff_t mo_get_dl_term_slot = -1;
        EdMutexFn ed_mutex_lock = nullptr;
        EdMutexFn ed_mutex_unlock = nullptr;

        bool ready() const noexcept;
    };

    struct TerminalHandle {
        void* transiver = nullptr;
        void* status = nullptr;
        void* comm = nullptr;
        bool owned = false;
        ShadowVtableHook hook;
    };

    struct BridgeNode {
        ObjectID object_id = 0;
        cPointerTemplate<MovingObject>* unit_link = nullptr;
        int coalition = 0;
        std::size_t slot = 0;
        double last_x = 0.0;
        double last_y = 0.0;
        double last_z = 0.0;
        TerminalHandle l16;
        TerminalHandle sadl;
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

    struct RecentRxEntry {
        ObjectID node_id = 0;
        TxChannel channel = TxChannel::Sadl;
        ObjectID sender_id = 0;
        std::string csv;
        double model_time = 0.0;
    };

    using Mail0x13C9CallbackFn = void(__fastcall*)(ObjectID recipient_id, unsigned char dl_type,
                                                   const datalink_msg& msg);

    static constexpr std::size_t kMaxCapturedFrames = 64u;
    static constexpr double kRxDedupWindowSec = 0.20;
    static constexpr std::size_t kMaxRxDedupEntries = 256u;

    bool refreshBindings() noexcept;
    void handleModelTimeRewind(double now_sec) noexcept;
    static void resetDatalinkMsg(datalink_msg& msg) noexcept;
    static void prepareDatalinkMsg(datalink_msg& msg, ObjectID sender_id,
                                   std::string_view csv) noexcept;
    void recordCapturedFrame(std::deque<CapturedFrame>& q, ObjectID node_id,
                             TxChannel ch, ObjectID sender_id, std::string_view csv);
    void clearCapturedFrames() noexcept;
    void* findMovingObjectInBox(ObjectID id, double x, double z,
                                double y_min, double y_max,
                                double xz_half_extent_m,
                                bool* out_confirmed_dead = nullptr) const noexcept;
    void* findClosestMovingObjectInBox(double x, double z,
                                       double y_min, double y_max,
                                       double xz_half_extent_m) const noexcept;
    bool initUnitLink(BridgeNode& node, void* moving_obj) noexcept;
    void destroyUnitLink(BridgeNode& node) noexcept;
    void* resolveNodeObject(const BridgeNode& node) const noexcept;
    bool createOwnedTerminal(TerminalHandle& out, void* moving_obj, DatalinkTypes dl_type,
                             double freq_hz, double bandwidth_hz, ObjectID node_id,
                             TxChannel channel, void* thunk_fn) noexcept;
    bool tryBorrowTerminal(TerminalHandle& out, void* moving_obj, ObjectID node_id,
                           DatalinkTypes dl_type, TxChannel channel, void* thunk_fn) noexcept;
    void resolveGetDatalinkTerminalSlot() noexcept;
    void installMail0x13C9Hook() noexcept;
    void restoreMail0x13C9Hook() noexcept;
    void pruneRecentRxDedup(double now_sec) noexcept;
    bool hasRecentRxDedup(ObjectID node_id, TxChannel channel, ObjectID sender_id,
                          std::string_view csv, double now_sec) noexcept;
    void recordRecentRxDedup(ObjectID node_id, TxChannel channel, ObjectID sender_id,
                             std::string_view csv, double now_sec);
    void dispatchInboundMessage(ObjectID node_id, TxChannel channel, ObjectID sender_id,
                                std::string_view csv);
    void deliverFromMail0x13C9(ObjectID recipient_id, unsigned char dl_type,
                               const datalink_msg& msg);
    static void __fastcall onMail0x13C9Thunk(ObjectID recipient_id, unsigned char dl_type,
                                             const datalink_msg& msg);
    void destroyTerminal(TerminalHandle& term) noexcept;
    std::optional<std::size_t> allocSlot() noexcept;
    void releaseSlot(std::size_t slot) noexcept;
    bool attachNode(const TaggedBacnUnit& unit);
    void detachNode(ObjectID object_id) noexcept;
    void detachAllNodes() noexcept;
    void updateNodeKinematics(BridgeNode& node, void* moving_obj, double now_sec);
    void cacheEntityFromPointer(void* moving_obj, ObjectID id, int coalition,
                                double now_sec, std::optional<TxChannel> channel);
    static bool passesHorizonCheck(double x1, double y1, double z1,
                                   double x2, double y2, double z2) noexcept;
    static void __fastcall onLink16ReceiveThunk(void* self, const datalink_msg& msg);
    static void __fastcall onSadlReceiveThunk(void* self, const datalink_msg& msg);
    void handleReceive(const void* comm, TxChannel channel, const datalink_msg& msg);

    BridgeConfig cfg_{};
    DcsCodecAdapter codec_{};
    BridgeCore core_;
    EngineBindings api_{};

    bool mission_active_ = false;
    bool is_multiplayer_ = false;
    bool codec_ready_ = false;
    bool fallback_scan_done_ = false;
    bool has_last_step_time_ = false;
    double last_step_time_ = 0.0;
    bool has_model_time_ = false;
    double current_model_time_ = 0.0;
    bool has_last_stats_log_ = false;
    double last_stats_log_time_ = 0.0;
    BridgeStats last_logged_stats_{};

    bool mail_hook_installed_ = false;
    bool mail_hook_failed_ = false;
    void* mail_0x13c9_handler_ = nullptr;
    Mail0x13C9CallbackFn orig_mail_0x13c9_fn_ = nullptr;

    std::uint32_t slot_used_mask_ = 0u;
    ObjectID last_resolved_sender_id_ = 0u;
    std::unordered_map<ObjectID, BridgeNode> nodes_;
    std::unordered_map<ObjectID, EntityInfo> mission_entities_;
    std::unordered_map<ObjectID, CachedEntity> entity_cache_;
    std::deque<CapturedFrame> captured_rx_;
    std::deque<CapturedFrame> captured_tx_;
    std::deque<RecentRxEntry> recent_rx_dedup_;
    datalink_msg scratch_tx_msg_{};
    datalink_msg scratch_rx_msg_{};
};

}  // namespace dcs_bridge
