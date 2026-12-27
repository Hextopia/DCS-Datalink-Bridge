#include "rtti_checker.hpp"

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dcs_bridge {
namespace {

constexpr std::uint32_t kColSigRev1 = 1u;
constexpr std::uint32_t kMaxBaseClasses = 64u;
constexpr std::uint32_t kMaxSubobjectOffset = 0x100000u;
constexpr std::size_t kMaxDosHeaderOffset = 0x10000u;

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

bool isAligned(std::uintptr_t addr, std::size_t alignment) noexcept {
    return (addr % alignment) == 0u;
}

const void* rvaToPtr(
    const ModuleBounds& bounds,
    std::uint32_t rva,
    std::size_t len,
    std::size_t alignment) noexcept {
    if (rva == 0u || rva >= bounds.size || len == 0u || len > bounds.size - rva) {
        return nullptr;
    }
    const std::uintptr_t addr = bounds.base + static_cast<std::uintptr_t>(rva);
    if (!isAligned(addr, alignment)) {
        return nullptr;
    }
    const void* ptr = reinterpret_cast<const void*>(addr);
    return bounds.contains(ptr, len) ? ptr : nullptr;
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
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return {};
    }

    const auto lfanew = static_cast<std::size_t>(dos->e_lfanew);
    if (lfanew > kMaxDosHeaderOffset) {
        return {};
    }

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

bool hasMsvcRttiBase(
    const void* obj,
    const char* expected_mangled_type,
    const ModuleBounds& bounds,
    bool require_zero_offset) noexcept {
    if (obj == nullptr ||
        expected_mangled_type == nullptr ||
        expected_mangled_type[0] == '\0' ||
        bounds.base == 0u ||
        bounds.size == 0u) {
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
        !bounds.contains(reinterpret_cast<const void*>(col_addr), sizeof(MsvcRttiCompleteObjectLocator))) {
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
    if (img_base != bounds.base) {
        return false;
    }
    if (require_zero_offset && col->offset != 0u) {
        return false;
    }

    constexpr std::size_t kMinTypeDescSize = offsetof(MsvcTypeDescriptor, name) + 1u;
    if (rvaToPtr(bounds, col->pTypeDescriptor, kMinTypeDescSize, alignof(void*)) == nullptr) {
        return false;
    }

    const auto* chd = static_cast<const MsvcRttiClassHierarchyDescriptor*>(
        rvaToPtr(bounds, col->pClassDescriptor, sizeof(MsvcRttiClassHierarchyDescriptor), alignof(std::uint32_t)));
    if (chd == nullptr ||
        chd->signature != 0u ||
        chd->numBaseClasses == 0u ||
        chd->numBaseClasses > kMaxBaseClasses) {
        return false;
    }

    const std::size_t base_array_bytes =
        static_cast<std::size_t>(chd->numBaseClasses) * sizeof(std::uint32_t);
    const auto* base_class_array = static_cast<const std::uint32_t*>(
        rvaToPtr(bounds, chd->pBaseClassArray, base_array_bytes, alignof(std::uint32_t)));
    if (base_class_array == nullptr) {
        return false;
    }

    for (std::uint32_t i = 0u; i < chd->numBaseClasses; ++i) {
        const auto* bcd = static_cast<const MsvcRttiBaseClassDescriptor*>(
            rvaToPtr(bounds, base_class_array[i], sizeof(MsvcRttiBaseClassDescriptor), alignof(std::uint32_t)));
        if (bcd == nullptr) {
            return false;
        }

        const void* td_ptr = rvaToPtr(bounds, bcd->pTypeDescriptor, kMinTypeDescSize, alignof(void*));
        if (td_ptr == nullptr) {
            return false;
        }

        const std::uintptr_t name_rva =
            static_cast<std::uintptr_t>(bcd->pTypeDescriptor) + offsetof(MsvcTypeDescriptor, name);
        const std::size_t max_name_bytes = static_cast<std::size_t>(bounds.size - name_rva);
        const char* name = reinterpret_cast<const char*>(img_base + name_rva);

        if (expected_len + 1u <= max_name_bytes &&
            std::memcmp(name, expected_mangled_type, expected_len + 1u) == 0) {
            if (require_zero_offset && (bcd->mdisp != 0 || bcd->pdisp != -1)) {
                continue;
            }
            return true;
        }
    }

    return false;
}

bool isMovingObjectRtti(const void* vi_obj) noexcept {
    if (vi_obj == nullptr) {
        return false;
    }
    const void* vptr = *reinterpret_cast<const void* const*>(vi_obj);
    if (vptr == nullptr) {
        return false;
    }
    const ModuleBounds bounds = queryModuleBoundsForAddress(vptr);
    return hasMsvcRttiBase(vi_obj, ".?AVMovingObject@@", bounds);
}

}  // namespace dcs_bridge
