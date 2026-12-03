#pragma once

struct ImDrawList;

namespace wowee::ui {

/// Puts what one draw list holds at the end of another, with each command's
/// clip rectangle and texture - the triangles in the same order, drawn where
/// the copy lands in the other list rather than where they were recorded.
/// Callbacks in the source are not copied.
///
/// The minimap's blips are recorded with the game screen, before the
/// interface is drawn, and belong right after the map, which is drawn at the
/// Minimap frame's place among the interface's frames (0x00581e80 draws the
/// map and its blips together).
void appendDrawList(ImDrawList& dst, const ImDrawList& src);

}  // namespace wowee::ui
