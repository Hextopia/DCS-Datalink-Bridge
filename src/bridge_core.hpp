#pragma once

#include "bridge_config.hpp"
#include "bridge_types.hpp"
#include "datalink_codec.hpp"
#include "octal_mapper.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace dcs_bridge {

class IEntityLookup {
public:
    virtual ~IEntityLookup() = default;
    virtual std::optional<EntityInfo> lookupSender(std::uint32_t object_id, double lat_deg,
                                                   double lon_deg) = 0;
    virtual std::uint32_t lookupTargetObjectNear(int /*friendly_coalition*/,
                                                 double /*lat_deg*/,
                                                 double /*lon_deg*/,
                                                 double /*alt_ft*/) {
        return 0u;
    }
};

class ITxSink {
public:
    virtual ~ITxSink() = default;
    virtual void send(std::uint32_t node_object_id, const TxEnvelope& env) = 0;
};

struct NodeDescriptor {
    std::uint32_t object_id = 0;
    int coalition = 0;
    bool is_air = false;
    std::size_t slot = 0;
    std::string callsign;
    double lat_deg = 0.0;
    double lon_deg = 0.0;
    double alt_ft = 0.0;
    double course_deg = 0.0;
    double speed_kt = 0.0;
    bool l16_owned = true;
};

class BridgeCore {
public:
    using LogFn = std::function<void(std::string_view)>;

    BridgeCore(BridgeConfig cfg, IDatalinkCodec& codec, IEntityLookup& entities, ITxSink& sink);
    ~BridgeCore();

    BridgeCore(const BridgeCore&) = delete;
    BridgeCore& operator=(const BridgeCore&) = delete;

    void reset();
    void configure(const BridgeConfig& cfg);
    void setDiagnosticLogger(LogFn fn);
    void setRuntimeTelemetry(std::uint32_t active_players, std::uint64_t last_step_us) noexcept;
    void recordDeadUnitDrop() noexcept;
    void recordDedupedMultiBacn() noexcept;
    void addOrUpdateNode(const NodeDescriptor& desc);
    void removeNode(std::uint32_t object_id);
    void onLink16Message(std::uint32_t node_object_id, std::uint32_t sender_id,
                         std::string_view csv, double now_sec);
    void onSadlMessage(std::uint32_t node_object_id, std::uint32_t sender_id,
                       std::string_view csv, double now_sec);
    void step(double now_sec);
    const BridgeStats& stats() const noexcept;
    int currentLoadTier() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace dcs_bridge
