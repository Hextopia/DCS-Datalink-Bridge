#pragma once

#include "rtti_checker.hpp"

#include <cstddef>
#include <vector>

namespace dcs_bridge {

class ShadowVtableHook {
public:
    ShadowVtableHook() noexcept = default;
    ~ShadowVtableHook() noexcept;

    ShadowVtableHook(const ShadowVtableHook&) = delete;
    ShadowVtableHook& operator=(const ShadowVtableHook&) = delete;

    ShadowVtableHook(ShadowVtableHook&& other) noexcept;
    ShadowVtableHook& operator=(ShadowVtableHook&& other) noexcept;

    bool install(
        void* obj,
        void* target_fn,
        void* detour_fn,
        const ModuleBounds& owner_bounds,
        bool owning_mode) noexcept;

    bool hookAdditionalSlot(
        void* target_fn,
        void* detour_fn,
        void** out_orig_fn = nullptr) noexcept;

    void restore() noexcept;
    void abandon() noexcept;

    bool isInstalled() const noexcept {
        return obj_ != nullptr && orig_vftable_ != nullptr && !shadow_.empty();
    }
    bool isOwning() const noexcept { return isInstalled() && owning_; }
    void* originalFn() const noexcept { return isInstalled() ? original_fn_ : nullptr; }
    std::size_t hookedSlot() const noexcept { return isInstalled() ? hooked_slot_ : 0u; }

private:
    void* obj_ = nullptr;
    void** orig_vftable_ = nullptr;
    void* original_fn_ = nullptr;
    std::size_t hooked_slot_ = 0u;
    bool owning_ = false;
    std::vector<void*> shadow_;
};

}  // namespace dcs_bridge
