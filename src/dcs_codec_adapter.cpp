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
#include <string>
#include <vector>

class SADL_msgsPacker {
public:
    DCS_DLLIMPORT static int packAirPPLI(const ed::string& src_tn, int platform,
                                         double alt_ft, double lat_deg, double lon_deg,
                                         double course_deg, double speed_kt,
                                         const ed::string& callsign, ed::string& out_csv);
    // arg3=platform (col 9), arg4=specific_type (col 10), arg5=identity (col 8).
    DCS_DLLIMPORT static int packAirTrack(const ed::string& src_tn, const ed::string& track_tn,
                                          int platform, int specific_type, int identity,
                                          double alt_ft, double lat_deg, double lon_deg,
                                          double course_deg, double speed_kt, ed::string& out_csv);
    DCS_DLLIMPORT static int packGroundPPLI(const ed::string& src_tn, int platform,
                                            double alt_ft, double lat_deg, double lon_deg,
                                            double course_deg, double speed_kt,
                                            ed::string& out_csv);
    DCS_DLLIMPORT static int packLandTrack(const ed::string& src_tn, const ed::string& track_tn,
                                           int platform, int specific_type, int identity,
                                           double alt_ft, double lat_deg, double lon_deg,
                                           double course_deg, double speed_kt, ed::string& out_csv);
    DCS_DLLIMPORT static int packMissionAssignment(const ed::string& src_tn,
                                                   const ed::string& dst_tn,
                                                   double lat_deg, double lon_deg, double alt_ft,
                                                   double course_deg, double speed_kt,
                                                   int mode, ed::string& out_csv);
    DCS_DLLIMPORT static int packMiniSPI(const ed::string& src_tn, int p1, int p2, int p3, int p4,
                                         double lat_deg, double lon_deg, double alt_ft,
                                         ed::string& out_csv);
};

class SADL_msgsParser {
public:
    DCS_DLLIMPORT static bool parse(const ed::string& csv);
    DCS_DLLIMPORT static const ed::string& getStr(int idx);
    DCS_DLLIMPORT static const double getDbl(int idx);
    DCS_DLLIMPORT static const bool fieldIsNS(int idx);

#define DECLARE_SADL_SUBPARSER(Name)                 \
    class Name {                                     \
    public:                                          \
        DCS_DLLIMPORT static int getIdx(int elem);   \
        DCS_DLLIMPORT static int getLastIdx();       \
    }
    DECLARE_SADL_SUBPARSER(J2_2);
    DECLARE_SADL_SUBPARSER(J3_2);
    DECLARE_SADL_SUBPARSER(J3_5);
    DECLARE_SADL_SUBPARSER(J12_0);
    DECLARE_SADL_SUBPARSER(J12_6);
    DECLARE_SADL_SUBPARSER(K05_01);
#undef DECLARE_SADL_SUBPARSER
};

namespace dcs_bridge {
namespace {

constexpr std::size_t kMaxLogChars = 450u;
constexpr std::size_t kMaxBufferedDcsLogs = 256u;
constexpr int kMaxSadlScanCols = static_cast<int>(kMaxCsvScanCols);
constexpr double kGeoToleranceDeg = 0.01;
constexpr double kAltToleranceFt = 30.0;
constexpr double kCourseToleranceDeg = 1.5;
constexpr double kSpeedToleranceKt = 2.0;

constexpr double kSentinelLat = 35.1234;
constexpr double kSentinelLon = -115.5678;
constexpr double kSentinelAltFt = 12345.0;
constexpr double kSentinelCourseDeg = 271.5;
constexpr double kSentinelSpeedKt = 321.0;
constexpr const char* kSentinelSrcTn = "7741";
constexpr const char* kSentinelTrkTn = "0123";
constexpr const char* kSentinelCallsign = "TST1";
constexpr int kSentinelTrackPlat = 2;
constexpr int kSentinelTrackSpec = 3;
constexpr int kSentinelTrackIdent = 4;
constexpr ObjectID kSentinelObjectId = 0x01001234u;
constexpr std::uint32_t kSentinelL16Oct15 = 012345u;
constexpr const char* kSentinelJ23Csv =
    "TADIL J,23,114689,12345,6,35.123400,-115.567800,271.5,321.0,1,7,259,16777216";

constexpr std::uint16_t kLogBitJ16 = 1u << 0;
constexpr std::uint16_t kLogBitJ23 = 1u << 1;
constexpr std::uint16_t kLogBitJ54 = 1u << 2;
constexpr std::uint16_t kLogBitJ60 = 1u << 3;
constexpr std::uint16_t kLogBitJ91 = 1u << 4;
constexpr std::uint16_t kLogBitSadlJ2_2 = 1u << 5;
constexpr std::uint16_t kLogBitSadlK05_01 = 1u << 6;
constexpr std::uint16_t kLogBitSadlJ12_6 = 1u << 7;

std::mutex g_log_mutex;
std::deque<std::string> g_log_queue;
std::atomic<bool> g_has_buffered_logs{false};

template <typename Pred>
int findColIf(std::span<const std::string_view> cols, Pred&& pred,
              std::initializer_list<int> skip = {}) noexcept {
    for (int i = 1; i < static_cast<int>(cols.size()); ++i) {
        bool skipped = false;
        for (int s : skip) {
            if (i == s) {
                skipped = true;
                break;
            }
        }
        if (!skipped && pred(cols[static_cast<std::size_t>(i)])) {
            return i;
        }
    }
    return -1;
}

int findStringCol(std::span<const std::string_view> cols, std::string_view expected,
                  int skip_idx = -1) noexcept {
    return findColIf(cols, [expected](std::string_view col) { return col == expected; },
                     {skip_idx});
}

int findNumericCol(std::span<const std::string_view> cols, double expected, double tol,
                   std::initializer_list<int> skip = {}) noexcept {
    return findColIf(cols, [expected, tol](std::string_view col) {
        double val = 0.0;
        return parseStrictFiniteDouble(col, val) && nearValue(val, expected, tol);
    }, skip);
}

int findIntCol(std::span<const std::string_view> cols, int expected,
               std::initializer_list<int> skip = {}) noexcept {
    return findColIf(cols, [expected](std::string_view col) {
        int val = 0;
        return parseStrictIntegral(col, val) && val == expected;
    }, skip);
}

bool parseDoubleCol(std::span<const std::string_view> cols, int idx, double& out) noexcept {
    return parseStrictFiniteDouble(getCsvCol(cols, idx), out);
}

bool parseIntCol(std::span<const std::string_view> cols, int idx, int& out) noexcept {
    return parseStrictIntegral(getCsvCol(cols, idx), out);
}

bool verifySadlParserAccessors(std::span<const std::string_view> cols,
                               int (*get_idx)(int), int (*get_last_idx)(),
                               std::string& out_detail) {
    const int num_cols = static_cast<int>(cols.size());
    const int last_idx = std::min(get_last_idx(), kMaxSadlScanCols);
    if (num_cols <= 1 || last_idx < 0) {
        out_detail = "empty_cols_or_last_idx";
        return false;
    }
    int valid_mapped = 0;
    bool geo_hit = false;
    for (int elem = 0; elem <= last_idx; ++elem) {
        const int idx = get_idx(elem);
        if (idx < 0 || idx >= num_cols) {
            continue;
        }
        ++valid_mapped;
        const bool is_ns = SADL_msgsParser::fieldIsNS(idx);
        (void)SADL_msgsParser::getStr(idx);
        const double d = SADL_msgsParser::getDbl(idx);
        if (!is_ns && (nearValue(d, kSentinelLat, kGeoToleranceDeg) ||
                       nearValue(d, kSentinelLon, kGeoToleranceDeg))) {
            geo_hit = true;
        }
    }
    out_detail = formatStr("cols=%d,lastIdx=%d,mapped=%d,parserGeoHit=%d",
                           num_cols, last_idx, valid_mapped, geo_hit ? 1 : 0);
    return valid_mapped > 0;
}

std::string formatHexBytes(const std::byte* data, std::size_t count) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(count * 2u);
    for (std::size_t i = 0u; i < count; ++i) {
        const auto b = static_cast<unsigned char>(data[i]);
        out.push_back(kHex[(b >> 4u) & 0x0Fu]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

void populateL16Callsign(TADIL_J::DataAirPPLI& out, std::string_view raw) {
    const std::string clean = sanitizeCallsign(raw);
    std::memset(out.callsign, 0, sizeof(out.callsign));
    out.callsign_number = 0;
    out.field139 = 0u;
    const std::size_t copy_len = std::min(clean.size(), sizeof(out.callsign) - 1u);
    if (copy_len > 0u) {
        std::memcpy(out.callsign, clean.data(), copy_len);
    }
    out.callsign_length = static_cast<std::uint64_t>(copy_len);
}

std::string extractL16Callsign(const TADIL_J::DataAirPPLI& ppli) {
    const std::size_t max_len = std::min<std::size_t>(
        static_cast<std::size_t>(ppli.callsign_length), sizeof(ppli.callsign));
    const void* nul = std::memchr(ppli.callsign, '\0', max_len);
    const std::size_t len = (nul != nullptr)
                                ? static_cast<std::size_t>(static_cast<const char*>(nul) - ppli.callsign)
                                : max_len;
    return sanitizeCallsign(std::string_view(ppli.callsign, len));
}

bool canEncodeSadlTn4(bool self_test_passed, std::string_view tn4) noexcept {
    return self_test_passed && parseOctal(tn4, 4u).has_value();
}

std::string finishSadlPack(int rc, const ed::string& out) {
    return (rc > 0) ? edToStd(out) : std::string{};
}

bool areFiniteMotion(double lat, double lon, double alt, double crs, double spd) noexcept {
    return std::isfinite(lat) && std::isfinite(lon) && std::isfinite(alt) &&
           std::isfinite(crs) && std::isfinite(spd);
}

struct SadlProbeSpec {
    const char* name;
    bool required;
    bool has_track_tn;
    bool has_callsign;
    bool has_kinematics;
    bool has_ident_plat_spec;
    int expected_platform;
    int (*get_idx)(int);
    int (*get_last_idx)();
};

struct alignas(8) VerifiedDataTargetSorting {
    std::uint64_t sender_track_number;  // +0x00
    std::uint32_t sender_object_id;     // +0x08
    std::uint32_t pad0;                 // +0x0C
    std::uint64_t target_track_number;  // +0x10
    std::uint32_t target_object_id;     // +0x18
    std::int32_t environment;           // +0x1C
    std::uint8_t mode;                  // +0x20
    std::uint8_t pad1[7];               // +0x21
    double latitude_deg;                // +0x28
    double longitude_deg;               // +0x30
    double altitude_ft;                 // +0x38
    double course_deg;                  // +0x40
    double speed_knots;                 // +0x48
    std::int32_t identity;              // +0x50
    std::int32_t specific_type;         // +0x54
};
static_assert(sizeof(VerifiedDataTargetSorting) == 0x58, "DataTargetSorting must be 0x58 bytes");

}  // namespace

void dcsLog(std::string_view message) noexcept {
    if (message.empty()) {
        return;
    }
    try {
        std::size_t offset = 0u;
        std::lock_guard<std::mutex> lock(g_log_mutex);
        while (offset < message.size()) {
            const std::size_t chunk_len = std::min(message.size() - offset, kMaxLogChars);
            while (g_log_queue.size() >= kMaxBufferedDcsLogs) {
                g_log_queue.pop_front();
            }
            g_log_queue.emplace_back(message.substr(offset, chunk_len));
            offset += chunk_len;
        }
        g_has_buffered_logs.store(!g_log_queue.empty(), std::memory_order_release);
    } catch (...) {
    }
}

bool hasBufferedDcsLogs() noexcept {
    return g_has_buffered_logs.load(std::memory_order_acquire);
}

std::vector<std::string> drainDcsLogs() {
    if (!hasBufferedDcsLogs()) {
        return {};
    }
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lock(g_log_mutex);
    out.reserve(g_log_queue.size());
    while (!g_log_queue.empty()) {
        out.push_back(std::move(g_log_queue.front()));
        g_log_queue.pop_front();
    }
    g_has_buffered_logs.store(false, std::memory_order_release);
    return out;
}

void DcsCodecAdapter::setLogSink(LogFn fn) noexcept {
    log_sink_ = fn;
}

void DcsCodecAdapter::emitLog(std::string_view message) const noexcept {
    if (log_sink_ != nullptr) {
        try {
            log_sink_(message);
        } catch (...) {
        }
        return;
    }
    dcsLog(message);
}

template <typename... Args>
void DcsCodecAdapter::logFirstOnce(std::uint16_t bit, const char* fmt, Args... args) noexcept {
    if ((logged_first_mask_ & bit) != 0u) {
        return;
    }
    logged_first_mask_ |= bit;
    try {
        emitLog(formatStr(fmt, args...));
    } catch (...) {
    }
}

void DcsCodecAdapter::resetEdString(ed::string& dst) noexcept {
    std::memset(&dst, 0, sizeof(ed::string));
    dst.storage.sso_buf[0] = '\0';
    dst.length = 0u;
    dst.capacity = 15u;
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
        ed_format_fn_ = (edcore != nullptr)
                            ? reinterpret_cast<EdFormatFn>(GetProcAddress(
                                  edcore, "?format@?$basic_string@D@ed@@QEAAAEAV12@PEBDZZ"))
                            : nullptr;
    }
    if (wradio != cached_wradio_) {
        cached_wradio_ = wradio;
        self_test_passed_ = false;
        logged_first_mask_ = 0u;
        sadl_maps_.fill(SadlFieldMap{});
    }
}

void DcsCodecAdapter::assignEdString(ed::string& dst, std::string_view value) noexcept {
    if (cached_edcore_ == nullptr) {
        refreshModuleHandles();
    }
    if (value.size() <= 15u && dst.capacity <= 15u) {
        if (!value.empty()) {
            std::memcpy(dst.storage.sso_buf, value.data(), value.size());
        }
        dst.storage.sso_buf[value.size()] = '\0';
        dst.length = value.size();
        dst.capacity = 15u;
        return;
    }
    if (ed_format_fn_ != nullptr) {
        ed_format_fn_(&dst, "%.*s", static_cast<int>(value.size()), value.data());
        return;
    }
    resetEdString(dst);
}

bool DcsCodecAdapter::runCodecSelfTest(std::string& out_report) {
    refreshModuleHandles();
    self_test_passed_ = false;
    logged_first_mask_ = 0u;
    std::string report;
    bool all_ok = true;

    if (cached_edcore_ == nullptr || cached_wradio_ == nullptr) {
        out_report = "CodecSelfTest FAIL: edCore.dll or wRadio.dll not loaded";
        emitLog(out_report);
        return false;
    }

    auto emitSubTest = [this, &report](const std::string& line) {
        emitLog(line);
        report += line;
        report += "; ";
    };

    auto runSadlProbe = [&](const SadlProbeSpec& spec, int rc, SadlFieldMap& out_map) {
        const std::string csv = edToStd(scratch_out_);
        const bool parsed = !csv.empty() && SADL_msgsParser::parse(scratch_out_);
        std::array<std::string_view, kMaxCsvScanCols> col_buf{};
        const std::span<const std::string_view> cols(col_buf.data(), splitCsvStack(csv, col_buf));

        SadlFieldMap map{};
        map.col_count = static_cast<int>(cols.size());
        map.src_tn = findStringCol(cols, kSentinelSrcTn);
        if (spec.has_track_tn) map.track_tn = findStringCol(cols, kSentinelTrkTn, map.src_tn);
        if (spec.has_callsign) map.callsign = findStringCol(cols, kSentinelCallsign, map.src_tn);
        int spec_col = -1;
        if (spec.has_ident_plat_spec) {
            map.identity = findIntCol(cols, kSentinelTrackIdent, {map.src_tn, map.track_tn});
            map.platform = findIntCol(cols, kSentinelTrackPlat,
                                      {map.src_tn, map.track_tn, map.identity});
            spec_col = findIntCol(cols, kSentinelTrackSpec,
                                  {map.src_tn, map.track_tn, map.identity, map.platform});
        } else if (spec.expected_platform >= 0) {
            map.platform = findIntCol(cols, spec.expected_platform, {map.src_tn, map.callsign});
        }
        map.lat = findNumericCol(cols, kSentinelLat, kGeoToleranceDeg);
        map.lon = findNumericCol(cols, kSentinelLon, kGeoToleranceDeg, {map.lat});
        map.alt = findNumericCol(cols, kSentinelAltFt, kAltToleranceFt, {map.lat, map.lon});
        if (spec.has_kinematics) {
            map.course = findNumericCol(cols, kSentinelCourseDeg, kCourseToleranceDeg,
                                        {map.lat, map.lon, map.alt});
            map.speed = findNumericCol(cols, kSentinelSpeedKt, kSpeedToleranceKt,
                                       {map.lat, map.lon, map.alt, map.course});
        }

        std::string detail;
        const bool acc_ok = parsed && verifySadlParserAccessors(
            cols, spec.get_idx, spec.get_last_idx, detail);
        bool valid = parsed && acc_ok && map.src_tn > 0 &&
                     map.lat > 0 && map.lon > 0 && map.alt > 0;
        if (spec.has_kinematics && spec.required) valid = valid && map.course > 0 && map.speed > 0;
        if (spec.has_ident_plat_spec) {
            valid = valid && map.track_tn > 0 && map.identity > 0 &&
                    map.platform > 0 && spec_col > 0 &&
                    map.identity < map.platform && map.platform < spec_col;
        }
        map.valid = valid;
        out_map = map;

        std::string sub = formatStr("%s(rc=%d,ok=%d", spec.name, rc, valid ? 1 : 0);
        if (spec.has_ident_plat_spec) {
            sub += formatStr(",identCol=%d,platCol=%d,specCol=%d",
                             map.identity, map.platform, spec_col);
        }
        sub += formatStr(",%s,csv=\"%s\")", detail.c_str(), csv.c_str());
        emitSubTest(sub);
        if (spec.required) all_ok = all_ok && valid;
    };

    const std::array<SadlProbeSpec, kSadlMsgCount> kProbes = {{
        {"SADL.J2_2", true, false, true, true, false, kPlatFighter,
         &SADL_msgsParser::J2_2::getIdx, &SADL_msgsParser::J2_2::getLastIdx},
        {"SADL.J3_2", true, true, false, true, true, -1,
         &SADL_msgsParser::J3_2::getIdx, &SADL_msgsParser::J3_2::getLastIdx},
        {"SADL.K05_01", true, false, false, true, false, kPlatTank,
         &SADL_msgsParser::K05_01::getIdx, &SADL_msgsParser::K05_01::getLastIdx},
        {"SADL.J12_6", true, false, false, false, false, -1,
         &SADL_msgsParser::J12_6::getIdx, &SADL_msgsParser::J12_6::getLastIdx},
        {"SADL.J3_5", false, true, false, true, true, -1,
         &SADL_msgsParser::J3_5::getIdx, &SADL_msgsParser::J3_5::getLastIdx},
        {"SADL.J12_0", false, true, false, true, false, -1,
         &SADL_msgsParser::J12_0::getIdx, &SADL_msgsParser::J12_0::getLastIdx},
    }};
    for (std::size_t i = 0u; i < kProbes.size(); ++i) {
        assignEdString(scratch_arg0_, kSentinelSrcTn);
        assignEdString(scratch_out_, "");
        int rc = -1;
        switch (static_cast<SadlMsg>(i)) {
            case kSadlJ2_2:
                assignEdString(scratch_arg1_, kSentinelCallsign);
                rc = SADL_msgsPacker::packAirPPLI(
                    scratch_arg0_, kPlatFighter, kSentinelAltFt, kSentinelLat, kSentinelLon,
                    kSentinelCourseDeg, kSentinelSpeedKt, scratch_arg1_, scratch_out_);
                break;
            case kSadlJ3_2:
                assignEdString(scratch_arg1_, kSentinelTrkTn);
                rc = SADL_msgsPacker::packAirTrack(
                    scratch_arg0_, scratch_arg1_, kSentinelTrackPlat, kSentinelTrackSpec,
                    kSentinelTrackIdent, kSentinelAltFt, kSentinelLat, kSentinelLon,
                    kSentinelCourseDeg, kSentinelSpeedKt, scratch_out_);
                break;
            case kSadlK05_01:
                rc = SADL_msgsPacker::packGroundPPLI(
                    scratch_arg0_, kPlatTank, kSentinelAltFt, kSentinelLat, kSentinelLon,
                    kSentinelCourseDeg, kSentinelSpeedKt, scratch_out_);
                break;
            case kSadlJ12_6:
                rc = SADL_msgsPacker::packMiniSPI(
                    scratch_arg0_, 1, 1, 0, 0, kSentinelLat, kSentinelLon,
                    kSentinelAltFt, scratch_out_);
                break;
            case kSadlJ3_5:
                assignEdString(scratch_arg1_, kSentinelTrkTn);
                rc = SADL_msgsPacker::packLandTrack(
                    scratch_arg0_, scratch_arg1_, kSentinelTrackPlat, kSentinelTrackSpec,
                    kSentinelTrackIdent, kSentinelAltFt, kSentinelLat, kSentinelLon,
                    kSentinelCourseDeg, kSentinelSpeedKt, scratch_out_);
                break;
            case kSadlJ12_0:
                assignEdString(scratch_arg1_, kSentinelTrkTn);
                rc = SADL_msgsPacker::packMissionAssignment(
                    scratch_arg0_, scratch_arg1_, kSentinelLat, kSentinelLon, kSentinelAltFt,
                    kSentinelCourseDeg, kSentinelSpeedKt, 1, scratch_out_);
                break;
            default:
                break;
        }
        runSadlProbe(kProbes[i], rc, sadl_maps_[i]);
    }

    // 5. TADIL_J packAirPPLI -> msgParser::parse -> unpackAirPPLI
    {
        TADIL_J::DataAirPPLI in{};
        in.motion.altitude_ft = kSentinelAltFt;
        in.motion.latitude_deg = kSentinelLat;
        in.motion.longitude_deg = kSentinelLon;
        in.motion.course_deg = kSentinelCourseDeg;
        in.motion.speed_knots = kSentinelSpeedKt;
        in.motion.object_id = kSentinelObjectId;
        populateL16Callsign(in, kSentinelCallsign);
        in.track_number = static_cast<std::uint64_t>(octal15ToL16Tn19(kSentinelL16Oct15));

        assignEdString(scratch_out_, "");
        const int pack_rc = TADIL_J::msgPacker::packAirPPLI(in, scratch_out_);
        const std::string csv = edToStd(scratch_out_);
        const bool parsed = !csv.empty() && TADIL_J::msgParser::parse(scratch_out_);
        const int msg_kind =
            parsed ? TADIL_J::msgParser::getInt(static_cast<TADIL_J::DataElement>(1)) : -1;
        TADIL_J::DataAirPPLI out{};
        const int unpack_rc = (parsed && msg_kind == 16) ? TADIL_J::msgPacker::unpackAirPPLI(out) : -1;
        const bool rt_ok =
            parsed && msg_kind == 16 && pack_rc > 0 && unpack_rc > 0 &&
            nearValue(out.motion.altitude_ft, kSentinelAltFt, kAltToleranceFt) &&
            nearValue(out.motion.latitude_deg, kSentinelLat, kGeoToleranceDeg) &&
            nearValue(out.motion.longitude_deg, kSentinelLon, kGeoToleranceDeg) &&
            nearValue(out.motion.course_deg, kSentinelCourseDeg, kCourseToleranceDeg) &&
            nearValue(out.motion.speed_knots, kSentinelSpeedKt, kSpeedToleranceKt) &&
            out.motion.object_id == kSentinelObjectId &&
            out.track_number == in.track_number &&
            extractL16Callsign(out) == kSentinelCallsign &&
            out.callsign_number == 0;
        emitSubTest(formatStr("L16.J16(packRc=%d,kind=%d,unpackRc=%d,ok=%d,csv=\"%s\")",
                              pack_rc, msg_kind, unpack_rc, rt_ok ? 1 : 0, csv.c_str()));
        all_ok = all_ok && rt_ok;
    }

    // 6. TADIL J,23 unpack & DataAirTrack.trailing layout verification
    {
        assignEdString(scratch_in_, kSentinelJ23Csv);
        const bool parsed = TADIL_J::msgParser::parse(scratch_in_);
        const int msg_kind =
            parsed ? TADIL_J::msgParser::getInt(static_cast<TADIL_J::DataElement>(1)) : -1;
        TADIL_J::DataAirTrack trk{};
        const int unpack_rc = (parsed && msg_kind == 23) ? TADIL_J::msgPacker::unpackAirTrack(trk) : -1;
        std::uint64_t raw_tn = 0u;
        std::int32_t raw_ident = 0;
        std::int32_t raw_spec = 0;
        std::memcpy(&raw_tn, trk.trailing, sizeof(raw_tn));
        std::memcpy(&raw_ident, trk.trailing + 8u, sizeof(raw_ident));
        std::memcpy(&raw_spec, trk.trailing + 20u, sizeof(raw_spec));
        const bool j23_ok =
            parsed && msg_kind == 23 && unpack_rc > 0 &&
            nearValue(trk.motion.latitude_deg, kSentinelLat, kGeoToleranceDeg) &&
            nearValue(trk.motion.longitude_deg, kSentinelLon, kGeoToleranceDeg) &&
            raw_tn == 114689ull && raw_ident == 6 && raw_spec == 259;
        emitSubTest(formatStr(
            "L16.J23Probe(kind=%d,unpackRc=%d,ok=%d,alt=%.1f,objId=%u,tn=%llu,ident=%d,spec=%d,trailHex=%s)",
            msg_kind, unpack_rc, j23_ok ? 1 : 0, trk.motion.altitude_ft,
            trk.motion.object_id, static_cast<unsigned long long>(raw_tn),
            raw_ident, raw_spec, formatHexBytes(trk.trailing, 24u).c_str()));
        all_ok = all_ok && j23_ok;
    }

    // 7. TADIL J,54 (DataTargetSorting) dynamic unpack verification
    {
        using UnpackTargetSortingFn = int (*)(VerifiedDataTargetSorting&);
        auto unpack_fn = reinterpret_cast<UnpackTargetSortingFn>(GetProcAddress(
            cached_wradio_,
            "?unpackTargetSorting@msgPacker@TADIL_J@@SAHAEAUDataTargetSorting@2@@Z"));

        auto probeJ54 = [&](const TargetSorting& in, std::string& out_csv,
                            int& out_kind, int& out_rc, VerifiedDataTargetSorting& out) -> bool {
            out_csv = formatTadilJ54(in);
            assignEdString(scratch_in_, out_csv);
            const bool parsed = !out_csv.empty() && TADIL_J::msgParser::parse(scratch_in_);
            out_kind = parsed ? TADIL_J::msgParser::getInt(static_cast<TADIL_J::DataElement>(1)) : -1;
            out_rc = (parsed && out_kind == 54 && unpack_fn != nullptr) ? unpack_fn(out) : -1;
            return parsed && out_kind == 54 && unpack_fn != nullptr && out_rc > 0;
        };

        TargetSorting in{};
        in.mode = kTargetSortingActiveMode;
        in.environment = kTargetSortingEnvPoint;
        in.lat_deg = kSentinelLat;
        in.lon_deg = kSentinelLon;
        in.alt_ft = kSentinelAltFt;
        in.identity = kIdentHostile;
        in.target_tn_octal5 = "70001";
        in.sender_stn_octal5 = "40101";
        in.sender_object_id = kSentinelObjectId;

        std::string csv, csv_no_tn;
        int msg_kind = -1, kind_no_tn = -1, unpack_rc = -1, unpack_no_tn_rc = -1;
        VerifiedDataTargetSorting out{}, out_no_tn{};
        const bool j54_base_ok = probeJ54(in, csv, msg_kind, unpack_rc, out);
        const auto exp_s_tn19 = static_cast<std::uint64_t>(octal15ToL16Tn19(040101u));
        const auto exp_t_tn19 = static_cast<std::uint64_t>(octal15ToL16Tn19(070001u));
        const bool j54_ok =
            j54_base_ok &&
            out.mode == kTargetSortingActiveMode && out.environment == kTargetSortingEnvPoint &&
            nearValue(out.latitude_deg, kSentinelLat, kGeoToleranceDeg) &&
            nearValue(out.longitude_deg, kSentinelLon, kGeoToleranceDeg) &&
            nearValue(out.altitude_ft, kSentinelAltFt, kAltToleranceFt) &&
            out.identity == kIdentHostile &&
            out.sender_track_number == exp_s_tn19 &&
            out.sender_object_id == kSentinelObjectId &&
            out.target_track_number == exp_t_tn19 &&
            out.target_object_id == 0u;

        TargetSorting in_no_tn = in;
        in_no_tn.target_tn_octal5.clear();
        const bool no_tn_ok =
            probeJ54(in_no_tn, csv_no_tn, kind_no_tn, unpack_no_tn_rc, out_no_tn) &&
            out_no_tn.target_track_number == ~0ull;

        emitSubTest(formatStr(
            "L16.J54Probe(hasFn=%d,kind=%d,unpackRc=%d,ok=%d,noTnOk=%d,mode=%d,env=%d,"
            "sTn=%llu,tTn=%llu,noTnVal=%llu,sObj=%u,tObj=%u,csv=\"%s\")",
            unpack_fn != nullptr ? 1 : 0, msg_kind, unpack_rc, j54_ok ? 1 : 0,
            no_tn_ok ? 1 : 0, static_cast<int>(out.mode), out.environment,
            static_cast<unsigned long long>(out.sender_track_number),
            static_cast<unsigned long long>(out.target_track_number),
            static_cast<unsigned long long>(out_no_tn.target_track_number),
            out.sender_object_id, out.target_object_id, csv.c_str()));
        all_ok = all_ok && j54_ok && no_tn_ok;
    }

    self_test_passed_ = all_ok;
    out_report = (all_ok ? "CodecSelfTest PASS: " : "CodecSelfTest FAIL - bridging disabled: ") +
                 report;
    emitLog(all_ok ? "CodecSelfTest PASS" : "CodecSelfTest FAIL - bridging disabled");
    return all_ok;
}

DecodedLink16 DcsCodecAdapter::decodeLink16(std::string_view csv, std::uint32_t sender_id) {
    DecodedLink16 out{};
    if (csv.empty() || cached_wradio_ == nullptr) {
        return out;
    }

    if (csv.starts_with("TADIL J,23,")) {
        if (const auto parsed = parseTadilJ23(csv); parsed.has_value()) {
            out.kind = DecodedLink16::Kind::AirTrack;
            out.track = *parsed;
            logFirstOnce(kLogBitJ23, "First live TADIL J,23 sender=%u col12=%d col13=%u csv=%.*s",
                         sender_id, parsed->air_specific_type, parsed->object_id,
                         static_cast<int>(csv.size()), csv.data());
        }
        return out;
    }
    if (csv.starts_with("TADIL J,54,")) {
        const auto parsed = parseTadilJ54(csv);
        logFirstOnce(kLogBitJ54, "First live TADIL J,54 sender=%u parsed_ok=%d csv=%.*s",
                     sender_id, parsed.has_value() ? 1 : 0,
                     static_cast<int>(csv.size()), csv.data());
        if (parsed.has_value()) {
            out.kind = DecodedLink16::Kind::TargetSorting;
            out.sorting = *parsed;
        }
        return out;
    }
    if (csv.starts_with("TADIL J,60,")) {
        if (const auto parsed = parseTadilJ60(csv); parsed.has_value()) {
            out.kind = DecodedLink16::Kind::PlatformStatus;
            out.status = *parsed;
            logFirstOnce(kLogBitJ60, "First live TADIL J,60 sender=%u csv=%.*s",
                         sender_id, static_cast<int>(csv.size()), csv.data());
        }
        return out;
    }

    assignEdString(scratch_in_, csv);
    if (!TADIL_J::msgParser::parse(scratch_in_)) {
        return out;
    }

    const int kind = TADIL_J::msgParser::getInt(static_cast<TADIL_J::DataElement>(1));
    if (kind == 16) {
        TADIL_J::DataAirPPLI ppli{};
        if (TADIL_J::msgPacker::unpackAirPPLI(ppli) <= 0 ||
            !areFiniteMotion(ppli.motion.latitude_deg, ppli.motion.longitude_deg,
                             ppli.motion.altitude_ft, ppli.motion.course_deg,
                             ppli.motion.speed_knots)) {
            return out;
        }
        const auto oct15 = l16Tn19ToOctal15(ppli.track_number);
        if (!oct15.has_value()) {
            return out;
        }
        out.kind = DecodedLink16::Kind::Ppli;
        out.ppli.tn_octal = formatOctal5(*oct15);
        out.ppli.platform = kPlatFighter;
        out.ppli.lat_deg = ppli.motion.latitude_deg;
        out.ppli.lon_deg = ppli.motion.longitude_deg;
        out.ppli.alt_ft = ppli.motion.altitude_ft;
        out.ppli.course_deg = ppli.motion.course_deg;
        out.ppli.speed_kt = ppli.motion.speed_knots;
        out.ppli.callsign = extractL16Callsign(ppli);
        out.ppli.object_id = (ppli.motion.object_id != 0u) ? ppli.motion.object_id : sender_id;
        out.ppli.is_c2 = ppli.field6;
        logFirstOnce(kLogBitJ16,
                     "First live TADIL J,16 sender=%u tn19=%llu stn5=%s objId=%u csv=%.*s",
                     sender_id, static_cast<unsigned long long>(ppli.track_number),
                     out.ppli.tn_octal.c_str(), out.ppli.object_id,
                     static_cast<int>(csv.size()), csv.data());
        return out;
    }

    if (kind == 91) {
        assignEdString(scratch_arg0_, "");
        assignEdString(scratch_out_, "");
        if (TADIL_J::msgPacker::unpackFreeText(scratch_arg0_) <= 0) return out;
        if (static_cast<int>(TADIL_J::parseExtensionMessage(scratch_arg0_, scratch_out_)) != 0) return out;
        const std::string_view body(scratch_out_.c_str() ? scratch_out_.c_str() : "",
                                    scratch_out_.size());
        std::array<double, 11> values{};
        // Mandatory crash guard: extract_FighterToFighterAirTrack has no error return!
        if (!validateJ91Ext0Csv(body, values)) return out;
        TADIL_J::DataAirTrack data{};
        TADIL_J::extract_FighterToFighterAirTrack(scratch_out_, data);
        if (!areFiniteMotion(data.motion.latitude_deg, data.motion.longitude_deg,
                             data.motion.altitude_ft, data.motion.course_deg,
                             data.motion.speed_knots)) {
            return out;
        }
        std::uint64_t raw_tn = 0u;
        std::int32_t raw_ident = 0;
        std::int32_t raw_spec = 0;
        std::memcpy(&raw_tn, data.trailing, sizeof(raw_tn));
        std::memcpy(&raw_ident, data.trailing + 8u, sizeof(raw_ident));
        std::memcpy(&raw_spec, data.trailing + 20u, sizeof(raw_spec));

        out.kind = DecodedLink16::Kind::AirTrack;
        out.track.is_j91_fighter_donor = true;
        out.track.has_j91_fields = true;
        out.track.j91_fields = values;
        if (const auto oct15 = l16Tn19ToOctal15(raw_tn); oct15.has_value()) {
            out.track.track_tn_octal = formatOctal5(*oct15);
        }
        out.track.identity = (raw_ident >= kIdentUnknown && raw_ident <= kIdentHostile)
                                 ? raw_ident
                                 : kIdentUnknown;
        out.track.air_specific_type = (raw_spec > 0 && raw_spec != 4093) ? raw_spec : 0;
        out.track.platform = mapAirSpecificTypeToSadlPlatform(out.track.air_specific_type);
        out.track.lat_deg = data.motion.latitude_deg;
        out.track.lon_deg = data.motion.longitude_deg;
        out.track.alt_ft = data.motion.altitude_ft;
        out.track.course_deg = data.motion.course_deg;
        out.track.speed_kt = data.motion.speed_knots;
        out.track.object_id = data.motion.object_id;
        logFirstOnce(kLogBitJ91,
                     "First live TADIL J,91 sender=%u tn=%llu ident=%d spec=%d objId=%u csv=%.*s",
                     sender_id, static_cast<unsigned long long>(raw_tn), raw_ident, raw_spec,
                     data.motion.object_id, static_cast<int>(csv.size()), csv.data());
        return out;
    }

    return out;
}

DecodedSadl DcsCodecAdapter::decodeSadl(std::string_view csv, std::uint32_t sender_id) {
    DecodedSadl out{};
    if (csv.empty() || cached_wradio_ == nullptr) return out;
    if (!self_test_passed_) {
        assignEdString(scratch_in_, csv);
        if (!SADL_msgsParser::parse(scratch_in_)) return out;
    }

    std::array<std::string_view, kMaxCsvScanCols> col_buf{};
    const std::size_t col_count = splitCsvStack(csv, col_buf);
    if (col_count == 0u) return out;
    const std::span<const std::string_view> cols(col_buf.data(), col_count);
    const std::string_view tag = cols[0];

    auto parseKinematics = [&](const SadlFieldMap& map, bool req_full,
                               std::string_view& src, double& lat, double& lon,
                               double& alt, double& crs, double& spd) -> bool {
        if (!map.valid) return false;
        src = getCsvCol(cols, map.src_tn);
        if (!isValidSadlId(src) ||
            !parseDoubleCol(cols, map.lat, lat) ||
            !parseDoubleCol(cols, map.lon, lon)) {
            return false;
        }
        if (req_full) {
            return parseDoubleCol(cols, map.alt, alt) &&
                   parseDoubleCol(cols, map.course, crs) &&
                   parseDoubleCol(cols, map.speed, spd);
        }
        if (!parseDoubleCol(cols, map.alt, alt)) alt = 0.0;
        return true;
    };

    std::string_view src;
    double lat = 0.0, lon = 0.0, alt = 0.0, crs = 0.0, spd = 0.0;

    if (tag == "J2.2") {
        const SadlFieldMap& map = sadl_maps_[kSadlJ2_2];
        if (!parseKinematics(map, true, src, lat, lon, alt, crs, spd)) return out;
        int plat = kPlatAttack;
        (void)parseIntCol(cols, map.platform, plat);
        out.kind = DecodedSadl::Kind::AirPpli;
        out.air_ppli = {std::string(src), plat, lat, lon, alt, crs, spd,
                        sanitizeCallsignWithFallback(getCsvCol(cols, map.callsign), "A10"),
                        sender_id, false};
        logFirstOnce(kLogBitSadlJ2_2, "First live J2.2 sender=%u csv=%.*s",
                     sender_id, static_cast<int>(csv.size()), csv.data());
        return out;
    }
    if (tag == "J3.2") {
        const SadlFieldMap& map = sadl_maps_[kSadlJ3_2];
        if (!parseKinematics(map, true, src, lat, lon, alt, crs, spd)) return out;
        const std::string_view trk = getCsvCol(cols, map.track_tn);
        if (!isValidSadlId(trk)) return out;
        int ident = kIdentUnknown, plat = kPlatUnknown;
        (void)parseIntCol(cols, map.identity, ident);
        (void)parseIntCol(cols, map.platform, plat);
        out.kind = DecodedSadl::Kind::AirTrack;
        out.air_track.sender_tn_octal = std::string(src);
        out.air_track.track_tn_octal = std::string(trk);
        out.air_track.identity = ident;
        out.air_track.platform = plat;
        out.air_track.lat_deg = lat;
        out.air_track.lon_deg = lon;
        out.air_track.alt_ft = alt;
        out.air_track.course_deg = crs;
        out.air_track.speed_kt = spd;
        return out;
    }
    if (tag == "K05.01") {
        const SadlFieldMap& map = sadl_maps_[kSadlK05_01];
        if (!parseKinematics(map, true, src, lat, lon, alt, crs, spd)) return out;
        int plat = kPlatTank;
        (void)parseIntCol(cols, map.platform, plat);
        out.kind = DecodedSadl::Kind::GroundPpli;
        out.ground_marker = {std::string(src), std::string(src), false, false, false,
                             plat, lat, lon, alt, crs, spd};
        logFirstOnce(kLogBitSadlK05_01, "First live K05.01 sender=%u csv=%.*s",
                     sender_id, static_cast<int>(csv.size()), csv.data());
        return out;
    }
    if (tag == "J12.6" && sadl_maps_[kSadlJ12_6].valid) {
        const SadlFieldMap& map = sadl_maps_[kSadlJ12_6];
        logFirstOnce(kLogBitSadlJ12_6, "First live J12.6 sender=%u csv=%.*s",
                     sender_id, static_cast<int>(csv.size()), csv.data());
        src = getCsvCol(cols, map.src_tn);
        if (!isValidSadlId(src)) return out;
        const std::string_view action_col = getCsvCol(cols, 2);
        // Live DCS 2.9.34 Cockpit_A10C.dll J12.6 col 2: 4=start, 10=update, 5=cancel (0=legacy clear).
        if (action_col == "0" || action_col == "5") {
            out.kind = DecodedSadl::Kind::HostileGroundOrSpi;
            out.ground_marker.source_tn_octal4 = std::string(src);
            out.ground_marker.is_hostile_target = true;
            out.ground_marker.is_spi = true;
            out.ground_marker.spi_cleared = true;
            return out;
        }
        if (!parseKinematics(map, false, src, lat, lon, alt, crs, spd)) return out;
        if (getCsvCol(cols, map.alt).empty()) {
            for (int c = map.lon + 1; c <= map.alt + 1; ++c) {
                if (c != map.alt && parseDoubleCol(cols, c, alt)) break;
            }
        }
        out.kind = DecodedSadl::Kind::HostileGroundOrSpi;
        out.ground_marker = {std::string(src), {}, true, false, true, kPlatUnknown, lat, lon, alt, 0.0, 0.0};
        return out;
    }
    if (tag == "J3.5" || tag == "J12.0") {
        const SadlFieldMap& map = sadl_maps_[(tag == "J3.5") ? kSadlJ3_5 : kSadlJ12_0];
        if (!parseKinematics(map, false, src, lat, lon, alt, crs, spd)) return out;
        std::string trk_tn;
        if (map.track_tn > 0) {
            const std::string_view trk = getCsvCol(cols, map.track_tn);
            if (isValidSadlId(trk)) trk_tn = std::string(trk);
        }
        int plat = kPlatUnknown;
        if (map.platform > 0) (void)parseIntCol(cols, map.platform, plat);
        out.kind = DecodedSadl::Kind::HostileGroundOrSpi;
        out.ground_marker = {std::string(src), std::move(trk_tn), true, false, false,
                             plat, lat, lon, alt, 0.0, 0.0};
        return out;
    }
    return out;
}

std::string DcsCodecAdapter::encodeSadlAirPpli(const AirPpli& ppli) {
    if (!canEncodeSadlTn4(self_test_passed_, ppli.tn_octal)) return {};
    assignEdString(scratch_arg0_, ppli.tn_octal);
    assignEdString(scratch_arg1_, sanitizeCallsign(ppli.callsign));
    assignEdString(scratch_out_, "");
    return finishSadlPack(SADL_msgsPacker::packAirPPLI(
        scratch_arg0_, ppli.platform, ppli.alt_ft, ppli.lat_deg, ppli.lon_deg,
        ppli.course_deg, ppli.speed_kt, scratch_arg1_, scratch_out_), scratch_out_);
}

std::string DcsCodecAdapter::encodeSadlGroundPpli(const GroundMarker& marker) {
    if (!canEncodeSadlTn4(self_test_passed_, marker.source_tn_octal4)) return {};
    assignEdString(scratch_arg0_, marker.source_tn_octal4);
    assignEdString(scratch_out_, "");
    return finishSadlPack(SADL_msgsPacker::packGroundPPLI(
        scratch_arg0_, marker.platform, marker.alt_ft, marker.lat_deg, marker.lon_deg,
        marker.course_deg, marker.speed_kt, scratch_out_), scratch_out_);
}

std::string DcsCodecAdapter::encodeSadlAirTrack(const AirTrack& trk) {
    if (!canEncodeSadlTn4(self_test_passed_, trk.sender_tn_octal) ||
        !parseOctal(trk.track_tn_octal, 4u).has_value()) {
        return {};
    }
    const int spec_type =
        (trk.air_specific_type > 0 && trk.air_specific_type != 4093) ? trk.air_specific_type : 0;
    assignEdString(scratch_arg0_, trk.sender_tn_octal);
    assignEdString(scratch_arg1_, trk.track_tn_octal);
    assignEdString(scratch_out_, "");
    return finishSadlPack(SADL_msgsPacker::packAirTrack(
        scratch_arg0_, scratch_arg1_, trk.platform, spec_type, trk.identity,
        trk.alt_ft, trk.lat_deg, trk.lon_deg,
        trk.course_deg, trk.speed_kt, scratch_out_), scratch_out_);
}

std::string DcsCodecAdapter::encodeSadlMiniSpi(const MiniSpi& spi) {
    if (!canEncodeSadlTn4(self_test_passed_, spi.fighter_sadl_tn_octal4)) return {};
    assignEdString(scratch_arg0_, spi.fighter_sadl_tn_octal4);
    assignEdString(scratch_out_, "");
    const double alt_arg = (spi.action == kSadlMiniSpiActionCancel) ? 0.0 : spi.alt_ft;
    return finishSadlPack(SADL_msgsPacker::packMiniSPI(
        scratch_arg0_, spi.action, kSadlMiniSpiEnvLand, spi.target_index, 0,
        spi.lat_deg, spi.lon_deg, alt_arg, scratch_out_), scratch_out_);
}

std::string DcsCodecAdapter::encodeL16AirPpli(const AirPpli& ppli) {
    if (!self_test_passed_) return {};
    const auto stn = parseOctal(ppli.tn_octal, 5u);
    if (!stn.has_value()) return {};
    TADIL_J::DataAirPPLI data{};
    data.motion.altitude_ft = ppli.alt_ft;
    data.motion.latitude_deg = ppli.lat_deg;
    data.motion.longitude_deg = ppli.lon_deg;
    data.motion.course_deg = ppli.course_deg;
    data.motion.speed_knots = ppli.speed_kt;
    data.motion.object_id = ppli.object_id;
    populateL16Callsign(data, ppli.callsign);
    data.track_number = static_cast<std::uint64_t>(octal15ToL16Tn19(*stn));
    data.field6 = ppli.is_c2;

    assignEdString(scratch_out_, "");
    return finishSadlPack(TADIL_J::msgPacker::packAirPPLI(data, scratch_out_), scratch_out_);
}

}  // namespace dcs_bridge
