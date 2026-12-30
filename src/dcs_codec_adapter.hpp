#pragma once
#include "datalink_codec.hpp"
#include "dcs_sdk_abi.hpp"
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
    DcsCodecAdapter() noexcept = default;
    ~DcsCodecAdapter() override = default;
    void refreshModuleHandles() noexcept;
    bool runCodecSelfTest(std::string& out_report);
    void assignEdString(ed::string& dst, std::string_view value) noexcept;
    DecodedLink16 decodeLink16(std::string_view csv, std::uint32_t sender_id) override;
    DecodedSadl decodeSadl(std::string_view csv, std::uint32_t sender_id) override;
    std::string encodeSadlAirPpli(const AirPpli& ppli) override;
    std::string encodeSadlGroundPpli(const GroundMarker& marker) override;
    std::string encodeSadlAirTrack(const AirTrack& trk) override;
    std::string encodeSadlMiniSpi(const MiniSpi& spi) override;
    std::string encodeL16AirPpli(const AirPpli& ppli) override;
private:
    using EdFormatFn = ed::string*(__cdecl*)(ed::string*, const char*, ...);
    bool prepSadlPack(std::string_view tn4) noexcept;
    HMODULE cached_edcore_ = nullptr, cached_wradio_ = nullptr;
    EdFormatFn ed_format_fn_ = nullptr;
    bool self_test_passed_ = false;
    // Reused buffers avoid leaking edCore-allocated heap strings (no-op ed::string dtor).
    ed::string scratch_in_{}, scratch_out_{}, scratch_arg0_{}, scratch_arg1_{};
};
}  // namespace dcs_bridge
