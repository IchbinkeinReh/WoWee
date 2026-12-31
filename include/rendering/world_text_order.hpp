#pragma once

// The order the names over heads are drawn in where nothing between them
// decides which is in front. In the scene the names are written with the
// depth test and write on, as the 3.3.5a client's world string batch, so a
// nearer name hides a farther one whatever the order. Over a temporal
// upscaler's output (and frame generation's frame) they are drawn with only
// the scene's depth to test against, none of their own: drawn nearest first,
// as they are laid out, a farther name came out over a nearer one. There the
// names are drawn farthest first instead, each whole - its outline, its glyph
// and every line of it (title, guild) - so the nearer lies over the farther
// as in the scene.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace wowee::rendering::world_text_order {

/// One name's vertices, contiguous, and how far it stands from the camera.
struct Block {
    size_t first = 0;
    size_t count = 0;
    float distance = 0.0f;
};

/// The blocks farthest first; names at the same distance keep their order.
inline std::vector<Block> farthestFirst(std::vector<Block> blocks) {
    std::stable_sort(blocks.begin(), blocks.end(),
                     [](const Block& a, const Block& b) { return a.distance > b.distance; });
    return blocks;
}

/// `src`'s vertices from `begin` on, block by block in `order`, written to
/// `out` (room for `capacity`), whole blocks only; what no block covers in
/// [begin, end) follows them as it stands. Returns the count written.
template <typename V>
size_t copyInOrder(const V* src, size_t begin, size_t end, const std::vector<Block>& order, V* out,
                   size_t capacity) {
    size_t written = 0;
    std::vector<bool> covered;
    covered.assign(end > begin ? end - begin : 0, false);
    for (const Block& b : order) {
        if (b.first < begin || b.first + b.count > end || b.count == 0) continue;
        // A block is never split, written or not.
        std::fill(covered.begin() + static_cast<std::ptrdiff_t>(b.first - begin),
                  covered.begin() + static_cast<std::ptrdiff_t>(b.first - begin + b.count), true);
        if (written + b.count > capacity) continue;
        std::copy(src + b.first, src + b.first + b.count, out + written);
        written += b.count;
    }
    for (size_t i = begin; i < end && written < capacity; ++i) {
        if (!covered[i - begin]) out[written++] = src[i];
    }
    return written;
}

}  // namespace wowee::rendering::world_text_order
