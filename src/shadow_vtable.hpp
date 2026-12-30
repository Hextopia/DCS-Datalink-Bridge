#pragma once
#include "rtti_checker.hpp"
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace dcs_bridge {
class ShadowVtableHook {
public:
    static constexpr std::size_t kMaxScanSlots = 32u, kMaxTableSlots = 128u;
    ShadowVtableHook() noexcept = default;
    ~ShadowVtableHook() noexcept { restore(); }
    ShadowVtableHook(const ShadowVtableHook&) = delete;
    ShadowVtableHook& operator=(const ShadowVtableHook&) = delete;
    ShadowVtableHook(ShadowVtableHook&& other) noexcept { *this = std::move(other); }
    ShadowVtableHook& operator=(ShadowVtableHook&& other) noexcept {
        if (this != &other) {
            restore();
            obj_ = std::exchange(other.obj_, nullptr);
            orig_vftable_ = std::exchange(other.orig_vftable_, nullptr);
            shadow_ = std::move(other.shadow_);
            std::vector<void*>{}.swap(other.shadow_);
        }
        return *this;
    }
    bool install(void* obj, void* target_fn, void* detour_fn, const ModuleBounds& bounds) noexcept {
        if (isInstalled() || !obj || !target_fn || !detour_fn || !bounds.base || !bounds.size ||
            !isReadableMemory(obj, sizeof(void*))) return false;
        void** orig = *reinterpret_cast<void***>(obj);
        if (!orig || reinterpret_cast<std::uintptr_t>(orig) < sizeof(void*) ||
            !bounds.contains(orig - 1, sizeof(void*)) || !bounds.contains(orig, sizeof(void*))) {
            return false;
        }
        std::size_t len = 0u;
        while (len < kMaxTableSlots && bounds.contains(orig + len, sizeof(void*)) &&
               isExecutableCodePointer(orig[len])) ++len;
        const std::size_t slot = findSlot(orig, nullptr, len, target_fn);
        if (slot >= len) return false;
        try { shadow_.resize(len + 1u); } catch (...) { return false; }
        shadow_[0] = orig[-1];
        for (std::size_t i = 0u; i < len; ++i) shadow_[1u + i] = orig[i];
        shadow_[1u + slot] = detour_fn;
        obj_ = obj;
        orig_vftable_ = orig;
        *reinterpret_cast<void***>(obj_) = shadow_.data() + 1;
        return true;
    }
    bool hookAdditionalSlot(void* target_fn, void* detour_fn, void** out_orig = nullptr) noexcept {
        if (out_orig) *out_orig = nullptr;
        if (!isInstalled() || !target_fn || !detour_fn) return false;
        const std::size_t len = shadow_.size() - 1u;
        const std::size_t slot = findSlot(orig_vftable_, shadow_.data() + 1, len, target_fn);
        if (slot >= len) return false;
        shadow_[1u + slot] = detour_fn;
        if (out_orig) *out_orig = orig_vftable_[slot];
        return true;
    }
    void restore() noexcept {
        if (isInstalled() && isReadableMemory(obj_, sizeof(void*)) &&
            *reinterpret_cast<void***>(obj_) == shadow_.data() + 1) {
            *reinterpret_cast<void***>(obj_) = orig_vftable_;
        }
        abandon();
    }
    void abandon() noexcept {
        std::vector<void*>{}.swap(shadow_);
        obj_ = nullptr;
        orig_vftable_ = nullptr;
    }
    bool isInstalled() const noexcept { return obj_ && orig_vftable_ && !shadow_.empty(); }
private:
    static std::size_t findSlot(void* const* orig, void* const* cur,
                                std::size_t len, void* target_fn) noexcept {
        const std::size_t lim = (len < kMaxScanSlots) ? len : kMaxScanSlots;
        for (std::size_t i = 0u; i < lim; ++i) {
            if (orig[i] == target_fn && (!cur || cur[i] == target_fn)) return i;
        }
        return len;
    }
    void* obj_ = nullptr;
    void** orig_vftable_ = nullptr;
    std::vector<void*> shadow_;
};
}  // namespace dcs_bridge
