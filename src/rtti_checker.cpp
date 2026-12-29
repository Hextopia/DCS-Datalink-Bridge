#include "rtti_checker.hpp"

#include <Windows.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dcs_bridge {
namespace {

constexpr std::uint32_t kColSigRev1 = 1u;
constexpr std::uint32_t kMaxBaseClasses = 64u;
constexpr std::uint32_t kMaxSubobjectOffset = 0x100000u;
constexpr std::size_t kMaxDosHeaderOffset = 0x10000u;
constexpr std::size_t kRttiCacheSize = 256u;

struct RttiCacheEntry {
    const void* vptr = nullptr;
    std::uintptr_t mod_base = 0u;
    bool is_moving_object = false;
};

// Accessed strictly on DCS's main simulation thread (no background threads).
std::array<RttiCacheEntry, kRttiCacheSize> g_rtti_cache{};

std::size_t rttiCacheIndex(const void* vptr) noexcept {
    const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(vptr);
    return static_cast<std::size_t>((addr >> 3) ^ (addr >> 11)) & (kRttiCacheSize - 1u);
}

struct MsvcTypeDescriptor {
    const void* pVFTable;
    void* spare;
    char name[1];
};

struct MsvcRttiBaseClassDescriptor {
    std::uint32_t pTypeDescriptor;
    std::uint32_t numContainedBases;
    std::int32_t mdisp;
    std::int32_t pdisp;
    std::int32_t vdisp;
    std::uint32_t attributes;
    std::uint32_t pClassDescriptor;
};

struct MsvcRttiClassHierarchyDescriptor {
    std::uint32_t signature;
    std::uint32_t attributes;
    std::uint32_t numBaseClasses;
    std::uint32_t pBaseClassArray;
};

struct MsvcRttiCompleteObjectLocator {
    std::uint32_t signature;
    std::uint32_t offset;
    std::uint32_t cdOffset;
    std::uint32_t pTypeDescriptor;
    std::uint32_t pClassDescriptor;
    std::uint32_t pSelf;
};

static_assert(sizeof(MsvcRttiCompleteObjectLocator) == 24);
static_assert(sizeof(MsvcRttiClassHierarchyDescriptor) == 16);
static_assert(sizeof(MsvcRttiBaseClassDescriptor) == 28);
static_assert(offsetof(MsvcTypeDescriptor, name) == 16);

enum class RttiOffsetMode {
    AnyOffset,
    ZeroOffsetOnly,
    SameSubobjectAddress,
};

bool isAligned(std::uintptr_t addr, std::size_t alignment) noexcept {
    return (addr % alignment) == 0u;
}

template <typename T>
const T* rvaTo(const ModuleBounds& bounds, std::uint32_t rva, std::size_t count = 1u) noexcept {
    const std::size_t len = sizeof(T) * count;
    if (rva == 0u || rva >= bounds.size || len == 0u || len > bounds.size - rva) {
        return nullptr;
    }
    const std::uintptr_t addr = bounds.base + static_cast<std::uintptr_t>(rva);
    if ((addr % alignof(T)) != 0u) {
        return nullptr;
    }
    const void* ptr = reinterpret_cast<const void*>(addr);
    return bounds.contains(ptr, len) ? static_cast<const T*>(ptr) : nullptr;
}

bool matchMsvcRttiBase(const void* obj, const char* expected_mangled_type,
                       const ModuleBounds& bounds, RttiOffsetMode mode) noexcept {
    if (obj == nullptr || expected_mangled_type == nullptr ||
        expected_mangled_type[0] == '\0' || bounds.base == 0u || bounds.size == 0u ||
        !isReadableMemory(obj, sizeof(void*))) {
        return false;
    }
    const std::size_t expected_len = std::strlen(expected_mangled_type);
    if (expected_len >= bounds.size) {
        return false;
    }
    void* const* vptr = *reinterpret_cast<void* const* const*>(obj);
    if (vptr == nullptr ||
        reinterpret_cast<std::uintptr_t>(vptr) < sizeof(void*) ||
        !bounds.contains(vptr - 1, sizeof(void*)) ||
        !bounds.contains(vptr, sizeof(void*))) {
        return false;
    }
    const auto col_addr = reinterpret_cast<std::uintptr_t>(vptr[-1]);
    if (!isAligned(col_addr, alignof(std::uint32_t)) ||
        !bounds.contains(reinterpret_cast<const void*>(col_addr),
                         sizeof(MsvcRttiCompleteObjectLocator))) {
        return false;
    }
    const auto* col = reinterpret_cast<const MsvcRttiCompleteObjectLocator*>(col_addr);
    if (col->signature != kColSigRev1 ||
        col->offset > kMaxSubobjectOffset ||
        col->cdOffset > kMaxSubobjectOffset ||
        col->pSelf == 0u ||
        col_addr < static_cast<std::uintptr_t>(col->pSelf)) {
        return false;
    }
    const std::uintptr_t img_base = col_addr - static_cast<std::uintptr_t>(col->pSelf);
    if (img_base != bounds.base ||
        (mode == RttiOffsetMode::ZeroOffsetOnly && col->offset != 0u)) {
        return false;
    }
    constexpr std::size_t kMinTypeDescSize = offsetof(MsvcTypeDescriptor, name) + 1u;
    if (rvaTo<std::byte>(bounds, col->pTypeDescriptor, kMinTypeDescSize) == nullptr) {
        return false;
    }
    const auto* chd = rvaTo<MsvcRttiClassHierarchyDescriptor>(bounds, col->pClassDescriptor);
    if (chd == nullptr || chd->signature != 0u ||
        chd->numBaseClasses == 0u || chd->numBaseClasses > kMaxBaseClasses) {
        return false;
    }
    const auto* base_class_array =
        rvaTo<std::uint32_t>(bounds, chd->pBaseClassArray, chd->numBaseClasses);
    if (base_class_array == nullptr) {
        return false;
    }

    const auto* const complete_obj = reinterpret_cast<const std::byte*>(obj) - col->offset;
    for (std::uint32_t i = 0u; i < chd->numBaseClasses; ++i) {
        const auto* bcd = rvaTo<MsvcRttiBaseClassDescriptor>(bounds, base_class_array[i]);
        if (bcd == nullptr ||
            rvaTo<std::byte>(bounds, bcd->pTypeDescriptor, kMinTypeDescSize) == nullptr) {
            return false;
        }
        const std::uintptr_t name_rva =
            static_cast<std::uintptr_t>(bcd->pTypeDescriptor) + offsetof(MsvcTypeDescriptor, name);
        const std::size_t max_name_bytes = static_cast<std::size_t>(bounds.size - name_rva);
        const char* name = reinterpret_cast<const char*>(img_base + name_rva);
        if (expected_len + 1u > max_name_bytes ||
            std::memcmp(name, expected_mangled_type, expected_len + 1u) != 0) {
            continue;
        }

        if (mode == RttiOffsetMode::ZeroOffsetOnly) {
            if (bcd->mdisp == 0 && bcd->pdisp == -1) {
                return true;
            }
            continue;
        }
        if (mode == RttiOffsetMode::SameSubobjectAddress) {
            std::ptrdiff_t mo_offset = -1;
            if (bcd->pdisp < 0) {
                mo_offset = static_cast<std::ptrdiff_t>(bcd->mdisp);
            } else {
                const auto* const vbptr = complete_obj + bcd->pdisp;
                if (!isReadableMemory(vbptr, sizeof(void*))) {
                    continue;
                }
                const auto* const vbtable = *reinterpret_cast<const std::byte* const*>(vbptr);
                if (vbtable == nullptr ||
                    !isReadableMemory(vbtable + bcd->vdisp, sizeof(std::int32_t))) {
                    continue;
                }
                std::int32_t vbase_disp = 0;
                std::memcpy(&vbase_disp, vbtable + bcd->vdisp, sizeof(vbase_disp));
                mo_offset = static_cast<std::ptrdiff_t>(bcd->pdisp) +
                            static_cast<std::ptrdiff_t>(vbase_disp) +
                            static_cast<std::ptrdiff_t>(bcd->mdisp);
            }
            if (mo_offset < 0 || static_cast<std::uint32_t>(mo_offset) != col->offset) {
                continue;
            }
        }
        return true;
    }
    return false;
}

bool hasMemoryProtection(const void* addr, std::size_t len, DWORD mask) noexcept {
    if (addr == nullptr || len == 0u) {
        return false;
    }
    const auto start = reinterpret_cast<std::uintptr_t>(addr);
    if (start > (std::uintptr_t(-1) - len)) {
        return false;
    }
    std::uintptr_t cur = start;
    const std::uintptr_t end = start + len;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0u ||
            mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
            (mbi.Protect & mask) == 0u) {
            return false;
        }
        const auto region_end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (region_end <= cur) {
            return false;
        }
        cur = region_end;
    }
    return true;
}

}  // namespace

bool ModuleBounds::contains(const void* ptr, std::size_t len) const noexcept {
    if (base == 0u || size == 0u || ptr == nullptr) {
        return false;
    }
    const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
    if (addr < base) {
        return false;
    }
    const std::uintptr_t offset = addr - base;
    return offset < size && len <= (size - offset);
}

ModuleBounds queryModuleBoundsForAddress(const void* addr) noexcept {
    if (addr == nullptr) {
        return {};
    }
    HMODULE hmod = nullptr;
    const BOOL ok = GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCSTR>(addr),
        &hmod);
    if (!ok || hmod == nullptr) {
        return {};
    }
    const auto base = reinterpret_cast<std::uintptr_t>(hmod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        static_cast<std::size_t>(dos->e_lfanew) > kMaxDosHeaderOffset) {
        return {};
    }
    const auto lfanew = static_cast<std::size_t>(dos->e_lfanew);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return {};
    }
    const std::uintptr_t size = static_cast<std::uintptr_t>(nt->OptionalHeader.SizeOfImage);
    if (size < lfanew + sizeof(IMAGE_NT_HEADERS64)) {
        return {};
    }
    const ModuleBounds bounds{base, size};
    return bounds.contains(addr, 1u) ? bounds : ModuleBounds{};
}

bool hasMsvcRttiBase(const void* obj, const char* expected_mangled_type,
                     const ModuleBounds& bounds, bool require_zero_offset) noexcept {
    return matchMsvcRttiBase(obj, expected_mangled_type, bounds,
                             require_zero_offset ? RttiOffsetMode::ZeroOffsetOnly
                                                 : RttiOffsetMode::AnyOffset);
}

bool isReadableMemory(const void* addr, std::size_t len) noexcept {
    constexpr DWORD kReadMask =
        PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
        PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return hasMemoryProtection(addr, len, kReadMask);
}

bool isExecutableCodePointer(const void* addr) noexcept {
    constexpr DWORD kExecMask =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return hasMemoryProtection(addr, 1u, kExecMask);
}

void clearRttiCache() noexcept {
    g_rtti_cache.fill(RttiCacheEntry{});
}

bool isMovingObjectRtti(const void* vi_obj) noexcept {
    if (vi_obj == nullptr || !isReadableMemory(vi_obj, sizeof(void*))) {
        return false;
    }
    const void* vptr = *reinterpret_cast<void* const* const*>(vi_obj);
    if (vptr == nullptr) {
        return false;
    }
    const std::size_t idx = rttiCacheIndex(vptr);
    const RttiCacheEntry& cached = g_rtti_cache[idx];
    if (cached.vptr == vptr && cached.mod_base != 0u) {
        return cached.is_moving_object;
    }
    const ModuleBounds bounds = queryModuleBoundsForAddress(vptr);
    if (bounds.base == 0u || bounds.size == 0u) {
        return false;
    }
    const bool is_mo = matchMsvcRttiBase(vi_obj, ".?AVMovingObject@@", bounds,
                                         RttiOffsetMode::SameSubobjectAddress);
    g_rtti_cache[idx] = RttiCacheEntry{vptr, bounds.base, is_mo};
    return is_mo;
}

}  // namespace dcs_bridge
