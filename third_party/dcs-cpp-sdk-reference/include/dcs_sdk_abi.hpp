// Binary-verified Win64 MSVC C++20 ABI definitions for DCS World 2.9.x (bin-mt).
#pragma once
#if !defined(_MSC_VER) || !defined(_M_X64)
#error "DCS World C++ SDK requires 64-bit MSVC ABI (_MSC_VER && _M_X64)."
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstddef>
#include <cstdint>

#define DCS_DLLIMPORT __declspec(dllimport)
struct lua_State;
using ObjectID = std::uint32_t;  // MovingObject + 0x1C

// osg::Vec* are mangled as 'class' ('V'), NOT 'struct' ('U').
namespace osg {
class Vec3f { public: float x, y, z; };
class Vec3d { public: double x, y, z; };
}  // namespace osg
static_assert(sizeof(osg::Vec3f) == 12, "osg::Vec3f size mismatch");
static_assert(sizeof(osg::Vec3d) == 24, "osg::Vec3d size mismatch");

namespace ed {
template <typename T>
class allocator {
public:
    using value_type = T;
    allocator() noexcept = default;
    template <typename U> allocator(const allocator<U>&) noexcept {}
    T* allocate(size_t n);
    void deallocate(T* p, size_t n) noexcept;
};
// ed::string: 32-byte MSVC Release SSO-15 layout.
template <typename CharT = char>
class basic_string {
public:
    union { CharT sso_buf[16]; CharT* heap_ptr; } storage{};
    size_t length = 0;
    size_t capacity = 15;
    basic_string() noexcept { storage.sso_buf[0] = CharT(0); }
    // Non-trivial dtor forces MSVC x64 sret hidden-pointer ABI on return-by-value.
    ~basic_string() noexcept {}
    const CharT* c_str() const noexcept { return (capacity <= 15) ? storage.sso_buf : storage.heap_ptr; }
    [[nodiscard]] const CharT* data() const noexcept { return c_str(); }
    size_t size() const noexcept { return length; }
    bool empty() const noexcept { return length == 0; }
};
using string = basic_string<char>;
static_assert(sizeof(string) == 0x20, "ed::string must be 32 bytes");
static_assert(alignof(string) == 8, "ed::string must be 8-byte aligned");
template <typename T> struct list_node { list_node<T>* next; list_node<T>* prev; T value; };
template <typename T, typename Alloc = allocator<T>>
class list { public: list_node<T>* head = nullptr; size_t size = 0; };
static_assert(sizeof(list<void*>) == 0x10, "ed::list header must be 16 (0x10) bytes");
}  // namespace ed

namespace dcs {
inline void pinCurrentModule(const void* addr) noexcept {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(addr), &self);
}
}  // namespace dcs

class MovingObject;
class IwTransiver;
class wCommunicator;

// 24-byte intrusive smart link (edCore.dll LinkBase / cPointerTemplate<MovingObject>).
template <typename T> class cPointerTemplate { public: std::byte _storage[0x18]{}; };
static_assert(sizeof(cPointerTemplate<MovingObject>) == 0x18, "cPointerTemplate must be 0x18 bytes");

enum wCommNetFlag : std::uint32_t {
    COMM_NET_FLAG_NULL = 0,
    COMM_NET_FLAG_DATALINK = 1u << 10,  // 0x400: stock SADL & Link-16 traffic
};
using wCommNetFlags = std::uint32_t;

enum DatalinkTypes : int {
    DATALINK_TYPE_SADL = 1,    // 422.75 MHz, 20 kHz BW, AM
    DATALINK_TYPE_LINK16 = 2,  // 1092.5 MHz, 3 MHz BW, 100 W, AM
};

// Mangled tag: Udatalink_msg@@
struct alignas(8) datalink_msg {
    ObjectID senderID{0};             // +0x00: World ObjectID of sender
    std::byte _unknown_0x04[0x71]{};  // +0x04..+0x74: Legacy geometric fields
    bool is_text_info{false};         // +0x75: true for Link-16/SADL/IDM text payloads
    std::byte _pad_0x76[0x02]{};      // +0x76..+0x77: Alignment padding
    ed::string message{};             // +0x78..+0x97: Internal ASCII CSV payload
    std::byte _unknown_0x98[0x08]{};  // +0x98: localOnly; +0x9C: IDM net_mask
};

#pragma warning(push)
#pragma warning(disable : 4197 4644)
static_assert(sizeof(datalink_msg) == 0xA0, "datalink_msg MUST be 160 (0xA0) bytes");
static_assert(alignof(datalink_msg) == 8, "datalink_msg MUST be 8-byte aligned");
static_assert(offsetof(datalink_msg, senderID) == 0x00, "datalink_msg::senderID must be at +0x00");
static_assert(offsetof(datalink_msg, is_text_info) == 0x75, "datalink_msg::is_text_info at +0x75");
static_assert(offsetof(datalink_msg, message) == 0x78, "datalink_msg::message must be at +0x78");
using datalink_msgs_queue = ed::list<datalink_msg>;
static_assert(sizeof(ed::list_node<datalink_msg>) == 0xB0, "list_node<datalink_msg> must be 0xB0");
static_assert(offsetof(ed::list_node<datalink_msg>, value) == 0x10, "node value must be at +0x10");
static_assert(sizeof(datalink_msgs_queue) == 0x10, "datalink_msgs_queue header must be 0x10");
#pragma warning(pop)

class IwDatalinkTerminal {
public:
    virtual ~IwDatalinkTerminal() = default;
};

class alignas(8) DlinkNetSendTransiverStatusCmn {
public:
    virtual ~DlinkNetSendTransiverStatusCmn();
    std::byte _unknown_0x08[0x20]{};
};
static_assert(sizeof(DlinkNetSendTransiverStatusCmn) == 0x28, "StatusCmn must be 0x28 bytes");

class alignas(16) wDatalinkCommunicator : public IwDatalinkTerminal {
public:
    static constexpr std::size_t kTransiverOwnerSize = 0x2B8;
    std::byte _unknown_0x008[0x2E8]{};  // +0x008..+0x2EF: Terminal & embedded Communicator
    datalink_msgs_queue msgs_queue_{};  // +0x2F0..+0x2FF: 100-entry bounded queue
    std::byte _unknown_0x300[0x040]{};  // +0x300..+0x33F: IwTransiver* & trailing fields
};
static_assert(sizeof(wDatalinkCommunicator) == 0x340, "wDatalinkCommunicator must be 0x340 bytes");

class wCommMail {
public:
    DCS_DLLIMPORT static void sendDlnkMessage(unsigned int unitObjectId,
                                              unsigned char datalinkTypeSlot,
                                              const datalink_msg& msg, int destHostId);
};

namespace TADIL_J {
enum ExtensionMessage : int;
enum DataElement : int;
struct Kinematics {
    double altitude_ft{}, latitude_deg{}, longitude_deg{}, course_deg{}, speed_knots{};
    ObjectID object_id{};  // +0x28
    std::uint32_t padding{};
};
static_assert(sizeof(Kinematics) == 48 && offsetof(Kinematics, object_id) == 40, "Kinematics");
struct DataAirTrack { Kinematics motion{}; std::byte trailing[48]{}; };
static_assert(sizeof(DataAirTrack) == 96, "TADIL_J::DataAirTrack must be 96 bytes");
struct DataAirPPLI {
    Kinematics motion{};               // +0x00..+0x2F
    std::uint64_t callsign_length{3};  // +0x30
    char callsign[8]{};                // +0x38
    char callsign_number{};            // +0x40
    char padding[7]{};                 // +0x41..+0x47
    std::uint64_t field139{};          // +0x48
    bool field6{};                     // +0x50
    char padding2[7]{};                // +0x51..+0x57
    std::uint64_t track_number{};      // +0x58
};
static_assert(sizeof(DataAirPPLI) == 96 && offsetof(DataAirPPLI, callsign) == 56, "DataAirPPLI");
static_assert(offsetof(DataAirPPLI, callsign_number) == 64 &&
              offsetof(DataAirPPLI, field139) == 72, "DataAirPPLI mid");
static_assert(offsetof(DataAirPPLI, field6) == 80 &&
              offsetof(DataAirPPLI, track_number) == 88, "DataAirPPLI tail");
class msgParser {
public:
    using DataElement = ::TADIL_J::DataElement;
    DCS_DLLIMPORT static bool parse(const ed::string& csv_msg);
    DCS_DLLIMPORT static const int getInt(::TADIL_J::DataElement elem);
};
class msgPacker {
public:
    using DataAirPPLI = ::TADIL_J::DataAirPPLI;
    DCS_DLLIMPORT static int packAirPPLI(const ::TADIL_J::DataAirPPLI& ppli, ed::string& out_csv);
    DCS_DLLIMPORT static int unpackAirPPLI(::TADIL_J::DataAirPPLI& out_ppli);
    DCS_DLLIMPORT static int unpackFreeText(ed::string& out_text);
};
DCS_DLLIMPORT ExtensionMessage parseExtensionMessage(const ed::string& free_text,
                                                     ed::string& out_body);
// No parse-error return; validate 11 finite CSV numbers before calling!
DCS_DLLIMPORT void extract_FighterToFighterAirTrack(const ed::string& body_csv_11_nums,
                                                    DataAirTrack& out_track);
}  // namespace TADIL_J
