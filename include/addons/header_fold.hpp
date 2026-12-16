#pragma once

#include <cstddef>
#include <vector>

namespace wowee::addons {

/// What Collapse/ExpandFactionHeader and Collapse/ExpandSkillHeader reach. Each
/// ends in the list's event whether anything changed or not, which is what
/// redraws the window: UPDATE_FACTION and SKILL_LINES_CHANGED.
enum class FoldReach { None, One, All };

/// A heading is folded; any other row, or none, folds every top-level group.
/// `index` counts from one.
[[nodiscard]] inline FoldReach factionFold(const std::vector<bool>& rowIsHeader, long index) {
    if (index < 1 || static_cast<size_t>(index) > rowIsHeader.size()) return FoldReach::All;
    return rowIsHeader[static_cast<size_t>(index) - 1] ? FoldReach::One : FoldReach::All;
}

/// An index below one does every heading ("All"); a row the group it is in,
/// whether it is the heading or not; past the end nothing.
[[nodiscard]] inline FoldReach skillFold(size_t rows, long index) {
    if (index < 1) return FoldReach::All;
    return static_cast<size_t>(index) <= rows ? FoldReach::One : FoldReach::None;
}

}  // namespace wowee::addons
