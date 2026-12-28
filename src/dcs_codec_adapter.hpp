#pragma once

#include "datalink_codec.hpp"

#include "dcs_sdk_abi.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace dcs_bridge {

void dcsLog(std::string_view message) noexcept;
bool hasBufferedDcsLogs() noexcept;
std::vector<std::string> drainDcsLogs();

class DcsCodecAdapter : public IDatalinkCodec {
public:
    using LogFn = void (*)(std::string_view);

    DcsCodecAdapter() noexcept = default;
    ~DcsCodecAdapter() override = default;

    void setLogSink(LogFn fn) noexcept;
    void refreshModuleHandles() noexcept;
    bool runCodecSelfTest(std::string& out_report);
    bool selfTestPassed() const noexcept { return self_test_passed_; }

    DecodedLink16 decodeLink16(std::string_view csv, std::uint32_t sender_id) override;
    DecodedSadl decodeSadl(std::string_view csv, std::uint32_t sender_id) override;

    std::string encodeSadlAirPpli(const AirPpli& ppli) override;
    std::string encodeSadlGroundPpli(const GroundMarker& marker) override;
    std::string encodeSadlAirTrack(const AirTrack& trk) override;
    std::string encodeSadlMiniSpi(const MiniSpi& spi) override;

    std::string encodeL16AirPpli(const AirPpli& ppli) override;
    std::string encodeL16AirTrack(const AirTrack& trk, std::uint32_t track_tn5,
                                  int air_specific_type) override;
    std::string encodeL16PlatformStatus(const PlatformStatus& status) override;
    std::string encodeL16TargetSorting(const TargetSorting& sorting) override;

private:
    struct SadlFieldMap {
        bool valid = false;
        int col_count = 0;
        int src_tn = -1;
        int track_tn = -1;
        int identity = -1;
        int platform = -1;
        int lat = -1;
        int lon = -1;
        int alt = -1;
        int course = -1;
        int speed = -1;
        int callsign = -1;
    };

    void assignEdString(ed::string& dst, std::string_view value) noexcept;
    void resetEdString(ed::string& dst) noexcept;
    void ensureScratchFresh() noexcept;
    void emitLog(std::string_view message) const noexcept;

    LogFn log_sink_ = nullptr;
    HMODULE cached_edcore_ = nullptr;
    HMODULE cached_wradio_ = nullptr;
    bool self_test_passed_ = false;
    bool logged_first_j16_ = false;
    bool logged_first_j23_ = false;
    bool logged_first_j54_ = false;
    bool logged_first_j60_ = false;
    bool logged_first_j91_ = false;
    bool logged_first_sadl_j2_2_ = false;
    bool logged_first_sadl_k05_01_ = false;
    bool logged_first_sadl_j12_6_ = false;

    SadlFieldMap j2_2_map_{};
    SadlFieldMap j3_2_map_{};
    SadlFieldMap j3_5_map_{};
    SadlFieldMap k05_01_map_{};
    SadlFieldMap j12_0_map_{};
    SadlFieldMap j12_6_map_{};

    // Reused ed::string buffers prevent leaking edCore-allocated heap buffers,
    // because dcs_sdk_abi.hpp's ed::string destructor is intentionally a no-op.
    ed::string scratch_in_{};
    ed::string scratch_out_{};
    ed::string scratch_arg0_{};
    ed::string scratch_arg1_{};
    ed::string scratch_arg2_{};
};

}  // namespace dcs_bridge
