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

    void assignEdString(ed::string& dst, std::string_view value) noexcept;
    void resetEdString(ed::string& dst) noexcept;

    DecodedLink16 decodeLink16(std::string_view csv, std::uint32_t sender_id) override;
    DecodedSadl decodeSadl(std::string_view csv, std::uint32_t sender_id) override;

    std::string encodeSadlAirPpli(const AirPpli& ppli) override;
    std::string encodeSadlGroundPpli(const GroundMarker& marker) override;
    std::string encodeSadlAirTrack(const AirTrack& trk) override;
    std::string encodeSadlMiniSpi(const MiniSpi& spi) override;
    std::string encodeL16AirPpli(const AirPpli& ppli) override;

private:
    using EdFormatFn = ed::string*(__cdecl*)(ed::string*, const char*, ...);

    enum SadlMsg : std::size_t {
        kSadlJ2_2 = 0,
        kSadlJ3_2 = 1,
        kSadlK05_01 = 2,
        kSadlJ12_6 = 3,
        kSadlJ3_5 = 4,
        kSadlJ12_0 = 5,
        kSadlMsgCount = 6,
    };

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

    void emitLog(std::string_view message) const noexcept;
    template <typename... Args>
    void logFirstOnce(std::uint16_t bit, const char* fmt, Args... args) noexcept;

    LogFn log_sink_ = nullptr;
    HMODULE cached_edcore_ = nullptr;
    HMODULE cached_wradio_ = nullptr;
    EdFormatFn ed_format_fn_ = nullptr;
    bool self_test_passed_ = false;
    std::uint16_t logged_first_mask_ = 0u;
    std::array<SadlFieldMap, kSadlMsgCount> sadl_maps_{};

    // Reused ed::string buffers prevent leaking edCore-allocated heap buffers,
    // because dcs_sdk_abi.hpp's ed::string destructor is intentionally a no-op.
    ed::string scratch_in_{};
    ed::string scratch_out_{};
    ed::string scratch_arg0_{};
    ed::string scratch_arg1_{};
};

}  // namespace dcs_bridge
