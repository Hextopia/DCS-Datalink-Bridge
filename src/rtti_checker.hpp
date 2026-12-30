#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
namespace dcs_bridge {
struct ModuleBounds {
    std::uintptr_t base = 0;
    std::uintptr_t size = 0;
    bool contains(const void* ptr, std::size_t len = sizeof(void*)) const noexcept {
        if (!base || !size || !ptr) return false;
        const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
        return addr >= base && (addr - base) < size && len <= (size - (addr - base));
    }
};
namespace rtti_detail {
constexpr std::uint32_t kColSigRev1 = 1u, kMaxBaseClasses = 64u, kMaxSubobjectOffset = 0x100000u;
constexpr std::size_t kMaxDosHeaderOffset = 0x10000u, kRttiCacheSize = 256u;
struct RttiCacheEntry { const void* vptr = nullptr; bool is_moving_object = false; };
struct MsvcTypeDescriptor { const void* pVFTable; void* spare; char name[1]; };
struct MsvcBaseClassDescriptor {
    std::uint32_t pTypeDescriptor, numContainedBases;
    std::int32_t mdisp, pdisp, vdisp;
    std::uint32_t attributes, pClassDescriptor;
};
struct MsvcClassHierarchyDescriptor {
    std::uint32_t signature, attributes, numBaseClasses, pBaseClassArray;
};
struct MsvcCompleteObjectLocator {
    std::uint32_t signature, offset, cdOffset, pTypeDescriptor, pClassDescriptor, pSelf;
};
static_assert(sizeof(RttiCacheEntry) == 16);
static_assert(sizeof(MsvcCompleteObjectLocator) == 24);
static_assert(sizeof(MsvcClassHierarchyDescriptor) == 16);
static_assert(sizeof(MsvcBaseClassDescriptor) == 28);
static_assert(offsetof(MsvcTypeDescriptor, name) == 16);
// Accessed strictly on DCS's main simulation thread.
inline std::array<RttiCacheEntry, kRttiCacheSize> g_rtti_cache{};
// Isolated SEH helper with zero C++ destructible locals for clean /EHsc compilation.
inline bool tryReadVptr(const void* p, const void*& out_vptr) noexcept {
    if (!p) return false;
    __try {
        out_vptr = *reinterpret_cast<const void* const*>(p);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
template <typename T>
inline const T* rvaTo(const ModuleBounds& b, std::uint32_t rva, std::size_t n = 1u) noexcept {
    const std::size_t len = sizeof(T) * n;
    if (!rva || rva >= b.size || !len || len > b.size - rva) return nullptr;
    const std::uintptr_t addr = b.base + static_cast<std::uintptr_t>(rva);
    if ((addr % alignof(T)) != 0u) return nullptr;
    const void* ptr = reinterpret_cast<const void*>(addr);
    return b.contains(ptr, len) ? static_cast<const T*>(ptr) : nullptr;
}
inline bool hasMemoryProtection(const void* addr, std::size_t len, DWORD mask) noexcept {
    if (!addr || !len) return false;
    const auto start = reinterpret_cast<std::uintptr_t>(addr);
    if (start > (std::uintptr_t(-1) - len)) return false;
    for (std::uintptr_t cur = start, end = start + len; cur < end;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) ||
            mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0u ||
            (mbi.Protect & mask) == 0u) {
            return false;
        }
        const auto region_end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (region_end <= cur) return false;
        cur = region_end;
    }
    return true;
}
}  // namespace rtti_detail
inline ModuleBounds queryModuleBoundsForAddress(const void* addr) noexcept {
    if (!addr) return {};
    HMODULE hmod = nullptr;
    constexpr DWORD kFlags =
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
    if (!GetModuleHandleExA(kFlags, reinterpret_cast<LPCSTR>(addr), &hmod) || !hmod) return {};
    const auto base = reinterpret_cast<std::uintptr_t>(hmod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        static_cast<std::size_t>(dos->e_lfanew) > rtti_detail::kMaxDosHeaderOffset) return {};
    const auto lfanew = static_cast<std::size_t>(dos->e_lfanew);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return {};
    const auto size = static_cast<std::uintptr_t>(nt->OptionalHeader.SizeOfImage);
    const ModuleBounds b{base, size};
    return (size >= lfanew + sizeof(IMAGE_NT_HEADERS64) && b.contains(addr, 1u)) ? b : ModuleBounds{};
}
inline bool isReadableMemory(const void* addr, std::size_t len) noexcept {
    constexpr DWORD kRead = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                            PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return rtti_detail::hasMemoryProtection(addr, len, kRead);
}
inline bool isExecutableCodePointer(const void* addr) noexcept {
    constexpr DWORD kExec =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return rtti_detail::hasMemoryProtection(addr, 1u, kExec);
}
inline void clearRttiCache() noexcept { rtti_detail::g_rtti_cache.fill({}); }
inline bool hasMsvcRttiBase(const void* obj, const char* expected_mangled_type,
                            const ModuleBounds& bounds, bool require_zero_offset = true) noexcept {
    using namespace rtti_detail;
    if (!obj || !expected_mangled_type || !expected_mangled_type[0] || !bounds.base ||
        !bounds.size || !isReadableMemory(obj, sizeof(void*))) return false;
    const std::size_t exp_len = std::strlen(expected_mangled_type);
    if (exp_len >= bounds.size) return false;
    void* const* vptr = *reinterpret_cast<void* const* const*>(obj);
    if (!vptr || reinterpret_cast<std::uintptr_t>(vptr) < sizeof(void*) ||
        !bounds.contains(vptr - 1, sizeof(void*)) || !bounds.contains(vptr, sizeof(void*))) {
        return false;
    }
    const auto col_addr = reinterpret_cast<std::uintptr_t>(vptr[-1]);
    if ((col_addr % alignof(std::uint32_t)) != 0u ||
        !bounds.contains(reinterpret_cast<const void*>(col_addr),
                         sizeof(MsvcCompleteObjectLocator))) return false;
    const auto* col = reinterpret_cast<const MsvcCompleteObjectLocator*>(col_addr);
    if (col->signature != kColSigRev1 || col->offset > kMaxSubobjectOffset ||
        col->cdOffset > kMaxSubobjectOffset || !col->pSelf ||
        col_addr < static_cast<std::uintptr_t>(col->pSelf)) return false;
    const std::uintptr_t img_base = col_addr - static_cast<std::uintptr_t>(col->pSelf);
    if (img_base != bounds.base || (require_zero_offset && col->offset != 0u)) return false;
    const auto* chd = rvaTo<MsvcClassHierarchyDescriptor>(bounds, col->pClassDescriptor);
    if (!chd || chd->signature || !chd->numBaseClasses || chd->numBaseClasses > kMaxBaseClasses) {
        return false;
    }
    const auto* bca = rvaTo<std::uint32_t>(bounds, chd->pBaseClassArray, chd->numBaseClasses);
    if (!bca) return false;
    constexpr std::size_t kMinTd = offsetof(MsvcTypeDescriptor, name) + 1u;
    for (std::uint32_t i = 0u; i < chd->numBaseClasses; ++i) {
        const auto* bcd = rvaTo<MsvcBaseClassDescriptor>(bounds, bca[i]);
        if (!bcd || !rvaTo<std::byte>(bounds, bcd->pTypeDescriptor, kMinTd)) return false;
        const std::uintptr_t nrva = static_cast<std::uintptr_t>(bcd->pTypeDescriptor) +
                                    offsetof(MsvcTypeDescriptor, name);
        if (exp_len + 1u > static_cast<std::size_t>(bounds.size - nrva)) continue;
        const char* name = reinterpret_cast<const char*>(img_base + nrva);
        if (std::memcmp(name, expected_mangled_type, exp_len + 1u) != 0) continue;
        if (bcd->pdisp < 0 && bcd->mdisp >= 0 &&
            static_cast<std::uint32_t>(bcd->mdisp) == col->offset) return true;
    }
    return false;
}
inline bool isMovingObjectRtti(const void* vi_obj) noexcept {
    using namespace rtti_detail;
    const void* vptr = nullptr;
    if (!tryReadVptr(vi_obj, vptr) || !vptr) return false;
    const auto addr = reinterpret_cast<std::uintptr_t>(vptr);
    const std::size_t idx = static_cast<std::size_t>((addr >> 3) ^ (addr >> 11)) & (kRttiCacheSize - 1u);
    if (g_rtti_cache[idx].vptr == vptr) return g_rtti_cache[idx].is_moving_object;
    const ModuleBounds b = queryModuleBoundsForAddress(vptr);
    if (!b.base || !b.size) return false;
    const bool is_mo = hasMsvcRttiBase(vi_obj, ".?AVMovingObject@@", b, false);
    g_rtti_cache[idx] = {vptr, is_mo};
    return is_mo;
}
}  // namespace dcs_bridge
