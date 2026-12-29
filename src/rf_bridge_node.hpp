#pragma once

#include "bridge_config.hpp"
#include "bridge_core.hpp"
#include "bridge_types.hpp"

#include "dcs_sdk_abi.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dcs_bridge {

void notifyProcessTerminating() noexcept;
bool isProcessTerminating() noexcept;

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
    void updateMissionEntities(const std::vector<EntityInfo>& upserts,
                               const std::vector<std::uint32_t>& removes);
    void runOneTimeSpFallbackScan();
    void step();
    void configure(const BridgeConfig& cfg);

    const BridgeConfig& config() const noexcept;
    const BridgeStats& stats() const noexcept;

    bool debugInject(ObjectID node_object_id, TxChannel channel,
                     ObjectID sender_object_id, std::string_view raw_csv,
                     bool is_tx, std::string& out_error);
    std::vector<CapturedFrame> debugDrainCaptured(bool is_tx);
    std::vector<DebugNodeInfo> debugGetNodes() const;

    std::optional<EntityInfo> lookupSender(std::uint32_t object_id, double lat_deg,
                                           double lon_deg) override;
    std::uint32_t lookupTargetObjectNear(int friendly_coalition, double lat_deg,
                                         double lon_deg, double alt_ft) override;
    void send(std::uint32_t node_object_id, const TxEnvelope& env) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace dcs_bridge
