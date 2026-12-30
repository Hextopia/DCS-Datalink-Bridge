#include "dcs_codec_adapter.hpp"
#include "csv_utils.hpp"
#include "octal_mapper.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <deque>
#include <mutex>
#include <span>
class SADL_msgsPacker {
public:
    DCS_DLLIMPORT static int packAirPPLI(const ed::string& src_tn, int plat, double alt_ft,
                                         double lat_deg, double lon_deg, double crs_deg,
                                         double spd_kt, const ed::string& cs, ed::string& out_csv);
    // arg3=platform (col 9), arg4=specific_type (col 10), arg5=identity (col 8).
    DCS_DLLIMPORT static int packAirTrack(const ed::string& s, const ed::string& t, int plat,
                                          int spec, int ident, double alt, double lat, double lon,
                                          double crs, double spd, ed::string& out);
    DCS_DLLIMPORT static int packGroundPPLI(const ed::string& s, int plat, double alt, double lat,
                                            double lon, double crs, double spd, ed::string& out);
    DCS_DLLIMPORT static int packMiniSPI(const ed::string& s, int p1, int p2, int p3, int p4,
                                         double lat, double lon, double alt, ed::string& out);
};
namespace dcs_bridge {
namespace {
constexpr std::size_t kMaxLogChars = 450u, kMaxBufferedDcsLogs = 256u;
constexpr double kGeoTolDeg = 0.01, kAltTolFt = 30.0, kCrsTolDeg = 1.5, kSpdTolKt = 2.0;
struct SadlCols { int src, trk, id, plat, lat, lon, alt, crs, spd, cs; };
// Verified DCS 2.9 SADL column indices.
constexpr SadlCols kColsJ2_2{1, -1, -1, 24, 17, 18, 15, 19, 20, 28};
constexpr SadlCols kColsJ3_2{1, 2, 8, 9, 4, 5, 3, 6, 7, -1};
constexpr SadlCols kColsK05_01{1, -1, -1, 7, 3, 4, 2, 5, 6, -1};
constexpr SadlCols kColsJ12_6{1, -1, -1, -1, 5, 6, 8, -1, -1, -1};
constexpr SadlCols kColsJ3_5{1, 2, 9, 10, 5, 6, 4, -1, -1, -1};
constexpr SadlCols kColsJ12_0{1, 2, -1, -1, 6, 7, 11, -1, -1, -1};
constexpr int kJ12_6ActionCol = 2, kJ12_6AltFallbackCol = 7;
std::mutex g_log_mutex;
std::deque<std::string> g_log_queue;
std::atomic<bool> g_has_buffered_logs{false};
void resetEdString(ed::string& dst) noexcept {
    std::memset(&dst, 0, sizeof(ed::string));
    dst.storage.sso_buf[0] = '\0';
    dst.length = 0u;
    dst.capacity = 15u;
}
void clearEdString(ed::string& dst) noexcept {
    char* buf = (dst.capacity <= 15u) ? dst.storage.sso_buf : dst.storage.heap_ptr;
    if (buf) {
        buf[0] = '\0';
        dst.length = 0u;
    } else { resetEdString(dst); }
}
void populateL16Callsign(TADIL_J::DataAirPPLI& out, std::string_view raw) {
    const std::string clean = sanitizeCallsign(raw);
    std::memset(out.callsign, 0, sizeof(out.callsign));
    out.callsign_number = 0;
    out.field139 = 0u;
    const std::size_t n = std::min(clean.size(), sizeof(out.callsign) - 1u);
    if (n) std::memcpy(out.callsign, clean.data(), n);
    out.callsign_length = static_cast<std::uint64_t>(n);
}
std::string extractL16Callsign(const TADIL_J::DataAirPPLI& ppli) {
    const std::size_t cap = std::min<std::size_t>(
        static_cast<std::size_t>(ppli.callsign_length), sizeof(ppli.callsign));
    const void* nul = std::memchr(ppli.callsign, '\0', cap);
    const std::size_t len = nul ? static_cast<std::size_t>(
        static_cast<const char*>(nul) - ppli.callsign) : cap;
    return sanitizeCallsign(std::string_view(ppli.callsign, len));
}
bool nearGeo(double lat1, double lon1, double alt1, double lat2, double lon2, double alt2) noexcept {
    return nearValue(lat1, lat2, kGeoTolDeg) && nearValue(lon1, lon2, kGeoTolDeg) &&
           nearValue(alt1, alt2, kAltTolFt);
}
}  // namespace
void dcsLog(std::string_view message) noexcept {
    if (message.empty()) return;
    try {
        std::lock_guard<std::mutex> lock(g_log_mutex);
        for (std::size_t off = 0u; off < message.size();) {
            const std::size_t len = std::min(message.size() - off, kMaxLogChars);
            while (g_log_queue.size() >= kMaxBufferedDcsLogs) g_log_queue.pop_front();
            g_log_queue.emplace_back(message.substr(off, len));
            off += len;
        }
        g_has_buffered_logs.store(!g_log_queue.empty(), std::memory_order_release);
    } catch (...) {}
}
bool hasBufferedDcsLogs() noexcept { return g_has_buffered_logs.load(std::memory_order_acquire); }
std::vector<std::string> drainDcsLogs() {
    if (!hasBufferedDcsLogs()) return {};
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lock(g_log_mutex);
    out.reserve(g_log_queue.size());
    for (; !g_log_queue.empty(); g_log_queue.pop_front()) out.push_back(std::move(g_log_queue.front()));
    g_has_buffered_logs.store(false, std::memory_order_release);
    return out;
}
void DcsCodecAdapter::refreshModuleHandles() noexcept {
    HMODULE edcore = GetModuleHandleW(L"edCore.dll");
    HMODULE wradio = GetModuleHandleW(L"wRadio.dll");
    if (edcore != cached_edcore_) {
        resetEdString(scratch_in_);
        resetEdString(scratch_out_);
        resetEdString(scratch_arg0_);
        resetEdString(scratch_arg1_);
        cached_edcore_ = edcore;
        ed_format_fn_ = edcore ? reinterpret_cast<EdFormatFn>(GetProcAddress(
            edcore, "?format@?$basic_string@D@ed@@QEAAAEAV12@PEBDZZ")) : nullptr;
    }
    if (wradio != cached_wradio_) { cached_wradio_ = wradio; self_test_passed_ = false; }
}
void DcsCodecAdapter::assignEdString(ed::string& dst, std::string_view value) noexcept {
    if (!cached_edcore_) refreshModuleHandles();
    if (value.size() <= dst.capacity) {
        char* buf = (dst.capacity <= 15u) ? dst.storage.sso_buf : dst.storage.heap_ptr;
        if (buf) {
            if (!value.empty()) std::memcpy(buf, value.data(), value.size());
            buf[value.size()] = '\0';
            dst.length = value.size();
            return;
        }
    }
    if (ed_format_fn_) {
        ed_format_fn_(&dst, "%.*s", static_cast<int>(value.size()), value.data());
        return;
    }
    resetEdString(dst);
}
bool DcsCodecAdapter::prepSadlPack(std::string_view tn4) noexcept {
    if (!self_test_passed_ || !parseOctal(tn4, 4u).has_value()) return false;
    assignEdString(scratch_arg0_, tn4);
    clearEdString(scratch_out_);
    return true;
}
bool DcsCodecAdapter::runCodecSelfTest(std::string& out_report) {
    refreshModuleHandles();
    self_test_passed_ = false;
    if (!cached_edcore_ || !cached_wradio_) {
        out_report = "CodecSelfTest FAIL: edCore.dll or wRadio.dll not loaded";
        dcsLog(out_report);
        return false;
    }
    constexpr double kLat = 35.1234, kLon = -115.5678, kAlt = 12345.0, kCrs = 271.5, kSpd = 321.0;
    constexpr ObjectID kObjId = 0x01001234u;
    auto nearKin = [&](double lat, double lon, double alt, double crs, double spd) {
        return nearGeo(lat, lon, alt, kLat, kLon, kAlt) &&
               nearValue(crs, kCrs, kCrsTolDeg) && nearValue(spd, kSpd, kSpdTolKt);
    };
    self_test_passed_ = true;
    const auto j22 = decodeSadl(encodeSadlAirPpli(
        {"7741", kPlatFighter, kLat, kLon, kAlt, kCrs, kSpd, "TST1", 0u, false}), 0u);
    const bool ok_j22 = j22.kind == DecodedSadl::Kind::AirPpli && j22.air_ppli.tn_octal == "7741" &&
        j22.air_ppli.callsign == "TST1" && nearKin(j22.air_ppli.lat_deg, j22.air_ppli.lon_deg,
        j22.air_ppli.alt_ft, j22.air_ppli.course_deg, j22.air_ppli.speed_kt);
    const auto j32 = decodeSadl(encodeSadlAirTrack(
        AirTrack{"7741", "0123", 4, 2, 3, kLat, kLon, kAlt, kCrs, kSpd}), 0u);
    const bool ok_j32 = j32.kind == DecodedSadl::Kind::AirTrack &&
        j32.air_track.sender_tn_octal == "7741" && j32.air_track.track_tn_octal == "0123" &&
        j32.air_track.identity == 4 && j32.air_track.platform == 2 &&
        nearKin(j32.air_track.lat_deg, j32.air_track.lon_deg, j32.air_track.alt_ft,
                j32.air_track.course_deg, j32.air_track.speed_kt);
    const auto k05 = decodeSadl(encodeSadlGroundPpli(
        {"7741", "7741", false, false, false, kPlatTank, kLat, kLon, kAlt, kCrs, kSpd}), 0u);
    const bool ok_k05 = k05.kind == DecodedSadl::Kind::GroundPpli &&
        k05.ground_marker.source_tn_octal4 == "7741" && k05.ground_marker.platform == kPlatTank &&
        nearGeo(k05.ground_marker.lat_deg, k05.ground_marker.lon_deg, k05.ground_marker.alt_ft,
                kLat, kLon, kAlt);
    const auto j126 = decodeSadl(encodeSadlMiniSpi(
        {"7741", kLat, kLon, kAlt, kSadlMiniSpiActionCreate, 1}), 0u);
    const bool ok_j126 = j126.kind == DecodedSadl::Kind::HostileGroundOrSpi &&
        j126.ground_marker.is_spi && !j126.ground_marker.spi_cleared &&
        j126.ground_marker.source_tn_octal4 == "7741" && nearGeo(j126.ground_marker.lat_deg,
        j126.ground_marker.lon_deg, j126.ground_marker.alt_ft, kLat, kLon, kAlt);
    const auto j16 = decodeLink16(encodeL16AirPpli(
        {"12345", kPlatFighter, kLat, kLon, kAlt, kCrs, kSpd, "TST1", kObjId, false}), kObjId);
    const bool ok_j16 = j16.kind == DecodedLink16::Kind::Ppli && j16.ppli.tn_octal == "12345" &&
        j16.ppli.callsign == "TST1" && j16.ppli.object_id == kObjId &&
        nearKin(j16.ppli.lat_deg, j16.ppli.lon_deg, j16.ppli.alt_ft,
                j16.ppli.course_deg, j16.ppli.speed_kt);
    self_test_passed_ = ok_j22 && ok_j32 && ok_k05 && ok_j126 && ok_j16;
    out_report = formatStr("CodecSelfTest %s: J2.2=%d J3.2=%d K05.01=%d J12.6=%d L16.J16=%d",
        self_test_passed_ ? "PASS" : "FAIL - bridging disabled", ok_j22, ok_j32, ok_k05, ok_j126, ok_j16);
    dcsLog(out_report);
    return self_test_passed_;
}
DecodedLink16 DcsCodecAdapter::decodeLink16(std::string_view csv, std::uint32_t sender_id) {
    DecodedLink16 out{};
    if (csv.empty() || !cached_wradio_) return out;
    if (csv.starts_with("TADIL J,23,")) {
        if (auto p = parseTadilJ23(csv)) {
            out.kind = DecodedLink16::Kind::AirTrack;
            out.track = *p;
        }
        return out;
    }
    if (csv.starts_with("TADIL J,54,")) {
        if (auto p = parseTadilJ54(csv)) {
            out.kind = DecodedLink16::Kind::TargetSorting;
            out.sorting = *p;
        }
        return out;
    }
    if (csv.starts_with("TADIL J,60,")) {
        if (auto p = parseTadilJ60(csv)) {
            out.kind = DecodedLink16::Kind::PlatformStatus;
            out.status = *p;
        }
        return out;
    }
    if (!csv.starts_with("TADIL J,16,") && !csv.starts_with("TADIL J,91,")) return out;
    assignEdString(scratch_in_, csv);
    if (!TADIL_J::msgParser::parse(scratch_in_)) return out;
    auto finiteKin = [](const TADIL_J::Kinematics& m) noexcept {
        return std::isfinite(m.latitude_deg) && std::isfinite(m.longitude_deg) &&
               std::isfinite(m.altitude_ft) && std::isfinite(m.course_deg) &&
               std::isfinite(m.speed_knots);
    };
    const int kind = TADIL_J::msgParser::getInt(static_cast<TADIL_J::DataElement>(1));
    if (kind == 16) {
        TADIL_J::DataAirPPLI ppli{};
        if (TADIL_J::msgPacker::unpackAirPPLI(ppli) <= 0 || !finiteKin(ppli.motion)) return out;
        const auto oct15 = l16Tn19ToOctal15(ppli.track_number);
        if (!oct15) return out;
        out.kind = DecodedLink16::Kind::Ppli;
        out.ppli = {formatOctal5(*oct15), kPlatFighter, ppli.motion.latitude_deg,
                    ppli.motion.longitude_deg, ppli.motion.altitude_ft, ppli.motion.course_deg,
                    ppli.motion.speed_knots, extractL16Callsign(ppli),
                    ppli.motion.object_id ? ppli.motion.object_id : sender_id, ppli.field6};
        return out;
    }
    if (kind != 91) return out;
    clearEdString(scratch_arg0_);
    clearEdString(scratch_out_);
    if (TADIL_J::msgPacker::unpackFreeText(scratch_arg0_) <= 0 ||
        static_cast<int>(TADIL_J::parseExtensionMessage(scratch_arg0_, scratch_out_)) != 0) {
        return out;
    }
    const std::string_view body(scratch_out_.c_str() ? scratch_out_.c_str() : "", scratch_out_.size());
    std::array<double, 11> values{};
    // Mandatory crash guard: extract_FighterToFighterAirTrack has no error return.
    if (!validateJ91Ext0Csv(body, values)) return out;
    TADIL_J::DataAirTrack data{};
    TADIL_J::extract_FighterToFighterAirTrack(scratch_out_, data);
    if (!finiteKin(data.motion)) return out;
    std::uint64_t raw_tn = 0u;
    std::int32_t raw_ident = 0, raw_spec = 0;
    std::memcpy(&raw_tn, data.trailing, sizeof(raw_tn));
    std::memcpy(&raw_ident, data.trailing + 8u, sizeof(raw_ident));
    std::memcpy(&raw_spec, data.trailing + 20u, sizeof(raw_spec));
    out.kind = DecodedLink16::Kind::AirTrack;
    auto& tr = out.track;
    tr.is_j91_fighter_donor = tr.has_j91_fields = true;
    tr.j91_fields = values;
    if (const auto oct15 = l16Tn19ToOctal15(raw_tn)) tr.track_tn_octal = formatOctal5(*oct15);
    tr.identity = (raw_ident >= kIdentUnknown && raw_ident <= kIdentHostile) ? raw_ident : kIdentUnknown;
    tr.air_specific_type = (raw_spec > 0 && raw_spec != 4093) ? raw_spec : 0;
    tr.platform = mapAirSpecificTypeToSadlPlatform(tr.air_specific_type);
    tr.lat_deg = data.motion.latitude_deg;
    tr.lon_deg = data.motion.longitude_deg;
    tr.alt_ft = data.motion.altitude_ft;
    tr.course_deg = data.motion.course_deg;
    tr.speed_kt = data.motion.speed_knots;
    tr.object_id = data.motion.object_id;
    return out;
}
DecodedSadl DcsCodecAdapter::decodeSadl(std::string_view csv, std::uint32_t sender_id) {
    DecodedSadl out{};
    if (csv.empty() || !cached_wradio_) return out;
    if (!csv.starts_with("J2.2,") && !csv.starts_with("J3.2,") && !csv.starts_with("K05.01,") &&
        !csv.starts_with("J12.6,") && !csv.starts_with("J3.5,") && !csv.starts_with("J12.0,")) {
        return out;
    }
    std::array<std::string_view, kMaxCsvScanCols> col_buf{};
    const std::size_t col_count = splitCsvStack(csv, col_buf);
    if (!col_count) return out;
    const std::span<const std::string_view> cols(col_buf.data(), col_count);
    const std::string_view tag = cols[0];
    std::string_view src;
    double lat = 0.0, lon = 0.0, alt = 0.0, crs = 0.0, spd = 0.0;
    auto parseKin = [&](const SadlCols& c, bool req_full) {
        src = getCsvCol(cols, c.src);
        if (!isValidSadlId(src) || !parseStrictFiniteDouble(getCsvCol(cols, c.lat), lat) ||
            !parseStrictFiniteDouble(getCsvCol(cols, c.lon), lon)) return false;
        if (req_full) {
            return parseStrictFiniteDouble(getCsvCol(cols, c.alt), alt) &&
                   parseStrictFiniteDouble(getCsvCol(cols, c.crs), crs) &&
                   parseStrictFiniteDouble(getCsvCol(cols, c.spd), spd);
        }
        if (!parseStrictFiniteDouble(getCsvCol(cols, c.alt), alt)) alt = 0.0;
        return true;
    };
    if (tag == "J2.2") {
        if (!parseKin(kColsJ2_2, true)) return out;
        int plat = kPlatAttack;
        (void)parseStrictIntegral(getCsvCol(cols, kColsJ2_2.plat), plat);
        out.kind = DecodedSadl::Kind::AirPpli;
        out.air_ppli = {std::string(src), plat, lat, lon, alt, crs, spd,
                        sanitizeCallsignWithFallback(getCsvCol(cols, kColsJ2_2.cs), "A10"),
                        sender_id, false};
        return out;
    }
    if (tag == "J3.2") {
        if (!parseKin(kColsJ3_2, true)) return out;
        const std::string_view trk = getCsvCol(cols, kColsJ3_2.trk);
        if (!isValidSadlId(trk)) return out;
        int ident = kIdentUnknown, plat = kPlatUnknown;
        (void)parseStrictIntegral(getCsvCol(cols, kColsJ3_2.id), ident);
        (void)parseStrictIntegral(getCsvCol(cols, kColsJ3_2.plat), plat);
        out.kind = DecodedSadl::Kind::AirTrack;
        out.air_track = {std::string(src), std::string(trk), ident, plat, 0, lat, lon, alt, crs, spd};
        return out;
    }
    if (tag == "K05.01") {
        if (!parseKin(kColsK05_01, true)) return out;
        int plat = kPlatTank;
        (void)parseStrictIntegral(getCsvCol(cols, kColsK05_01.plat), plat);
        out.kind = DecodedSadl::Kind::GroundPpli;
        out.ground_marker = {std::string(src), std::string(src), false, false, false,
                             plat, lat, lon, alt, crs, spd};
        return out;
    }
    if (tag == "J12.6") {
        src = getCsvCol(cols, kColsJ12_6.src);
        if (!isValidSadlId(src)) return out;
        const std::string_view act = getCsvCol(cols, kJ12_6ActionCol);
        // Live DCS 2.9.34 Cockpit_A10C.dll J12.6 col 2: 4=start, 10=update, 5=cancel (0=legacy).
        out.kind = DecodedSadl::Kind::HostileGroundOrSpi;
        if (act == "0" || act == "5") {
            out.ground_marker = {std::string(src), {}, true, true, true};
            return out;
        }
        if (!parseKin(kColsJ12_6, false)) {
            out.kind = DecodedSadl::Kind::None;
            return out;
        }
        if (getCsvCol(cols, kColsJ12_6.alt).empty()) {
            (void)parseStrictFiniteDouble(getCsvCol(cols, kJ12_6AltFallbackCol), alt);
        }
        out.ground_marker = {std::string(src), {}, true, false, true, kPlatUnknown, lat, lon, alt};
        return out;
    }
    const SadlCols& c = (tag == "J3.5") ? kColsJ3_5 : kColsJ12_0;
    if (!parseKin(c, false)) return out;
    const std::string_view trk = getCsvCol(cols, c.trk);
    int plat = kPlatUnknown;
    if (c.plat > 0) (void)parseStrictIntegral(getCsvCol(cols, c.plat), plat);
    out.kind = DecodedSadl::Kind::HostileGroundOrSpi;
    out.ground_marker = {std::string(src), isValidSadlId(trk) ? std::string(trk) : std::string{},
                         true, false, false, plat, lat, lon, alt};
    return out;
}
std::string DcsCodecAdapter::encodeSadlAirPpli(const AirPpli& p) {
    if (!prepSadlPack(p.tn_octal)) return {};
    assignEdString(scratch_arg1_, sanitizeCallsign(p.callsign));
    return (SADL_msgsPacker::packAirPPLI(scratch_arg0_, p.platform, p.alt_ft, p.lat_deg, p.lon_deg,
                                         p.course_deg, p.speed_kt, scratch_arg1_, scratch_out_) > 0)
               ? edToStd(scratch_out_) : std::string{};
}
std::string DcsCodecAdapter::encodeSadlGroundPpli(const GroundMarker& m) {
    if (!prepSadlPack(m.source_tn_octal4)) return {};
    return (SADL_msgsPacker::packGroundPPLI(scratch_arg0_, m.platform, m.alt_ft, m.lat_deg, m.lon_deg,
                                            m.course_deg, m.speed_kt, scratch_out_) > 0)
               ? edToStd(scratch_out_) : std::string{};
}
std::string DcsCodecAdapter::encodeSadlAirTrack(const AirTrack& t) {
    if (!parseOctal(t.track_tn_octal, 4u).has_value() || !prepSadlPack(t.sender_tn_octal)) return {};
    const int spec = (t.air_specific_type > 0 && t.air_specific_type != 4093) ? t.air_specific_type : 0;
    assignEdString(scratch_arg1_, t.track_tn_octal);
    return (SADL_msgsPacker::packAirTrack(scratch_arg0_, scratch_arg1_, t.platform, spec, t.identity,
                                          t.alt_ft, t.lat_deg, t.lon_deg, t.course_deg, t.speed_kt,
                                          scratch_out_) > 0) ? edToStd(scratch_out_) : std::string{};
}
std::string DcsCodecAdapter::encodeSadlMiniSpi(const MiniSpi& s) {
    if (!prepSadlPack(s.fighter_sadl_tn_octal4)) return {};
    const double alt = (s.action == kSadlMiniSpiActionCancel) ? 0.0 : s.alt_ft;
    return (SADL_msgsPacker::packMiniSPI(scratch_arg0_, s.action, kSadlMiniSpiEnvLand, s.target_index,
                                         0, s.lat_deg, s.lon_deg, alt, scratch_out_) > 0)
               ? edToStd(scratch_out_) : std::string{};
}
std::string DcsCodecAdapter::encodeL16AirPpli(const AirPpli& p) {
    if (!self_test_passed_) return {};
    const auto stn = parseOctal(p.tn_octal, 5u);
    if (!stn) return {};
    TADIL_J::DataAirPPLI data{};
    data.motion = {p.alt_ft, p.lat_deg, p.lon_deg, p.course_deg, p.speed_kt, p.object_id, 0u};
    populateL16Callsign(data, p.callsign);
    data.track_number = static_cast<std::uint64_t>(octal15ToL16Tn19(*stn));
    data.field6 = p.is_c2;
    clearEdString(scratch_out_);
    return (TADIL_J::msgPacker::packAirPPLI(data, scratch_out_) > 0) ? edToStd(scratch_out_)
                                                                     : std::string{};
}
}  // namespace dcs_bridge
