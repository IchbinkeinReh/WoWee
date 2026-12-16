#pragma once

// The fixed slots of the terrain mega vertex / index buffers
// (TerrainRenderer): one chunk's mesh each, taken when a chunk is uploaded and
// given back once no frame in flight can still read it. Only the bookkeeping -
// no Vulkan - so a test can drive it through a long streaming run.
//
// A slot is never handed to two live chunks: each slot's held bit is kept, a
// give of a slot that is not held (a double free) is refused and counted, and
// a slot found held on the free list (a double take) is skipped and counted.
// 8192 slots are 1 KB of bits.

#include <cstdint>
#include <mutex>
#include <vector>

namespace wowee {
namespace rendering {

class TerrainMegaSlots {
public:
    explicit TerrainMegaSlots(uint32_t count) : count_(count), held_(count, false) {}

    /// A free slot, now held; -1 when every slot is held. `refused` is set when
    /// a slot on the free list was found held already (skipped, counted).
    int32_t take(bool* refused = nullptr) {
        std::lock_guard<std::mutex> lock(mutex_);
        while (!free_.empty()) {
            const uint32_t slot = free_.back();
            free_.pop_back();
            if (slot >= count_ || held_[slot]) {
                ++refusals_;
                if (refused) *refused = true;
                continue;
            }
            return hold(slot);
        }
        if (neverUsed_ < count_) return hold(neverUsed_++);
        return -1;
    }

    /// Gives a held slot back. False, and nothing changes, for a slot that is
    /// not held (given twice, never taken, or out of range).
    bool give(uint32_t slot) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (slot >= count_ || !held_[slot]) {
            ++refusals_;
            return false;
        }
        held_[slot] = false;
        --heldCount_;
        free_.push_back(slot);
        return true;
    }

    [[nodiscard]] bool isHeld(uint32_t slot) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return slot < count_ && held_[slot];
    }
    [[nodiscard]] uint32_t count() const { return count_; }
    [[nodiscard]] uint32_t heldCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return heldCount_;
    }
    [[nodiscard]] uint32_t freeCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return count_ - heldCount_;
    }
    /// Double frees and double takes refused so far.
    [[nodiscard]] uint32_t refusals() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return refusals_;
    }

private:
    int32_t hold(uint32_t slot) {
        held_[slot] = true;
        ++heldCount_;
        return static_cast<int32_t>(slot);
    }

    mutable std::mutex mutex_;
    uint32_t count_;
    std::vector<bool> held_;
    std::vector<uint32_t> free_;  ///< given back, ready again
    uint32_t neverUsed_ = 0;      ///< slots from here on never handed out
    uint32_t heldCount_ = 0;
    uint32_t refusals_ = 0;
};

}  // namespace rendering
}  // namespace wowee
