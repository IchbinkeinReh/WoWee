#pragma once

#include <cstdint>
#include <utility>
#include <vector>

namespace wowee::game::quest_blobs {

/// The world map's quest blob settings (WorldMapBlobFrame, a QuestPOIFrame):
/// EnableSmoothing, EnableMerging, SetMergeThreshold (0.1..0.5) and
/// SetNumSplinePoints (8..30), at the client's starting values.
struct Settings {
    bool smoothing = true;        ///< +0x2ac
    bool merging = true;          ///< +0x2ad
    float mergeThreshold = 0.25f; ///< +0x2b0
    int splinePoints = 20;        ///< +0x2b4
};
Settings& settings();

/// The client's smoothing: the area's points through a closed Catmull-Rom
/// spline, `samples` points from t = 0.01 placed by arc length, each segment's
/// length the sum of twenty chords, rounded to whole units.
std::vector<std::pair<int32_t, int32_t>> smoothArea(const std::vector<std::pair<int32_t, int32_t>>& in,
                                                    int samples);

/// Haines' crossings test.
bool pointInPolygon(float x, float y, const std::vector<std::pair<float, float>>& pts);

/// One blob as the client keeps it: its outline, whether it is shown, and the
/// objectives it carries (its own, then any merged into it, up to four).
struct Blob {
    int32_t objectiveIndex = -1;
    std::vector<std::pair<float, float>> pts;
    float minU = 0, minV = 0, maxU = 0, maxV = 0;
    bool shown = false;
    std::vector<int32_t> objectives;
    void bound();
};

/// Whether the objective a blob is for is still open under the quest's mask.
bool objectiveOpen(uint32_t mask, int32_t objectiveIndex);

/// With merging on, for a quest still in progress, each pair of shown blobs of
/// open objectives whose bounds overlap - the smaller hidden, its objectives
/// the larger's, when more than the threshold of its points lie inside the
/// larger. Any affine view of the points gives the same answer.
void merge(std::vector<Blob>& blobs, uint32_t mask);

}  // namespace wowee::game::quest_blobs
