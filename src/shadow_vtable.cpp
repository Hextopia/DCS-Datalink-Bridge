#include "shadow_vtable.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstdint>
#include <utility>

namespace dcs_bridge {
namespace {

constexpr std::size_t kMaxScanSlots = 32u;
constexpr std::size_t kMaxTableSlots = 256u;

bool isExecutableCodePointer(const void* addr) noexcept {
    if (addr == nullptr) {
        return false;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(addr, &mbi, sizeof(mbi)) == 0u || mbi.State != MEM_COMMIT) {
        return false;
    }
    const DWORD prot = mbi.Protect;
    if ((prot & (PAGE_GUARD | PAGE_NOACCESS)) != 0u) {
        return false;
    }
    constexpr DWORD kExecMask =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (prot & kExecMask) != 0u;
}

}  // namespace

ShadowVtableHook::~ShadowVtableHook() noexcept {
    restore();
}

ShadowVtableHook::ShadowVtableHook(ShadowVtableHook&& other) noexcept
    : obj_(std::exchange(other.obj_, nullptr)),
      orig_vftable_(std::exchange(other.orig_vftable_, nullptr)),
      original_fn_(std::exchange(other.original_fn_, nullptr)),
      hooked_slot_(std::exchange(other.hooked_slot_, 0u)),
      owning_(std::exchange(other.owning_, false)),
      shadow_(std::move(other.shadow_)) {
    std::vector<void*>{}.swap(other.shadow_);
}

ShadowVtableHook& ShadowVtableHook::operator=(ShadowVtableHook&& other) noexcept {
    if (this != &other) {
        restore();
        obj_ = std::exchange(other.obj_, nullptr);
        orig_vftable_ = std::exchange(other.orig_vftable_, nullptr);
        original_fn_ = std::exchange(other.original_fn_, nullptr);
        hooked_slot_ = std::exchange(other.hooked_slot_, 0u);
        owning_ = std::exchange(other.owning_, false);
        shadow_ = std::move(other.shadow_);
        std::vector<void*>{}.swap(other.shadow_);
    }
    return *this;
}

bool ShadowVtableHook::install(
    void* obj,
    void* target_fn,
    void* detour_fn,
    const ModuleBounds& owner_bounds,
    bool owning_mode) noexcept {
    if (isInstalled() ||
        obj == nullptr ||
        target_fn == nullptr ||
        detour_fn == nullptr ||
        owner_bounds.base == 0u ||
        owner_bounds.size == 0u) {
        return false;
    }

    void** orig_vftable = *reinterpret_cast<void***>(obj);
    if (orig_vftable == nullptr ||
        reinterpret_cast<std::uintptr_t>(orig_vftable) < sizeof(void*) ||
        !owner_bounds.contains(orig_vftable - 1, sizeof(void*)) ||
        !owner_bounds.contains(orig_vftable, sizeof(void*))) {
        return false;
    }

    std::size_t table_len = 0u;
    while (table_len < kMaxTableSlots) {
        const void* const* entry_addr = orig_vftable + table_len;
        if (!owner_bounds.contains(entry_addr, sizeof(void*))) {
            break;
        }
        const void* entry = *entry_addr;
        if (!isExecutableCodePointer(entry)) {
            break;
        }
        ++table_len;
    }

    const std::size_t scan_limit = (table_len < kMaxScanSlots) ? table_len : kMaxScanSlots;
    std::size_t found_slot = scan_limit;
    for (std::size_t i = 0u; i < scan_limit; ++i) {
        if (orig_vftable[i] == target_fn) {
            found_slot = i;
            break;
        }
    }
    if (found_slot >= scan_limit) {
        return false;
    }

    std::vector<void*> shadow;
    try {
        shadow.resize(table_len + 1u);
    } catch (...) {
        return false;
    }

    shadow[0] = orig_vftable[-1];
    for (std::size_t i = 0u; i < table_len; ++i) {
        shadow[1u + i] = orig_vftable[i];
    }
    shadow[1u + found_slot] = detour_fn;

    obj_ = obj;
    orig_vftable_ = orig_vftable;
    original_fn_ = target_fn;
    hooked_slot_ = found_slot;
    owning_ = owning_mode;
    shadow_ = std::move(shadow);

    *reinterpret_cast<void***>(obj_) = shadow_.data() + 1;
    return true;
}

void ShadowVtableHook::restore() noexcept {
    if (obj_ != nullptr && orig_vftable_ != nullptr) {
        *reinterpret_cast<void***>(obj_) = orig_vftable_;
    }
    std::vector<void*>{}.swap(shadow_);
    obj_ = nullptr;
    orig_vftable_ = nullptr;
    original_fn_ = nullptr;
    hooked_slot_ = 0u;
    owning_ = false;
}

bool ShadowVtableHook::isInstalled() const noexcept {
    return obj_ != nullptr && orig_vftable_ != nullptr && !shadow_.empty();
}

bool ShadowVtableHook::isOwning() const noexcept {
    return isInstalled() && owning_;
}

void* ShadowVtableHook::originalFn() const noexcept {
    return isInstalled() ? original_fn_ : nullptr;
}

std::size_t ShadowVtableHook::hookedSlot() const noexcept {
    return isInstalled() ? hooked_slot_ : 0u;
}

}  // namespace dcs_bridge
