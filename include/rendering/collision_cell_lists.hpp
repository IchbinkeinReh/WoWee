#pragma once

// The triangle lists of a collision grid's cells, all in one array: each
// cell's list is a stretch of `tris`, from start[cell] to start[cell + 1]
// (compressed sparse rows). A vector per cell cost a 24-byte header and a heap
// block of its own for each of up to 4096 cells, three times over, in every
// building group (WMORenderer::GroupResources).
//
// Built in two passes, as the grid was: every triangle counted into the cells
// it reaches, then added in the same order, so each cell holds the same
// triangles in the same order a push_back per cell gave.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace wowee {
namespace rendering {

class CollisionCellLists {
public:
    struct Range {
        const uint32_t* first = nullptr;
        const uint32_t* last = nullptr;
        [[nodiscard]] bool empty() const { return first == last; }
        [[nodiscard]] size_t size() const { return static_cast<size_t>(last - first); }
        [[nodiscard]] const uint32_t* begin() const { return first; }
        [[nodiscard]] const uint32_t* end() const { return last; }
    };

    /// Pass one: `cells` empty cells, then count() once per entry each will get.
    void begin(size_t cells) {
        start_.assign(cells + 1, 0);
        tris_.clear();
        cursor_.clear();
    }
    void count(size_t cell) { ++start_[cell + 1]; }

    /// Between the passes: room for every counted entry.
    void allocate() {
        for (size_t i = 1; i < start_.size(); ++i) start_[i] += start_[i - 1];
        tris_.assign(start_.empty() ? 0 : start_.back(), 0);
        cursor_.assign(start_.begin(), start_.empty() ? start_.begin() : start_.end() - 1);
    }

    /// Pass two: the entries, in the order each cell is to give them.
    void add(size_t cell, uint32_t tri) { tris_[cursor_[cell]++] = tri; }

    /// After pass two: the fill cursors go.
    void end() { std::vector<uint32_t>().swap(cursor_); }

    void clear() {
        std::vector<uint32_t>().swap(start_);
        std::vector<uint32_t>().swap(tris_);
        std::vector<uint32_t>().swap(cursor_);
    }

    [[nodiscard]] size_t cellCount() const { return start_.empty() ? 0 : start_.size() - 1; }
    [[nodiscard]] Range cell(size_t c) const {
        if (c + 1 >= start_.size()) return {};
        return {tris_.data() + start_[c], tris_.data() + start_[c + 1]};
    }
    /// What the lists take, for /mem.
    [[nodiscard]] uint64_t bytes() const {
        return (static_cast<uint64_t>(start_.capacity()) + tris_.capacity() + cursor_.capacity()) * sizeof(uint32_t);
    }

private:
    std::vector<uint32_t> start_;   ///< cellCount() + 1 offsets into tris_
    std::vector<uint32_t> tris_;
    std::vector<uint32_t> cursor_;  ///< fill position per cell, only while building
};

/// Every entry of two ascending lists, smallest first: a cell's floors and
/// walls, which were split from its one list in triangle order, merged back
/// into exactly that list.
template <typename Visit>
void forEachMerged(CollisionCellLists::Range a, CollisionCellLists::Range b, Visit&& visit) {
    const uint32_t* i = a.first;
    const uint32_t* j = b.first;
    while (i != a.last && j != b.last) {
        if (*j < *i) visit(*j++);
        else visit(*i++);
    }
    while (i != a.last) visit(*i++);
    while (j != b.last) visit(*j++);
}

}  // namespace rendering
}  // namespace wowee
