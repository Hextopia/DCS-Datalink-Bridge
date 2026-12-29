#pragma once

#include <cstddef>
#include <cstdint>

namespace dcs_bridge {

struct ModuleBounds {
    std::uintptr_t base = 0;
    std::uintptr_t size = 0;

    bool contains(const void* ptr, std::size_t len = sizeof(void*)) const noexcept;
};

ModuleBounds queryModuleBoundsForAddress(const void* addr) noexcept;

bool isReadableMemory(const void* addr, std::size_t len) noexcept;
bool isExecutableCodePointer(const void* addr) noexcept;

void clearRttiCache() noexcept;

bool hasMsvcRttiBase(
    const void* obj,
    const char* expected_mangled_type,
    const ModuleBounds& bounds,
    bool require_zero_offset = false) noexcept;

bool isMovingObjectRtti(const void* vi_obj) noexcept;

}  // namespace dcs_bridge
