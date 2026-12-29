#include "shadow_vtable.hpp"

#include <cstdint>
#include <utility>

namespace dcs_bridge {
namespace {

constexpr std::size_t kMaxScanSlots = 32u;
constexpr std::size_t kMaxTableSlots = 256u;

std::size_t findSlot(void* const* orig_vftable, std::size_t table_len,
                     void* target_fn, std::size_t skip_slot = kMaxTableSlots) noexcept {
    const std::size_t scan_limit = (table_len < kMaxScanSlots) ? table_len : kMaxScanSlots;
    for (std::size_t i = 0u; i < scan_limit; ++i) {
        if (i != skip_slot && orig_vftable[i] == target_fn) {
            return i;
        }
    }
    return scan_limit;
}

}  // namespace

ShadowVtableHook::~ShadowVtableHook() noexcept {
    restore();
}

ShadowVtableHook::ShadowVtableHook(ShadowVtableHook&& other) noexcept {
    *this = std::move(other);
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

    const std::size_t found_slot = findSlot(orig_vftable, table_len, target_fn);
    if (found_slot >= ((table_len < kMaxScanSlots) ? table_len : kMaxScanSlots)) {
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

bool ShadowVtableHook::hookAdditionalSlot(
    void* target_fn,
    void* detour_fn,
    void** out_orig_fn) noexcept {
    if (out_orig_fn != nullptr) {
        *out_orig_fn = nullptr;
    }
    if (!isInstalled() || target_fn == nullptr || detour_fn == nullptr) {
        return false;
    }
    const std::size_t table_len = shadow_.size() - 1u;
    const std::size_t slot = findSlot(orig_vftable_, table_len, target_fn, hooked_slot_);
    if (slot >= ((table_len < kMaxScanSlots) ? table_len : kMaxScanSlots)) {
        return false;
    }
    shadow_[1u + slot] = detour_fn;
    if (out_orig_fn != nullptr) {
        *out_orig_fn = orig_vftable_[slot];
    }
    return true;
}

void ShadowVtableHook::restore() noexcept {
    if (obj_ != nullptr && orig_vftable_ != nullptr && !shadow_.empty()) {
        if (isReadableMemory(obj_, sizeof(void*))) {
            void** const current_vptr = *reinterpret_cast<void***>(obj_);
            if (current_vptr == shadow_.data() + 1) {
                *reinterpret_cast<void***>(obj_) = orig_vftable_;
            }
        }
    }
    abandon();
}

void ShadowVtableHook::abandon() noexcept {
    std::vector<void*>{}.swap(shadow_);
    obj_ = nullptr;
    orig_vftable_ = nullptr;
    original_fn_ = nullptr;
    hooked_slot_ = 0u;
    owning_ = false;
}

}  // namespace dcs_bridge
