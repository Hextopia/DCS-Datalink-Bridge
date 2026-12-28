#include "dcs_codec_adapter.hpp"

#include "j91_validator.hpp"
#include "octal_mapper.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

class SADL_msgsPacker {
public:
    // Exact static member signatures cross-checked verbatim against wRadio.def:
    // ?packAirPPLI@SADL_msgsPacker@@SAHAEBV?$basic_string@D@ed@@HNNNNN0AEAV23@@Z
    DCS_DLLIMPORT static int packAirPPLI(const ed::string& src_tn, int platform,
                                         double alt_ft, double lat_deg, double lon_deg,
                                         double course_deg, double speed_kt,
                                         const ed::string& callsign, ed::string& out_csv);

    // ?packAirTrack@SADL_msgsPacker@@SAHAEBV?$basic_string@D@ed@@0HHHNNNNNAEAV23@@Z
    // Verified against live DCS 2.9.34 wRadio.dll disassembly (0x1800522A0):
    // arg3=platform (enum 0x1B, col 9), arg4=specific_type (enum 0x1D, col 10), arg5=identity (enum 0x1A, col 8).
    DCS_DLLIMPORT static int packAirTrack(const ed::string& src_tn, const ed::string& track_tn,
                                          int platform, int specific_type, int identity,
                                          double alt_ft, double lat_deg, double lon_deg,
                                          double course_deg, double speed_kt, ed::string& out_csv);

    // ?packGroundPPLI@SADL_msgsPacker@@SAHAEBV?$basic_string@D@ed@@HNNNNNAEAV23@@Z
    DCS_DLLIMPORT static int packGroundPPLI(const ed::string& src_tn, int platform,
                                            double alt_ft, double lat_deg, double lon_deg,
                                            double course_deg, double speed_kt,
                                            ed::string& out_csv);

    // ?packLandTrack@SADL_msgsPacker@@SAHAEBV?$basic_string@D@ed@@0HHHNNNNNAEAV23@@Z
    // Same (platform, specific_type, identity) order as packAirTrack (0x180052C00).
    DCS_DLLIMPORT static int packLandTrack(const ed::string& src_tn, const ed::string& track_tn,
                                           int platform, int specific_type, int identity,
                                           double alt_ft, double lat_deg, double lon_deg,
                                           double course_deg, double speed_kt, ed::string& out_csv);

    // ?packMissionAssignment@SADL_msgsPacker@@SAHAEBV?$basic_string@D@ed@@0NNNNNHAEAV23@@Z
    DCS_DLLIMPORT static int packMissionAssignment(const ed::string& src_tn,
                                                   const ed::string& dst_tn,
                                                   double lat_deg, double lon_deg, double alt_ft,
                                                   double course_deg, double speed_kt,
                                                   int mode, ed::string& out_csv);

    // ?packMiniSPI@SADL_msgsPacker@@SAHAEBV?$basic_string@D@ed@@HHHHNNNAEAV23@@Z
    DCS_DLLIMPORT static int packMiniSPI(const ed::string& src_tn, int p1, int p2, int p3, int p4,
                                         double lat_deg, double lon_deg, double alt_ft,
                                         ed::string& out_csv);
};

class SADL_msgsParser {
public:
    // Exact return types cross-checked verbatim against wRadio.def:
    // ?parse@SADL_msgsParser@@SA_NAEBV?$basic_string@D@ed@@@Z
    DCS_DLLIMPORT static bool parse(const ed::string& csv);
    // ?getStr@SADL_msgsParser@@SAAEBV?$basic_string@D@ed@@H@Z
    DCS_DLLIMPORT static const ed::string& getStr(int idx);
    // ?getDbl@SADL_msgsParser@@SA?BNH@Z (const double)
    DCS_DLLIMPORT static const double getDbl(int idx);
    // ?fieldIsNS@SADL_msgsParser@@SA?B_NH@Z (const bool)
    DCS_DLLIMPORT static const bool fieldIsNS(int idx);

    class J2_2 {
    public:
        DCS_DLLIMPORT static int getIdx(int elem);
        DCS_DLLIMPORT static int getLastIdx();
    };

    class J3_2 {
    public:
        DCS_DLLIMPORT static int getIdx(int elem);
        DCS_DLLIMPORT static int getLastIdx();
    };

    class J3_5 {
    public:
        DCS_DLLIMPORT static int getIdx(int elem);
        DCS_DLLIMPORT static int getLastIdx();
    };

    class J12_0 {
    public:
        DCS_DLLIMPORT static int getIdx(int elem);
        DCS_DLLIMPORT static int getLastIdx();
    };

    class J12_6 {
    public:
        DCS_DLLIMPORT static int getIdx(int elem);
        DCS_DLLIMPORT static int getLastIdx();
    };

    class K05_01 {
    public:
        DCS_DLLIMPORT static int getIdx(int elem);
        DCS_DLLIMPORT static int getLastIdx();
    };
};

namespace dcs_bridge {
namespace {

constexpr std::size_t kMaxLogChars = 450u;
constexpr int kMaxSadlScanCols = 64;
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

std::string edToStd(const ed::string& s) {
    const char* ptr = s.c_str();
    if (ptr == nullptr || s.size() == 0u) {
        return {};
    }
    return std::string(ptr, s.size());
}

std::vector<std::string_view> splitCsv(std::string_view csv) {
    std::vector<std::string_view> cols;
    if (csv.empty()) {
        return cols;
    }
    std::size_t pos = 0u;
    while (pos <= csv.size()) {
        const std::size_t comma = csv.find(',', pos);
        if (comma == std::string_view::npos) {
            cols.push_back(csv.substr(pos));
            break;
        }
        cols.push_back(csv.substr(pos, comma - pos));
        pos = comma + 1u;
    }
    return cols;
}

bool parseStrictDouble(std::string_view tok, double& out_val) noexcept {
    if (tok.empty()) {
        return false;
    }
    double val = 0.0;
    const auto res = std::from_chars(tok.data(), tok.data() + tok.size(), val);
    if (res.ec != std::errc{} || res.ptr != tok.data() + tok.size() || !std::isfinite(val)) {
        return false;
    }
    out_val = val;
    return true;
}

bool parseStrictInt(std::string_view tok, int& out_val) noexcept {
    if (tok.empty()) {
        return false;
    }
    int val = 0;
    const auto res = std::from_chars(tok.data(), tok.data() + tok.size(), val);
    if (res.ec != std::errc{} || res.ptr != tok.data() + tok.size()) {
        return false;
    }
    out_val = val;
    return true;
}

bool nearValue(double actual, double expected, double tol) noexcept {
    return std::isfinite(actual) && std::abs(actual - expected) <= tol;
}

std::string_view getCol(const std::vector<std::string_view>& cols, int idx) noexcept {
    if (idx < 0 || static_cast<std::size_t>(idx) >= cols.size()) {
        return {};
    }
    return cols[static_cast<std::size_t>(idx)];
}

bool parseDoubleCol(const std::vector<std::string_view>& cols, int idx, double& out) noexcept {
    return parseStrictDouble(getCol(cols, idx), out);
}

bool parseIntCol(const std::vector<std::string_view>& cols, int idx, int& out) noexcept {
    return parseStrictInt(getCol(cols, idx), out);
}

int findStringCol(const std::vector<std::string_view>& cols, std::string_view expected,
                  int skip_idx = -1) noexcept {
    for (int i = 1; i < static_cast<int>(cols.size()); ++i) {
        if (i != skip_idx && cols[static_cast<std::size_t>(i)] == expected) {
            return i;
        }
    }
    return -1;
}

int findNumericCol(const std::vector<std::string_view>& cols, double expected, double tol,
                   std::initializer_list<int> skip = {}) noexcept {
    for (int i = 1; i < static_cast<int>(cols.size()); ++i) {
        bool skipped = false;
        for (int s : skip) {
            if (i == s) {
                skipped = true;
                break;
            }
        }
        if (skipped) {
            continue;
        }
        double val = 0.0;
        if (parseStrictDouble(cols[static_cast<std::size_t>(i)], val) &&
            nearValue(val, expected, tol)) {
            return i;
        }
    }
    return -1;
}

int findIntCol(const std::vector<std::string_view>& cols, int expected,
               std::initializer_list<int> skip = {}) noexcept {
    for (int i = 1; i < static_cast<int>(cols.size()); ++i) {
        bool skipped = false;
        for (int s : skip) {
            if (i == s) {
                skipped = true;
                break;
            }
        }
        if (skipped) {
            continue;
        }
        int val = 0;
        if (parseStrictInt(cols[static_cast<std::size_t>(i)], val) && val == expected) {
            return i;
        }
    }
    return -1;
}

// Safely probes SADL_msgsParser::getIdx/getStr/getDbl/fieldIsNS bounded by actual CSV column count.
template <typename GetIdxFn, typename GetLastIdxFn>
bool verifySadlParserAccessors(std::string_view csv, GetIdxFn get_idx, GetLastIdxFn get_last_idx,
                               std::string& out_detail) {
    const auto cols = splitCsv(csv);
    const int num_cols = static_cast<int>(cols.size());
    const int last_idx = std::min(get_last_idx(), kMaxSadlScanCols);
    if (num_cols <= 1 || last_idx < 0) {
        out_detail = "empty_cols_or_last_idx";
        return false;
    }

    int valid_mapped = 0;
    bool lat_or_lon_seen_in_parser = false;
    for (int elem = 0; elem <= last_idx; ++elem) {
        const int idx = get_idx(elem);
        if (idx < 0 || idx >= num_cols) {
            continue;
        }
        ++valid_mapped;
        const bool is_ns = SADL_msgsParser::fieldIsNS(idx);
        const std::string s = edToStd(SADL_msgsParser::getStr(idx));
        const double d = SADL_msgsParser::getDbl(idx);
        if (!is_ns && (nearValue(d, kSentinelLat, kGeoToleranceDeg) ||
                       nearValue(d, kSentinelLon, kGeoToleranceDeg))) {
            lat_or_lon_seen_in_parser = true;
        }
        if (s.empty() && !std::isfinite(d)) {
            continue;
        }
    }

    std::ostringstream oss;
    oss << "cols=" << num_cols << ",lastIdx=" << last_idx
        << ",mapped=" << valid_mapped
        << ",parserGeoHit=" << (lat_or_lon_seen_in_parser ? "1" : "0");
    out_detail = oss.str();
    return valid_mapped > 0;
}

std::string formatHexBytes(const std::byte* data, std::size_t count) {
    std::string out;
    out.reserve(count * 2u);
    static constexpr char kHex[] = "0123456789ABCDEF";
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

    std::string_view base = clean;
    if (!base.empty() && base.back() >= '0' && base.back() <= '9') {
        out.callsign_number = base.back();
        base.remove_suffix(1u);
    }

    const std::size_t copy_len = std::min(base.size(), sizeof(out.callsign) - 1u);
    std::memcpy(out.callsign, base.data(), copy_len);
    // Keep callsign_length equal to non-null base chars so packAirPPLI never embeds '\0'.
    out.callsign_length = static_cast<std::uint64_t>(copy_len);
}

std::string extractL16Callsign(const TADIL_J::DataAirPPLI& ppli) {
    const std::size_t max_len = std::min<std::size_t>(
        static_cast<std::size_t>(ppli.callsign_length), sizeof(ppli.callsign));
    std::string raw;
    raw.reserve(sizeof(ppli.callsign) + 1u);
    for (std::size_t i = 0u; i < sizeof(ppli.callsign) && i < max_len; ++i) {
        if (ppli.callsign[i] == '\0') {
            break;
        }
        raw.push_back(ppli.callsign[i]);
    }
    if (ppli.callsign_number >= '0' && ppli.callsign_number <= '9') {
        raw.push_back(ppli.callsign_number);
    } else if (ppli.callsign_number >= 1 && ppli.callsign_number <= 9) {
        raw.push_back(static_cast<char>('0' + ppli.callsign_number));
    }
    return sanitizeCallsign(raw);
}

}  // namespace

namespace {

constexpr std::size_t kMaxBufferedDcsLogs = 256u;
std::mutex g_log_mutex;
std::deque<std::string> g_log_queue;
std::atomic<bool> g_has_buffered_logs{false};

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

void DcsCodecAdapter::resetEdString(ed::string& dst) noexcept {
    std::memset(&dst, 0, sizeof(ed::string));
    dst.storage.sso_buf[0] = '\0';
    dst.length = 0u;
    dst.capacity = 15u;
}

void DcsCodecAdapter::ensureScratchFresh() noexcept {
    HMODULE edcore = GetModuleHandleW(L"edCore.dll");
    HMODULE wradio = GetModuleHandleW(L"wRadio.dll");
    if (edcore != cached_edcore_) {
        resetEdString(scratch_in_);
        resetEdString(scratch_out_);
        resetEdString(scratch_arg0_);
        resetEdString(scratch_arg1_);
        resetEdString(scratch_arg2_);
        cached_edcore_ = edcore;
    }
    if (wradio != cached_wradio_) {
        cached_wradio_ = wradio;
        self_test_passed_ = false;
        logged_first_j16_ = false;
        logged_first_j23_ = false;
        logged_first_j54_ = false;
        logged_first_j60_ = false;
        logged_first_j91_ = false;
        logged_first_sadl_j2_2_ = false;
        logged_first_sadl_k05_01_ = false;
        logged_first_sadl_j12_6_ = false;
        j2_2_map_ = {};
        j3_2_map_ = {};
        j3_5_map_ = {};
        k05_01_map_ = {};
        j12_0_map_ = {};
        j12_6_map_ = {};
    }
}

void DcsCodecAdapter::refreshModuleHandles() noexcept {
    ensureScratchFresh();
}

void DcsCodecAdapter::assignEdString(ed::string& dst, std::string_view value) noexcept {
    ensureScratchFresh();
    if (value.size() <= 15u && dst.capacity <= 15u) {
        if (!value.empty()) {
            std::memcpy(dst.storage.sso_buf, value.data(), value.size());
        }
        dst.storage.sso_buf[value.size()] = '\0';
        dst.length = value.size();
        dst.capacity = 15u;
        return;
    }
    std::string z(value);
    dst.assign_via_edcore(z.c_str());
}

bool DcsCodecAdapter::runCodecSelfTest(std::string& out_report) {
    refreshModuleHandles();
    self_test_passed_ = false;
    logged_first_j16_ = false;
    logged_first_j23_ = false;
    logged_first_j54_ = false;
    logged_first_j60_ = false;
    logged_first_j91_ = false;
    logged_first_sadl_j2_2_ = false;
    logged_first_sadl_k05_01_ = false;
    logged_first_sadl_j12_6_ = false;
    std::ostringstream report;
    bool all_ok = true;

    if (cached_edcore_ == nullptr || cached_wradio_ == nullptr) {
        out_report = "CodecSelfTest FAIL: edCore.dll or wRadio.dll not loaded";
        emitLog(out_report);
        return false;
    }

    auto emitSubTest = [this, &report](const std::string& line) {
        emitLog(line);
        report << line << "; ";
    };

    // 1. SADL packAirPPLI -> parse -> sentinel field map discovery
    {
        assignEdString(scratch_arg0_, kSentinelSrcTn);
        assignEdString(scratch_arg1_, kSentinelCallsign);
        assignEdString(scratch_out_, "");
        const int rc = SADL_msgsPacker::packAirPPLI(
            scratch_arg0_, kPlatFighter, kSentinelAltFt, kSentinelLat, kSentinelLon,
            kSentinelCourseDeg, kSentinelSpeedKt, scratch_arg1_, scratch_out_);
        const std::string csv = edToStd(scratch_out_);
        const bool parsed = !csv.empty() && SADL_msgsParser::parse(scratch_out_);
        const auto cols = splitCsv(csv);
        SadlFieldMap map{};
        map.col_count = static_cast<int>(cols.size());
        map.src_tn = findStringCol(cols, kSentinelSrcTn);
        map.callsign = findStringCol(cols, kSentinelCallsign, map.src_tn);
        map.platform = findIntCol(cols, kPlatFighter, {map.src_tn, map.callsign});
        map.lat = findNumericCol(cols, kSentinelLat, kGeoToleranceDeg);
        map.lon = findNumericCol(cols, kSentinelLon, kGeoToleranceDeg, {map.lat});
        map.alt = findNumericCol(cols, kSentinelAltFt, kAltToleranceFt, {map.lat, map.lon});
        map.course = findNumericCol(cols, kSentinelCourseDeg, kCourseToleranceDeg,
                                    {map.lat, map.lon, map.alt});
        map.speed = findNumericCol(cols, kSentinelSpeedKt, kSpeedToleranceKt,
                                   {map.lat, map.lon, map.alt, map.course});
        map.valid = parsed && map.src_tn > 0 && map.lat > 0 && map.lon > 0 &&
                    map.alt > 0 && map.course > 0 && map.speed > 0;
        std::string detail;
        const bool acc_ok = parsed && verifySadlParserAccessors(
            csv, &SADL_msgsParser::J2_2::getIdx, &SADL_msgsParser::J2_2::getLastIdx, detail);
        j2_2_map_ = map;
        std::ostringstream sub;
        sub << "SADL.J2_2(rc=" << rc << ",ok=" << (map.valid && acc_ok)
            << "," << detail << ",csv=\"" << csv << "\")";
        emitSubTest(sub.str());
        all_ok = all_ok && map.valid && acc_ok;
    }

    // 2. SADL packAirTrack -> parse -> sentinel field map discovery
    {
        assignEdString(scratch_arg0_, kSentinelSrcTn);
        assignEdString(scratch_arg1_, kSentinelTrkTn);
        assignEdString(scratch_out_, "");
        const int rc = SADL_msgsPacker::packAirTrack(
            scratch_arg0_, scratch_arg1_,
            kSentinelTrackPlat, kSentinelTrackSpec, kSentinelTrackIdent,
            kSentinelAltFt, kSentinelLat, kSentinelLon,
            kSentinelCourseDeg, kSentinelSpeedKt, scratch_out_);
        const std::string csv = edToStd(scratch_out_);
        const bool parsed = !csv.empty() && SADL_msgsParser::parse(scratch_out_);
        const auto cols = splitCsv(csv);
        SadlFieldMap map{};
        map.col_count = static_cast<int>(cols.size());
        map.src_tn = findStringCol(cols, kSentinelSrcTn);
        map.track_tn = findStringCol(cols, kSentinelTrkTn, map.src_tn);
        map.identity = findIntCol(cols, kSentinelTrackIdent, {map.src_tn, map.track_tn});
        map.platform = findIntCol(cols, kSentinelTrackPlat,
                                  {map.src_tn, map.track_tn, map.identity});
        const int spec_col = findIntCol(cols, kSentinelTrackSpec,
                                        {map.src_tn, map.track_tn, map.identity, map.platform});
        map.lat = findNumericCol(cols, kSentinelLat, kGeoToleranceDeg);
        map.lon = findNumericCol(cols, kSentinelLon, kGeoToleranceDeg, {map.lat});
        map.alt = findNumericCol(cols, kSentinelAltFt, kAltToleranceFt, {map.lat, map.lon});
        map.course = findNumericCol(cols, kSentinelCourseDeg, kCourseToleranceDeg,
                                    {map.lat, map.lon, map.alt});
        map.speed = findNumericCol(cols, kSentinelSpeedKt, kSpeedToleranceKt,
                                   {map.lat, map.lon, map.alt, map.course});
        map.valid = parsed && map.src_tn > 0 && map.track_tn > 0 &&
                    map.identity > 0 && map.platform > 0 && spec_col > 0 &&
                    map.identity < map.platform && map.platform < spec_col &&
                    map.lat > 0 && map.lon > 0 && map.alt > 0 &&
                    map.course > 0 && map.speed > 0;
        std::string detail;
        const bool acc_ok = parsed && verifySadlParserAccessors(
            csv, &SADL_msgsParser::J3_2::getIdx, &SADL_msgsParser::J3_2::getLastIdx, detail);
        j3_2_map_ = map;
        std::ostringstream sub;
        sub << "SADL.J3_2(rc=" << rc << ",ok=" << (map.valid && acc_ok)
            << ",identCol=" << map.identity << ",platCol=" << map.platform
            << ",specCol=" << spec_col << "," << detail << ",csv=\"" << csv << "\")";
        emitSubTest(sub.str());
        all_ok = all_ok && map.valid && acc_ok;
    }

    // 3. SADL packGroundPPLI -> parse -> sentinel field map discovery
    {
        assignEdString(scratch_arg0_, kSentinelSrcTn);
        assignEdString(scratch_out_, "");
        const int rc = SADL_msgsPacker::packGroundPPLI(
            scratch_arg0_, kPlatTank, kSentinelAltFt, kSentinelLat, kSentinelLon,
            kSentinelCourseDeg, kSentinelSpeedKt, scratch_out_);
        const std::string csv = edToStd(scratch_out_);
        const bool parsed = !csv.empty() && SADL_msgsParser::parse(scratch_out_);
        const auto cols = splitCsv(csv);
        SadlFieldMap map{};
        map.col_count = static_cast<int>(cols.size());
        map.src_tn = findStringCol(cols, kSentinelSrcTn);
        map.platform = findIntCol(cols, kPlatTank, {map.src_tn});
        map.lat = findNumericCol(cols, kSentinelLat, kGeoToleranceDeg);
        map.lon = findNumericCol(cols, kSentinelLon, kGeoToleranceDeg, {map.lat});
        map.alt = findNumericCol(cols, kSentinelAltFt, kAltToleranceFt, {map.lat, map.lon});
        map.course = findNumericCol(cols, kSentinelCourseDeg, kCourseToleranceDeg,
                                    {map.lat, map.lon, map.alt});
        map.speed = findNumericCol(cols, kSentinelSpeedKt, kSpeedToleranceKt,
                                   {map.lat, map.lon, map.alt, map.course});
        map.valid = parsed && map.src_tn > 0 && map.lat > 0 && map.lon > 0 &&
                    map.alt > 0 && map.course > 0 && map.speed > 0;
        std::string detail;
        const bool acc_ok = parsed && verifySadlParserAccessors(
            csv, &SADL_msgsParser::K05_01::getIdx, &SADL_msgsParser::K05_01::getLastIdx, detail);
        k05_01_map_ = map;
        std::ostringstream sub;
        sub << "SADL.K05_01(rc=" << rc << ",ok=" << (map.valid && acc_ok)
            << "," << detail << ",csv=\"" << csv << "\")";
        emitSubTest(sub.str());
        all_ok = all_ok && map.valid && acc_ok;
    }

    // 4. SADL packMiniSPI -> parse -> sentinel field map discovery
    {
        assignEdString(scratch_arg0_, kSentinelSrcTn);
        assignEdString(scratch_out_, "");
        const int rc = SADL_msgsPacker::packMiniSPI(
            scratch_arg0_, 1, 1, 0, 0, kSentinelLat, kSentinelLon, kSentinelAltFt, scratch_out_);
        const std::string csv = edToStd(scratch_out_);
        const bool parsed = !csv.empty() && SADL_msgsParser::parse(scratch_out_);
        const auto cols = splitCsv(csv);
        SadlFieldMap map{};
        map.col_count = static_cast<int>(cols.size());
        map.src_tn = findStringCol(cols, kSentinelSrcTn);
        map.lat = findNumericCol(cols, kSentinelLat, kGeoToleranceDeg);
        map.lon = findNumericCol(cols, kSentinelLon, kGeoToleranceDeg, {map.lat});
        map.alt = findNumericCol(cols, kSentinelAltFt, kAltToleranceFt, {map.lat, map.lon});
        map.valid = parsed && map.src_tn > 0 && map.lat > 0 && map.lon > 0 && map.alt > 0;
        std::string detail;
        const bool acc_ok = parsed && verifySadlParserAccessors(
            csv, &SADL_msgsParser::J12_6::getIdx, &SADL_msgsParser::J12_6::getLastIdx, detail);
        j12_6_map_ = map;
        std::ostringstream sub;
        sub << "SADL.J12_6(rc=" << rc << ",ok=" << (map.valid && acc_ok)
            << "," << detail << ",csv=\"" << csv << "\")";
        emitSubTest(sub.str());
        all_ok = all_ok && map.valid && acc_ok;
    }

    // 4b. SADL packLandTrack (J3.5) -> parse -> sentinel field map discovery.
    // Both packLandTrack and packMissionAssignment are exported in wRadio.def; if either map
    // fails self-test, decodeSadl returns Kind::None for that message type without breaking
    // validated flows.
    {
        assignEdString(scratch_arg0_, kSentinelSrcTn);
        assignEdString(scratch_arg1_, kSentinelTrkTn);
        assignEdString(scratch_out_, "");
        const int rc = SADL_msgsPacker::packLandTrack(
            scratch_arg0_, scratch_arg1_,
            kSentinelTrackPlat, kSentinelTrackSpec, kSentinelTrackIdent,
            kSentinelAltFt, kSentinelLat, kSentinelLon,
            kSentinelCourseDeg, kSentinelSpeedKt, scratch_out_);
        const std::string csv = edToStd(scratch_out_);
        const bool parsed = !csv.empty() && SADL_msgsParser::parse(scratch_out_);
        const auto cols = splitCsv(csv);
        SadlFieldMap map{};
        map.col_count = static_cast<int>(cols.size());
        map.src_tn = findStringCol(cols, kSentinelSrcTn);
        map.track_tn = findStringCol(cols, kSentinelTrkTn, map.src_tn);
        map.identity = findIntCol(cols, kSentinelTrackIdent, {map.src_tn, map.track_tn});
        map.platform = findIntCol(cols, kSentinelTrackPlat,
                                  {map.src_tn, map.track_tn, map.identity});
        const int spec_col = findIntCol(cols, kSentinelTrackSpec,
                                        {map.src_tn, map.track_tn, map.identity, map.platform});
        map.lat = findNumericCol(cols, kSentinelLat, kGeoToleranceDeg);
        map.lon = findNumericCol(cols, kSentinelLon, kGeoToleranceDeg, {map.lat});
        map.alt = findNumericCol(cols, kSentinelAltFt, kAltToleranceFt, {map.lat, map.lon});
        map.course = findNumericCol(cols, kSentinelCourseDeg, kCourseToleranceDeg,
                                    {map.lat, map.lon, map.alt});
        map.speed = findNumericCol(cols, kSentinelSpeedKt, kSpeedToleranceKt,
                                   {map.lat, map.lon, map.alt, map.course});
        std::string detail;
        const bool acc_ok = parsed && verifySadlParserAccessors(
            csv, &SADL_msgsParser::J3_5::getIdx, &SADL_msgsParser::J3_5::getLastIdx, detail);
        map.valid = parsed && acc_ok && map.src_tn > 0 && map.track_tn > 0 &&
                    map.identity > 0 && map.platform > 0 && spec_col > 0 &&
                    map.identity < map.platform && map.platform < spec_col &&
                    map.lat > 0 && map.lon > 0 && map.alt > 0;
        j3_5_map_ = map;
        std::ostringstream sub;
        sub << "SADL.J3_5(rc=" << rc << ",ok=" << map.valid
            << ",identCol=" << map.identity << ",platCol=" << map.platform
            << ",specCol=" << spec_col << "," << detail << ",csv=\"" << csv << "\")";
        emitSubTest(sub.str());
    }

    // 4c. SADL packMissionAssignment (J12.0) -> parse -> sentinel field map discovery.
    {
        assignEdString(scratch_arg0_, kSentinelSrcTn);
        assignEdString(scratch_arg1_, kSentinelTrkTn);
        assignEdString(scratch_out_, "");
        const int rc = SADL_msgsPacker::packMissionAssignment(
            scratch_arg0_, scratch_arg1_,
            kSentinelLat, kSentinelLon, kSentinelAltFt,
            kSentinelCourseDeg, kSentinelSpeedKt, 1, scratch_out_);
        const std::string csv = edToStd(scratch_out_);
        const bool parsed = !csv.empty() && SADL_msgsParser::parse(scratch_out_);
        const auto cols = splitCsv(csv);
        SadlFieldMap map{};
        map.col_count = static_cast<int>(cols.size());
        map.src_tn = findStringCol(cols, kSentinelSrcTn);
        map.track_tn = findStringCol(cols, kSentinelTrkTn, map.src_tn);
        map.lat = findNumericCol(cols, kSentinelLat, kGeoToleranceDeg);
        map.lon = findNumericCol(cols, kSentinelLon, kGeoToleranceDeg, {map.lat});
        map.alt = findNumericCol(cols, kSentinelAltFt, kAltToleranceFt, {map.lat, map.lon});
        map.course = findNumericCol(cols, kSentinelCourseDeg, kCourseToleranceDeg,
                                    {map.lat, map.lon, map.alt});
        map.speed = findNumericCol(cols, kSentinelSpeedKt, kSpeedToleranceKt,
                                   {map.lat, map.lon, map.alt, map.course});
        std::string detail;
        const bool acc_ok = parsed && verifySadlParserAccessors(
            csv, &SADL_msgsParser::J12_0::getIdx, &SADL_msgsParser::J12_0::getLastIdx, detail);
        map.valid = parsed && acc_ok && map.src_tn > 0 &&
                    map.lat > 0 && map.lon > 0 && map.alt > 0;
        j12_0_map_ = map;
        std::ostringstream sub;
        sub << "SADL.J12_0(rc=" << rc << ",ok=" << map.valid
            << "," << detail << ",csv=\"" << csv << "\")";
        emitSubTest(sub.str());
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
        const int unpack_rc = (parsed && msg_kind == 16)
                                  ? TADIL_J::msgPacker::unpackAirPPLI(out)
                                  : -1;
        const bool rt_ok =
            parsed && msg_kind == 16 && pack_rc > 0 && unpack_rc > 0 &&
            nearValue(out.motion.altitude_ft, kSentinelAltFt, kAltToleranceFt) &&
            nearValue(out.motion.latitude_deg, kSentinelLat, kGeoToleranceDeg) &&
            nearValue(out.motion.longitude_deg, kSentinelLon, kGeoToleranceDeg) &&
            nearValue(out.motion.course_deg, kSentinelCourseDeg, kCourseToleranceDeg) &&
            nearValue(out.motion.speed_knots, kSentinelSpeedKt, kSpeedToleranceKt) &&
            out.motion.object_id == kSentinelObjectId &&
            out.track_number == in.track_number;
        std::ostringstream sub;
        sub << "L16.J16(packRc=" << pack_rc << ",kind=" << msg_kind
            << ",unpackRc=" << unpack_rc << ",ok=" << rt_ok
            << ",csv=\"" << csv << "\")";
        emitSubTest(sub.str());
        all_ok = all_ok && rt_ok;
    }

    // 6. TADIL J,23 unpack & DataAirTrack.trailing layout verification (+0x00 tn, +0x08 ident, +0x14 spec).
    {
        assignEdString(scratch_in_, kSentinelJ23Csv);
        const bool parsed = TADIL_J::msgParser::parse(scratch_in_);
        const int msg_kind =
            parsed ? TADIL_J::msgParser::getInt(static_cast<TADIL_J::DataElement>(1)) : -1;
        TADIL_J::DataAirTrack trk{};
        const int unpack_rc = (parsed && msg_kind == 23)
                                  ? TADIL_J::msgPacker::unpackAirTrack(trk)
                                  : -1;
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
        std::ostringstream sub;
        sub << "L16.J23Probe(kind=" << msg_kind << ",unpackRc=" << unpack_rc
            << ",ok=" << j23_ok
            << ",alt=" << trk.motion.altitude_ft
            << ",objId=" << trk.motion.object_id
            << ",tn=" << raw_tn << ",ident=" << raw_ident << ",spec=" << raw_spec
            << ",trailHex=" << formatHexBytes(trk.trailing, 24u) << ")";
        emitSubTest(sub.str());
        all_ok = all_ok && j23_ok;
    }

    // 7. TADIL J,54 (DataTargetSorting = Link-16 J12.6) dynamic unpack verification.
    // Resolved via GetProcAddress because wRadio.def does not list TargetSorting.
    {
        struct alignas(8) VerifiedDataTargetSorting {
            std::uint64_t sender_track_number;  // +0x00
            std::uint32_t sender_object_id;     // +0x08
            std::uint32_t pad0;                 // +0x0C
            std::uint64_t target_track_number;  // +0x10
            std::uint32_t target_object_id;     // +0x18
            std::int32_t environment;           // +0x1C
            bool active;                        // +0x20
            std::uint8_t pad1[7];               // +0x21
            double latitude_deg;                // +0x28
            double longitude_deg;               // +0x30
            double altitude_ft;                 // +0x38
            double course_deg;                  // +0x40
            double speed_knots;                 // +0x48
            std::int32_t identity;              // +0x50
            std::int32_t specific_type;         // +0x54
        };
        static_assert(sizeof(VerifiedDataTargetSorting) == 0x58,
                      "DataTargetSorting must be 0x58 bytes");

        using UnpackTargetSortingFn = int (*)(VerifiedDataTargetSorting&);
        auto unpack_fn = reinterpret_cast<UnpackTargetSortingFn>(GetProcAddress(
            cached_wradio_,
            "?unpackTargetSorting@msgPacker@TADIL_J@@SAHAEAUDataTargetSorting@2@@Z"));

        TargetSorting in{};
        in.active = true;
        in.environment = 3;
        in.lat_deg = kSentinelLat;
        in.lon_deg = kSentinelLon;
        in.alt_ft = kSentinelAltFt;
        in.course_deg = 0.0;
        in.speed_kt = 0.0;
        in.identity = kIdentHostile;
        in.specific_type = 0;
        in.target_tn_octal5 = "70001";
        in.sender_stn_octal5 = "40101";
        in.sender_object_id = kSentinelObjectId;
        in.target_object_id = 0u;

        const std::string csv = formatTadilJ54(in);
        assignEdString(scratch_in_, csv);
        const bool parsed = !csv.empty() && TADIL_J::msgParser::parse(scratch_in_);
        const int msg_kind =
            parsed ? TADIL_J::msgParser::getInt(static_cast<TADIL_J::DataElement>(1)) : -1;
        VerifiedDataTargetSorting out{};
        const int unpack_rc =
            (parsed && msg_kind == 54 && unpack_fn != nullptr) ? unpack_fn(out) : -1;
        const std::uint64_t expected_sender_tn19 =
            static_cast<std::uint64_t>(octal15ToL16Tn19(040101u));
        const std::uint64_t expected_target_tn19 =
            static_cast<std::uint64_t>(octal15ToL16Tn19(070001u));
        const bool j54_ok =
            parsed && msg_kind == 54 && unpack_fn != nullptr && unpack_rc > 0 &&
            out.active && out.environment == 3 &&
            nearValue(out.latitude_deg, kSentinelLat, kGeoToleranceDeg) &&
            nearValue(out.longitude_deg, kSentinelLon, kGeoToleranceDeg) &&
            nearValue(out.altitude_ft, kSentinelAltFt, kAltToleranceFt) &&
            out.identity == kIdentHostile &&
            out.sender_track_number == expected_sender_tn19 &&
            out.sender_object_id == kSentinelObjectId &&
            out.target_track_number == expected_target_tn19 &&
            out.target_object_id == 0u;
        TargetSorting in_no_tn = in;
        in_no_tn.target_tn_octal5.clear();
        const std::string csv_no_tn = formatTadilJ54(in_no_tn);
        assignEdString(scratch_in_, csv_no_tn);
        const bool parsed_no_tn = !csv_no_tn.empty() && TADIL_J::msgParser::parse(scratch_in_);
        const int kind_no_tn =
            parsed_no_tn ? TADIL_J::msgParser::getInt(static_cast<TADIL_J::DataElement>(1)) : -1;
        VerifiedDataTargetSorting out_no_tn{};
        const int unpack_no_tn_rc =
            (parsed_no_tn && kind_no_tn == 54 && unpack_fn != nullptr)
                ? unpack_fn(out_no_tn)
                : -1;
        const bool no_tn_ok =
            parsed_no_tn && kind_no_tn == 54 && unpack_no_tn_rc > 0 &&
            out_no_tn.target_track_number == ~0ull;

        std::ostringstream sub;
        sub << "L16.J54Probe(hasFn=" << (unpack_fn != nullptr)
            << ",kind=" << msg_kind << ",unpackRc=" << unpack_rc
            << ",ok=" << j54_ok << ",noTnOk=" << no_tn_ok
            << ",active=" << out.active << ",env=" << out.environment
            << ",sTn=" << out.sender_track_number
            << ",tTn=" << out.target_track_number
            << ",noTnVal=" << out_no_tn.target_track_number
            << ",sObj=" << out.sender_object_id
            << ",tObj=" << out.target_object_id
            << ",csv=\"" << csv << "\")";
        emitSubTest(sub.str());
        all_ok = all_ok && j54_ok && no_tn_ok;
    }

    self_test_passed_ = all_ok;
    out_report = (all_ok ? "CodecSelfTest PASS: " : "CodecSelfTest FAIL - bridging disabled: ") +
                 report.str();
    emitLog(all_ok ? "CodecSelfTest PASS" : "CodecSelfTest FAIL - bridging disabled");
    return all_ok;
}

DecodedLink16 DcsCodecAdapter::decodeLink16(std::string_view csv, std::uint32_t sender_id) {
    ensureScratchFresh();
    DecodedLink16 out{};
    if (csv.empty() || cached_wradio_ == nullptr) {
        return out;
    }

    if (csv.starts_with("TADIL J,23,")) {
        const auto parsed = parseTadilJ23(csv);
        if (parsed.has_value()) {
            out.kind = DecodedLink16::Kind::AirTrack;
            out.track = *parsed;
            if (!logged_first_j23_) {
                logged_first_j23_ = true;
                std::ostringstream oss;
                oss << "First live TADIL J,23 sender=" << sender_id
                    << " col12=" << parsed->air_specific_type
                    << " col13=" << parsed->object_id
                    << " csv=" << csv;
                emitLog(oss.str());
            }
        }
        return out;
    }

    if (csv.starts_with("TADIL J,54,")) {
        const auto parsed = parseTadilJ54(csv);
        if (!logged_first_j54_) {
            logged_first_j54_ = true;
            std::ostringstream oss;
            oss << "First live TADIL J,54 sender=" << sender_id
                << " parsed_ok=" << (parsed.has_value() ? 1 : 0)
                << " csv=" << csv;
            emitLog(oss.str());
        }
        if (parsed.has_value()) {
            out.kind = DecodedLink16::Kind::TargetSorting;
            out.sorting = *parsed;
        }
        return out;
    }

    if (csv.starts_with("TADIL J,60,")) {
        const auto parsed = parseTadilJ60(csv);
        if (parsed.has_value()) {
            out.kind = DecodedLink16::Kind::PlatformStatus;
            out.status = *parsed;
            if (!logged_first_j60_) {
                logged_first_j60_ = true;
                std::ostringstream oss;
                oss << "First live TADIL J,60 sender=" << sender_id << " csv=" << csv;
                emitLog(oss.str());
            }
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
        if (TADIL_J::msgPacker::unpackAirPPLI(ppli) <= 0) {
            return out;
        }
        if (!std::isfinite(ppli.motion.latitude_deg) || !std::isfinite(ppli.motion.longitude_deg) ||
            !std::isfinite(ppli.motion.altitude_ft) || !std::isfinite(ppli.motion.course_deg) ||
            !std::isfinite(ppli.motion.speed_knots)) {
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
        if (!logged_first_j16_) {
            logged_first_j16_ = true;
            std::ostringstream oss;
            oss << "First live TADIL J,16 sender=" << sender_id
                << " tn19=" << ppli.track_number
                << " stn5=" << out.ppli.tn_octal
                << " objId=" << out.ppli.object_id
                << " csv=" << csv;
            emitLog(oss.str());
        }
        return out;
    }

    if (kind == 91) {
        assignEdString(scratch_arg0_, "");
        assignEdString(scratch_out_, "");
        if (TADIL_J::msgPacker::unpackFreeText(scratch_arg0_) <= 0) {
            return out;
        }
        const auto ext = TADIL_J::parseExtensionMessage(scratch_arg0_, scratch_out_);
        if (static_cast<int>(ext) != 0) {
            return out;
        }
        const std::string body = edToStd(scratch_out_);
        std::array<double, 11> values{};
        // Mandatory crash guard: extract_FighterToFighterAirTrack has no error return!
        if (!validateJ91Ext0Csv(body, values)) {
            return out;
        }
        TADIL_J::DataAirTrack data{};
        TADIL_J::extract_FighterToFighterAirTrack(scratch_out_, data);
        if (!std::isfinite(data.motion.latitude_deg) || !std::isfinite(data.motion.longitude_deg) ||
            !std::isfinite(data.motion.altitude_ft) || !std::isfinite(data.motion.course_deg) ||
            !std::isfinite(data.motion.speed_knots)) {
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
        if (!logged_first_j91_) {
            logged_first_j91_ = true;
            std::ostringstream oss;
            oss << "First live TADIL J,91 sender=" << sender_id
                << " tn=" << raw_tn << " ident=" << raw_ident
                << " spec=" << raw_spec << " objId=" << data.motion.object_id
                << " csv=" << csv;
            emitLog(oss.str());
        }
        return out;
    }

    return out;
}

DecodedSadl DcsCodecAdapter::decodeSadl(std::string_view csv, std::uint32_t sender_id) {
    ensureScratchFresh();
    DecodedSadl out{};
    if (csv.empty() || cached_wradio_ == nullptr) {
        return out;
    }

    assignEdString(scratch_in_, csv);
    if (!SADL_msgsParser::parse(scratch_in_)) {
        return out;
    }

    const auto cols = splitCsv(csv);
    if (cols.empty()) {
        return out;
    }
    const std::string_view tag = cols[0];

    if (tag == "J2.2" && j2_2_map_.valid) {
        const std::string_view src = getCol(cols, j2_2_map_.src_tn);
        double lat = 0.0;
        double lon = 0.0;
        double alt = 0.0;
        double crs = 0.0;
        double spd = 0.0;
        if (!isValidSadlId(src) ||
            !parseDoubleCol(cols, j2_2_map_.lat, lat) ||
            !parseDoubleCol(cols, j2_2_map_.lon, lon) ||
            !parseDoubleCol(cols, j2_2_map_.alt, alt) ||
            !parseDoubleCol(cols, j2_2_map_.course, crs) ||
            !parseDoubleCol(cols, j2_2_map_.speed, spd)) {
            return out;
        }
        int plat = kPlatAttack;
        (void)parseIntCol(cols, j2_2_map_.platform, plat);
        out.kind = DecodedSadl::Kind::AirPpli;
        out.air_ppli.tn_octal = std::string(src);
        out.air_ppli.platform = plat;
        out.air_ppli.lat_deg = lat;
        out.air_ppli.lon_deg = lon;
        out.air_ppli.alt_ft = alt;
        out.air_ppli.course_deg = crs;
        out.air_ppli.speed_kt = spd;
        out.air_ppli.callsign = sanitizeCallsign(getCol(cols, j2_2_map_.callsign));
        out.air_ppli.object_id = sender_id;
        if (!logged_first_sadl_j2_2_) {
            logged_first_sadl_j2_2_ = true;
            std::ostringstream oss;
            oss << "First live J2.2 sender=" << sender_id << " csv=" << csv;
            emitLog(oss.str());
        }
        return out;
    }

    if (tag == "J3.2" && j3_2_map_.valid) {
        const std::string_view src = getCol(cols, j3_2_map_.src_tn);
        const std::string_view trk = getCol(cols, j3_2_map_.track_tn);
        double lat = 0.0;
        double lon = 0.0;
        double alt = 0.0;
        double crs = 0.0;
        double spd = 0.0;
        if (!isValidSadlId(src) ||
            !isValidSadlId(trk) ||
            !parseDoubleCol(cols, j3_2_map_.lat, lat) ||
            !parseDoubleCol(cols, j3_2_map_.lon, lon) ||
            !parseDoubleCol(cols, j3_2_map_.alt, alt) ||
            !parseDoubleCol(cols, j3_2_map_.course, crs) ||
            !parseDoubleCol(cols, j3_2_map_.speed, spd)) {
            return out;
        }
        int ident = kIdentUnknown;
        int plat = kPlatUnknown;
        (void)parseIntCol(cols, j3_2_map_.identity, ident);
        (void)parseIntCol(cols, j3_2_map_.platform, plat);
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

    if (tag == "K05.01" && k05_01_map_.valid) {
        const std::string_view src = getCol(cols, k05_01_map_.src_tn);
        double lat = 0.0;
        double lon = 0.0;
        double alt = 0.0;
        double crs = 0.0;
        double spd = 0.0;
        if (!isValidSadlId(src) ||
            !parseDoubleCol(cols, k05_01_map_.lat, lat) ||
            !parseDoubleCol(cols, k05_01_map_.lon, lon) ||
            !parseDoubleCol(cols, k05_01_map_.alt, alt) ||
            !parseDoubleCol(cols, k05_01_map_.course, crs) ||
            !parseDoubleCol(cols, k05_01_map_.speed, spd)) {
            return out;
        }
        int plat = kPlatTank;
        (void)parseIntCol(cols, k05_01_map_.platform, plat);
        out.kind = DecodedSadl::Kind::GroundPpli;
        out.ground_marker.source_tn_octal4 = std::string(src);
        out.ground_marker.track_tn_octal4 = std::string(src);
        out.ground_marker.is_hostile_target = false;
        out.ground_marker.platform = plat;
        out.ground_marker.lat_deg = lat;
        out.ground_marker.lon_deg = lon;
        out.ground_marker.alt_ft = alt;
        out.ground_marker.course_deg = crs;
        out.ground_marker.speed_kt = spd;
        if (!logged_first_sadl_k05_01_) {
            logged_first_sadl_k05_01_ = true;
            std::ostringstream oss;
            oss << "First live K05.01 sender=" << sender_id << " csv=" << csv;
            emitLog(oss.str());
        }
        return out;
    }

    if (tag == "J12.6" && j12_6_map_.valid) {
        if (!logged_first_sadl_j12_6_) {
            logged_first_sadl_j12_6_ = true;
            std::ostringstream oss;
            oss << "First live J12.6 sender=" << sender_id << " csv=" << csv;
            emitLog(oss.str());
        }
        const std::string_view src = getCol(cols, j12_6_map_.src_tn);
        if (!isValidSadlId(src)) {
            return out;
        }
        if (getCol(cols, 2) == "0") {
            out.kind = DecodedSadl::Kind::HostileGroundOrSpi;
            out.ground_marker.source_tn_octal4 = std::string(src);
            out.ground_marker.is_hostile_target = true;
            out.ground_marker.is_spi = true;
            out.ground_marker.spi_cleared = true;
            return out;
        }
        double lat = 0.0;
        double lon = 0.0;
        if (!parseDoubleCol(cols, j12_6_map_.lat, lat) ||
            !parseDoubleCol(cols, j12_6_map_.lon, lon)) {
            return out;
        }
        double alt = 0.0;
        if (!parseDoubleCol(cols, j12_6_map_.alt, alt)) {
            bool got_alt = false;
            const int alt_end = j12_6_map_.alt + 1;
            for (int c = j12_6_map_.lon + 1; c <= alt_end; ++c) {
                if (c != j12_6_map_.alt && parseDoubleCol(cols, c, alt)) {
                    got_alt = true;
                    break;
                }
            }
            if (!got_alt) {
                alt = 0.0;
            }
        }
        out.kind = DecodedSadl::Kind::HostileGroundOrSpi;
        out.ground_marker.source_tn_octal4 = std::string(src);
        out.ground_marker.is_hostile_target = true;
        out.ground_marker.is_spi = true;
        out.ground_marker.platform = kPlatUnknown;
        out.ground_marker.lat_deg = lat;
        out.ground_marker.lon_deg = lon;
        out.ground_marker.alt_ft = alt;
        return out;
    }

    if (tag == "J3.5" || tag == "J12.0") {
        const SadlFieldMap& map = (tag == "J3.5") ? j3_5_map_ : j12_0_map_;
        if (!map.valid) {
            return out;
        }
        const std::string_view src = getCol(cols, map.src_tn);
        double lat = 0.0;
        double lon = 0.0;
        double alt = 0.0;
        if (!isValidSadlId(src) ||
            !parseDoubleCol(cols, map.lat, lat) ||
            !parseDoubleCol(cols, map.lon, lon)) {
            return out;
        }
        if (!parseDoubleCol(cols, map.alt, alt)) {
            alt = 0.0;
        }
        std::string trk_tn;
        if (map.track_tn > 0) {
            const std::string_view trk = getCol(cols, map.track_tn);
            if (isValidSadlId(trk)) {
                trk_tn = std::string(trk);
            }
        }
        int plat = kPlatUnknown;
        if (map.platform > 0) {
            (void)parseIntCol(cols, map.platform, plat);
        }
        out.kind = DecodedSadl::Kind::HostileGroundOrSpi;
        out.ground_marker.source_tn_octal4 = std::string(src);
        out.ground_marker.track_tn_octal4 = std::move(trk_tn);
        out.ground_marker.is_hostile_target = true;
        out.ground_marker.is_spi = false;
        out.ground_marker.platform = plat;
        out.ground_marker.lat_deg = lat;
        out.ground_marker.lon_deg = lon;
        out.ground_marker.alt_ft = alt;
        return out;
    }

    return out;
}

std::string DcsCodecAdapter::encodeSadlAirPpli(const AirPpli& ppli) {
    ensureScratchFresh();
    if (!self_test_passed_ || !parseOctal(ppli.tn_octal, 4u).has_value()) {
        return {};
    }
    assignEdString(scratch_arg0_, ppli.tn_octal);
    assignEdString(scratch_arg1_, sanitizeCallsign(ppli.callsign));
    assignEdString(scratch_out_, "");
    if (SADL_msgsPacker::packAirPPLI(
            scratch_arg0_, ppli.platform, ppli.alt_ft, ppli.lat_deg, ppli.lon_deg,
            ppli.course_deg, ppli.speed_kt, scratch_arg1_, scratch_out_) <= 0) {
        return {};
    }
    return edToStd(scratch_out_);
}

std::string DcsCodecAdapter::encodeSadlGroundPpli(const GroundMarker& marker) {
    ensureScratchFresh();
    if (!self_test_passed_ || !parseOctal(marker.source_tn_octal4, 4u).has_value()) {
        return {};
    }
    assignEdString(scratch_arg0_, marker.source_tn_octal4);
    assignEdString(scratch_out_, "");
    if (SADL_msgsPacker::packGroundPPLI(
            scratch_arg0_, marker.platform, marker.alt_ft, marker.lat_deg, marker.lon_deg,
            marker.course_deg, marker.speed_kt, scratch_out_) <= 0) {
        return {};
    }
    return edToStd(scratch_out_);
}

std::string DcsCodecAdapter::encodeSadlAirTrack(const AirTrack& trk) {
    ensureScratchFresh();
    if (!self_test_passed_ ||
        !parseOctal(trk.sender_tn_octal, 4u).has_value() ||
        !parseOctal(trk.track_tn_octal, 4u).has_value()) {
        return {};
    }
    const int spec_type =
        (trk.air_specific_type > 0 && trk.air_specific_type != 4093) ? trk.air_specific_type : 0;
    assignEdString(scratch_arg0_, trk.sender_tn_octal);
    assignEdString(scratch_arg1_, trk.track_tn_octal);
    assignEdString(scratch_out_, "");
    if (SADL_msgsPacker::packAirTrack(
            scratch_arg0_, scratch_arg1_, trk.platform, spec_type, trk.identity,
            trk.alt_ft, trk.lat_deg, trk.lon_deg,
            trk.course_deg, trk.speed_kt, scratch_out_) <= 0) {
        return {};
    }
    return edToStd(scratch_out_);
}

std::string DcsCodecAdapter::encodeSadlMiniSpi(const MiniSpi& spi) {
    ensureScratchFresh();
    if (!self_test_passed_ || !parseOctal(spi.fighter_sadl_tn_octal4, 4u).has_value()) {
        return {};
    }
    assignEdString(scratch_arg0_, spi.fighter_sadl_tn_octal4);
    assignEdString(scratch_out_, "");
    if (SADL_msgsPacker::packMiniSPI(
            scratch_arg0_, 1, 1, 0, 0, spi.lat_deg, spi.lon_deg, spi.alt_ft, scratch_out_) <= 0) {
        return {};
    }
    return edToStd(scratch_out_);
}

std::string DcsCodecAdapter::encodeL16AirPpli(const AirPpli& ppli) {
    ensureScratchFresh();
    if (!self_test_passed_) {
        return {};
    }
    const auto stn = parseOctal(ppli.tn_octal, 5u);
    if (!stn.has_value()) {
        return {};
    }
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
    if (TADIL_J::msgPacker::packAirPPLI(data, scratch_out_) <= 0) {
        return {};
    }
    return edToStd(scratch_out_);
}

std::string DcsCodecAdapter::encodeL16AirTrack(const AirTrack& trk, std::uint32_t track_tn5,
                                             int air_specific_type) {
    return formatTadilJ23(trk, track_tn5, air_specific_type);
}

std::string DcsCodecAdapter::encodeL16PlatformStatus(const PlatformStatus& status) {
    return formatTadilJ60(status);
}

std::string DcsCodecAdapter::encodeL16TargetSorting(const TargetSorting& sorting) {
    return formatTadilJ54(sorting);
}

}  // namespace dcs_bridge
