/**
 * M2 Model Loader - Binary parser for WoW's M2 model format (WotLK 3.3.5a)
 *
 * M2 files contain skeletal-animated meshes used for characters, creatures,
 * and doodads. The format stores geometry, bones with animation tracks,
 * textures, and material batches. A companion .skin file holds the rendering
 * batches and submesh definitions.
 *
 * Key format details:
 *  - On-disk bone struct is 88 bytes (includes 3 animation track headers).
 *  - Animation tracks use an "array-of-arrays" indirection: the header points
 *    to N sub-array headers, each being {uint32 count, uint32 offset}.
 *  - Rotation tracks store compressed quaternions as int16[4], decoded with
 *    an offset mapping (not simple division).
 *  - Skin file indices use two-level indirection: triangle → vertex lookup
 *    table → global vertex index.
 *  - Skin batch struct is 24 bytes on disk - the geosetIndex field at offset 10
 *    is easily missed, causing a 2-byte alignment shift on all subsequent fields.
 *
 * Reference: https://wowdev.wiki/M2
 */
#include "pipeline/m2_loader.hpp"
#include "rendering/m2_texture_combiner.hpp"
#include "pipeline/m2_color_track.hpp"
#include "core/logger.hpp"
#include <cctype>
#include <cstddef>
#include <cstring>
#include <algorithm>

namespace wowee {
namespace pipeline {

namespace {

// M2 file header structure (version 260+ for WotLK 3.3.5a)
struct M2Header {
    char magic[4];              // 'MD20'
    uint32_t version;
    uint32_t nameLength;
    uint32_t nameOffset;
    uint32_t globalFlags;

    uint32_t nGlobalSequences;
    uint32_t ofsGlobalSequences;
    uint32_t nAnimations;
    uint32_t ofsAnimations;
    uint32_t nAnimationLookup;
    uint32_t ofsAnimationLookup;

    uint32_t nBones;
    uint32_t ofsBones;
    uint32_t nKeyBoneLookup;
    uint32_t ofsKeyBoneLookup;

    uint32_t nVertices;
    uint32_t ofsVertices;
    uint32_t nViews;            // Number of skin files

    uint32_t nColors;
    uint32_t ofsColors;
    uint32_t nTextures;
    uint32_t ofsTextures;

    uint32_t nTransparency;
    uint32_t ofsTransparency;
    uint32_t nUVAnimation;
    uint32_t ofsUVAnimation;
    uint32_t nTexReplace;
    uint32_t ofsTexReplace;

    uint32_t nRenderFlags;
    uint32_t ofsRenderFlags;
    uint32_t nBoneLookupTable;
    uint32_t ofsBoneLookupTable;
    uint32_t nTexLookup;
    uint32_t ofsTexLookup;

    uint32_t nTexUnits;
    uint32_t ofsTexUnits;
    uint32_t nTransLookup;
    uint32_t ofsTransLookup;
    uint32_t nUVAnimLookup;
    uint32_t ofsUVAnimLookup;

    float vertexBox[6];         // Bounding box
    float vertexRadius;
    float boundingBox[6];
    float boundingRadius;

    uint32_t nBoundingTriangles;
    uint32_t ofsBoundingTriangles;
    uint32_t nBoundingVertices;
    uint32_t ofsBoundingVertices;
    uint32_t nBoundingNormals;
    uint32_t ofsBoundingNormals;

    uint32_t nAttachments;
    uint32_t ofsAttachments;
    uint32_t nAttachmentLookup;
    uint32_t ofsAttachmentLookup;

    uint32_t nEvents;
    uint32_t ofsEvents;
    uint32_t nLights;
    uint32_t ofsLights;
    uint32_t nCameras;
    uint32_t ofsCameras;
    uint32_t nCameraLookup;
    uint32_t ofsCameraLookup;
    uint32_t nRibbonEmitters;
    uint32_t ofsRibbonEmitters;
    uint32_t nParticleEmitters;
    uint32_t ofsParticleEmitters;
};
static_assert(sizeof(M2Header) == 304,
              "M2Header is read straight from the file: 304 bytes, no padding");
static_assert(offsetof(M2Header, vertexBox) == 0xa0,
              "the vertex box the client sizes a doodad by sits at +0xa0");
static_assert(offsetof(M2Header, nBones) == 0x2c,
              "magic through the animation lookup is the prefix every version shares");

// Vanilla and TBC header (version < 264): the WotLK header with three more
// fields in it, which shift everything after them. WotLK dropped the
// playable animation lookup, moved the skins out to .skin files (keeping only
// their count) and dropped the array ahead of the render flags.
struct M2HeaderVanilla {
    char magic[4];              // 'MD20'
    uint32_t version;
    uint32_t nameLength;
    uint32_t nameOffset;
    uint32_t globalFlags;

    uint32_t nGlobalSequences;
    uint32_t ofsGlobalSequences;
    uint32_t nAnimations;
    uint32_t ofsAnimations;
    uint32_t nAnimationLookup;
    uint32_t ofsAnimationLookup;
    uint32_t nPlayableAnimLookup;   // not in WotLK; not read
    uint32_t ofsPlayableAnimLookup;

    uint32_t nBones;
    uint32_t ofsBones;
    uint32_t nKeyBoneLookup;
    uint32_t ofsKeyBoneLookup;

    uint32_t nVertices;
    uint32_t ofsVertices;
    uint32_t nViews;            // Number of embedded skin profiles
    uint32_t ofsViews;          // not in WotLK: the profiles sit in the M2 itself

    uint32_t nColors;
    uint32_t ofsColors;
    uint32_t nTextures;
    uint32_t ofsTextures;

    uint32_t nTransparency;
    uint32_t ofsTransparency;
    uint32_t nUVAnimation;
    uint32_t ofsUVAnimation;
    uint32_t nTexReplace;
    uint32_t ofsTexReplace;
    uint32_t nUnknownExtra;     // not in WotLK; not read
    uint32_t ofsUnknownExtra;

    uint32_t nRenderFlags;
    uint32_t ofsRenderFlags;
    uint32_t nBoneLookupTable;
    uint32_t ofsBoneLookupTable;
    uint32_t nTexLookup;
    uint32_t ofsTexLookup;

    uint32_t nTexUnits;
    uint32_t ofsTexUnits;
    uint32_t nTransLookup;
    uint32_t ofsTransLookup;
    uint32_t nUVAnimLookup;
    uint32_t ofsUVAnimLookup;

    float vertexBox[6];
    float vertexRadius;
    float boundingBox[6];
    float boundingRadius;

    uint32_t nBoundingTriangles;
    uint32_t ofsBoundingTriangles;
    uint32_t nBoundingVertices;
    uint32_t ofsBoundingVertices;
    uint32_t nBoundingNormals;
    uint32_t ofsBoundingNormals;

    uint32_t nAttachments;
    uint32_t ofsAttachments;
    uint32_t nAttachmentLookup;
    uint32_t ofsAttachmentLookup;

    uint32_t nEvents;
    uint32_t ofsEvents;
    uint32_t nLights;
    uint32_t ofsLights;
    uint32_t nCameras;
    uint32_t ofsCameras;
    uint32_t nCameraLookup;
    uint32_t ofsCameraLookup;
    uint32_t nRibbonEmitters;
    uint32_t ofsRibbonEmitters;
    uint32_t nParticleEmitters;
    uint32_t ofsParticleEmitters;
};
static_assert(sizeof(M2HeaderVanilla) == sizeof(M2Header) + 20,
              "M2HeaderVanilla is the WotLK header plus five uint32s, no padding");
static_assert(offsetof(M2HeaderVanilla, nBones) == offsetof(M2Header, nBones) + 8,
              "the playable animation lookup moves the vanilla bones 8 bytes on");
static_assert(offsetof(M2HeaderVanilla, vertexBox) == offsetof(M2Header, vertexBox) + 20,
              "the three extra fields put the vanilla vertex box 20 bytes on");
// Every field is four bytes wide, so a file that stops partway through the
// header still holds whole fields up to the last multiple of four.
static_assert(alignof(M2HeaderVanilla) == 4 && sizeof(M2HeaderVanilla) % 4 == 0,
              "M2HeaderVanilla is made of four-byte fields only");

// The WotLK header as far as a vanilla one supplies it. A header cut short in
// the bounds leaves them, and with them the vertex box, at zero.
M2Header headerFromVanilla(const M2HeaderVanilla& v, bool haveBounds) {
    M2Header h{};
    std::memcpy(h.magic, v.magic, sizeof(h.magic));
    h.version = v.version;
    h.nameLength = v.nameLength;
    h.nameOffset = v.nameOffset;
    h.globalFlags = v.globalFlags;
    h.nGlobalSequences = v.nGlobalSequences;
    h.ofsGlobalSequences = v.ofsGlobalSequences;
    h.nAnimations = v.nAnimations;
    h.ofsAnimations = v.ofsAnimations;
    h.nAnimationLookup = v.nAnimationLookup;
    h.ofsAnimationLookup = v.ofsAnimationLookup;
    h.nBones = v.nBones;
    h.ofsBones = v.ofsBones;
    h.nKeyBoneLookup = v.nKeyBoneLookup;
    h.ofsKeyBoneLookup = v.ofsKeyBoneLookup;
    h.nVertices = v.nVertices;
    h.ofsVertices = v.ofsVertices;
    h.nViews = v.nViews;
    h.nColors = v.nColors;
    h.ofsColors = v.ofsColors;
    h.nTextures = v.nTextures;
    h.ofsTextures = v.ofsTextures;
    h.nTransparency = v.nTransparency;
    h.ofsTransparency = v.ofsTransparency;
    h.nUVAnimation = v.nUVAnimation;
    h.ofsUVAnimation = v.ofsUVAnimation;
    h.nTexReplace = v.nTexReplace;
    h.ofsTexReplace = v.ofsTexReplace;
    h.nRenderFlags = v.nRenderFlags;
    h.ofsRenderFlags = v.ofsRenderFlags;
    h.nBoneLookupTable = v.nBoneLookupTable;
    h.ofsBoneLookupTable = v.ofsBoneLookupTable;
    h.nTexLookup = v.nTexLookup;
    h.ofsTexLookup = v.ofsTexLookup;
    h.nTexUnits = v.nTexUnits;
    h.ofsTexUnits = v.ofsTexUnits;
    h.nTransLookup = v.nTransLookup;
    h.ofsTransLookup = v.ofsTransLookup;
    h.nUVAnimLookup = v.nUVAnimLookup;
    h.ofsUVAnimLookup = v.ofsUVAnimLookup;
    if (haveBounds) {
        std::memcpy(h.vertexBox, v.vertexBox, sizeof(h.vertexBox));
        h.vertexRadius = v.vertexRadius;
        std::memcpy(h.boundingBox, v.boundingBox, sizeof(h.boundingBox));
        h.boundingRadius = v.boundingRadius;
    }
    h.nBoundingTriangles = v.nBoundingTriangles;
    h.ofsBoundingTriangles = v.ofsBoundingTriangles;
    h.nBoundingVertices = v.nBoundingVertices;
    h.ofsBoundingVertices = v.ofsBoundingVertices;
    h.nBoundingNormals = v.nBoundingNormals;
    h.ofsBoundingNormals = v.ofsBoundingNormals;
    h.nAttachments = v.nAttachments;
    h.ofsAttachments = v.ofsAttachments;
    h.nAttachmentLookup = v.nAttachmentLookup;
    h.ofsAttachmentLookup = v.ofsAttachmentLookup;
    h.nEvents = v.nEvents;
    h.ofsEvents = v.ofsEvents;
    h.nLights = v.nLights;
    h.ofsLights = v.ofsLights;
    h.nCameras = v.nCameras;
    h.ofsCameras = v.ofsCameras;
    h.nCameraLookup = v.nCameraLookup;
    h.ofsCameraLookup = v.ofsCameraLookup;
    h.nRibbonEmitters = v.nRibbonEmitters;
    h.ofsRibbonEmitters = v.ofsRibbonEmitters;
    h.nParticleEmitters = v.nParticleEmitters;
    h.ofsParticleEmitters = v.ofsParticleEmitters;
    return h;
}

// M2Array: a count and a file offset, the reference every variable-length
// table in an M2 is made of.
struct M2ArrayDisk {
    uint32_t count;
    uint32_t offset;
};
static_assert(sizeof(M2ArrayDisk) == 8,
              "M2ArrayDisk is read straight from the file: 8 bytes, no padding");
// As uint32, so offset arithmetic with it wraps as the file's own uint32
// offsets do.
constexpr uint32_t kM2ArrayDiskSize = sizeof(M2ArrayDisk);

// M2 vertex structure (on-disk format)
struct M2VertexDisk {
    float pos[3];
    uint8_t boneWeights[4];
    uint8_t boneIndices[4];
    float normal[3];
    float texCoords[2][2];
};
static_assert(sizeof(M2VertexDisk) == 48,
              "M2VertexDisk is read straight from the file: 48 bytes, no padding");

// M2 animation track header (on-disk, 20 bytes)
struct M2TrackDisk {
    uint16_t interpolationType;
    int16_t globalSequence;
    uint32_t nTimestamps;
    uint32_t ofsTimestamps;
    uint32_t nKeys;
    uint32_t ofsKeys;
};
static_assert(sizeof(M2TrackDisk) == 20,
              "M2TrackDisk is read straight from the file: 20 bytes, no padding");

// FBlock header (on-disk, 16 bytes) - particle lifetime curves
// Like M2TrackDisk but WITHOUT interpolationType/globalSequence prefix
struct FBlockDisk {
    uint32_t nTimestamps;
    uint32_t ofsTimestamps;
    uint32_t nKeys;
    uint32_t ofsKeys;
};
static_assert(sizeof(FBlockDisk) == 16,
              "FBlockDisk is read straight from the file: 16 bytes, no padding");

// Full M2 bone structure (on-disk, 88 bytes for WotLK)
struct M2BoneDisk {
    int32_t keyBoneId;          // 4
    uint32_t flags;             // 4
    int16_t parentBone;         // 2
    uint16_t submeshId;         // 2
    uint32_t boneNameCRC;       // 4
    M2TrackDisk translation;    // 20
    M2TrackDisk rotation;       // 20
    M2TrackDisk scale;          // 20
    float pivot[3];             // 12
};
static_assert(sizeof(M2BoneDisk) == 88,
              "M2BoneDisk is read straight from the file: 88 bytes, no padding");                              // Total: 88

// Vanilla M2 animation track header (on-disk, 28 bytes - has extra ranges M2Array)
struct M2TrackDiskVanilla {
    uint16_t interpolationType; // 2
    int16_t globalSequence;     // 2
    uint32_t nRanges;           // 4 - extra in vanilla (animation sequence ranges)
    uint32_t ofsRanges;         // 4 - extra in vanilla
    uint32_t nTimestamps;       // 4
    uint32_t ofsTimestamps;     // 4
    uint32_t nKeys;             // 4
    uint32_t ofsKeys;           // 4
};
static_assert(sizeof(M2TrackDiskVanilla) == 28,
              "M2TrackDiskVanilla is read straight from the file: 28 bytes, no padding");                              // Total: 28

// Vanilla M2 bone structure (on-disk, 108 bytes - no boneNameCRC, 28-byte tracks)
struct M2BoneDiskVanilla {
    int32_t keyBoneId;              // 4
    uint32_t flags;                 // 4
    int16_t parentBone;             // 2
    uint16_t submeshId;             // 2
    M2TrackDiskVanilla translation; // 28
    M2TrackDiskVanilla rotation;    // 28
    M2TrackDiskVanilla scale;       // 28
    float pivot[3];                 // 12
};                                  // Total: 108

// TBC M2 bone structure (on-disk, 112 bytes). Like vanilla (28-byte tracks WITH
// interpolation ranges) but with the boneNameCRC field that BC introduced (and
// WotLK kept). TBC rotations are compressed int16[4] quaternions, NOT vanilla's
// float[4] - see parseAnimTrackVanilla's compressedQuat flag.
struct M2BoneDiskTBC {
    int32_t keyBoneId;              // 4
    uint32_t flags;                 // 4
    int16_t parentBone;             // 2
    uint16_t submeshId;             // 2
    uint32_t boneNameCRC;           // 4 - added in BC
    M2TrackDiskVanilla translation; // 28
    M2TrackDiskVanilla rotation;    // 28
    M2TrackDiskVanilla scale;       // 28
    float pivot[3];                 // 12
};                                  // Total: 112
static_assert(sizeof(M2BoneDiskVanilla) == 108, "M2BoneDiskVanilla must be 108 bytes");
static_assert(sizeof(M2BoneDiskTBC) == 112, "M2BoneDiskTBC must be 112 bytes");

// M2 animation sequence structure (WotLK, 64 bytes)
struct M2SequenceDisk {
    uint16_t id;
    uint16_t variationIndex;
    uint32_t duration;
    float movingSpeed;
    uint32_t flags;
    int16_t frequency;
    uint16_t padding;
    uint32_t replayMin;
    uint32_t replayMax;
    uint32_t blendTime;
    float bounds[6];
    float boundRadius;
    int16_t nextAnimation;
    uint16_t aliasNext;
};
static_assert(sizeof(M2SequenceDisk) == 64,
              "M2SequenceDisk is read straight from the file: 64 bytes, no padding");

// Vanilla M2 animation sequence (68 bytes - has start_timestamp before duration)
struct M2SequenceDiskVanilla {
    uint16_t id;
    uint16_t variationIndex;
    uint32_t startTimestamp;    // Extra field in vanilla (removed in WotLK)
    uint32_t endTimestamp;      // Becomes 'duration' in WotLK
    float movingSpeed;
    uint32_t flags;
    int16_t frequency;
    uint16_t padding;
    uint32_t replayMin;
    uint32_t replayMax;
    uint32_t blendTime;
    float bounds[6];
    float boundRadius;
    int16_t nextAnimation;
    uint16_t aliasNext;
};
static_assert(sizeof(M2SequenceDiskVanilla) == 68,
              "M2SequenceDiskVanilla is read straight from the file: 68 bytes, no padding");

// M2 texture definition
struct M2TextureDisk {
    uint32_t type;
    uint32_t flags;
    uint32_t nameLength;
    uint32_t nameOffset;
};
static_assert(sizeof(M2TextureDisk) == 16,
              "M2TextureDisk is read straight from the file: 16 bytes, no padding");

// Skin file header (contains rendering batches)
struct M2SkinHeader {
    char magic[4];              // 'SKIN'
    uint32_t nIndices;
    uint32_t ofsIndices;
    uint32_t nTriangles;
    uint32_t ofsTriangles;
    uint32_t nVertexProperties;
    uint32_t ofsVertexProperties;
    uint32_t nSubmeshes;
    uint32_t ofsSubmeshes;
    uint32_t nBatches;
    uint32_t ofsBatches;
    uint32_t nBones;
};
static_assert(sizeof(M2SkinHeader) == 48,
              "M2SkinHeader is read straight from the file: 48 bytes, no padding");

// Skin submesh structure (48 bytes for WotLK)
struct M2SkinSubmesh {
    uint16_t id;
    uint16_t level;
    uint16_t vertexStart;
    uint16_t vertexCount;
    uint16_t indexStart;
    uint16_t indexCount;
    uint16_t boneCount;
    uint16_t boneStart;
    uint16_t boneInfluences;
    uint16_t centerBoneIndex;
    float centerPosition[3];
    float sortCenterPosition[3];
    float sortRadius;
};

// Vanilla M2 skin submesh (32 bytes, version < 264 - no sortCenter/sortRadius)
struct M2SkinSubmeshVanilla {
    uint16_t id;
    uint16_t level;
    uint16_t vertexStart;
    uint16_t vertexCount;
    uint16_t indexStart;
    uint16_t indexCount;
    uint16_t boneCount;
    uint16_t boneStart;
    uint16_t boneInfluences;
    uint16_t centerBoneIndex;
    float centerPosition[3];
};
static_assert(sizeof(M2SkinSubmesh) == 48, "M2SkinSubmesh must be 48 bytes");
static_assert(sizeof(M2SkinSubmeshVanilla) == 32, "M2SkinSubmeshVanilla must be 32 bytes");

// Embedded skin profile for vanilla M2 (no 'SKIN' magic, offsets are M2-file-relative)
struct M2SkinProfileEmbedded {
    uint32_t nIndices;
    uint32_t ofsIndices;
    uint32_t nTriangles;
    uint32_t ofsTriangles;
    uint32_t nVertexProperties;
    uint32_t ofsVertexProperties;
    uint32_t nSubmeshes;
    uint32_t ofsSubmeshes;
    uint32_t nBatches;
    uint32_t ofsBatches;
    uint32_t nBones;
};
static_assert(sizeof(M2SkinProfileEmbedded) == 44,
              "M2SkinProfileEmbedded is read straight from the file: 44 bytes, no padding");

// Where a skin section starts. Its level is the high half of its starts, which
// are 16-bit on disk: (level << 16) is added to them, so a model with more than
// 65535 triangle indices can address the rest. It is not a level of detail -
// the client draws every section of the skin it loaded. The guard keeps a file
// that disagrees in range.
static uint32_t skinSectionStart(uint16_t start, uint16_t level, uint16_t count,
                                 size_t total) {
    const uint32_t wide = static_cast<uint32_t>(start) + (static_cast<uint32_t>(level) << 16);
    return (static_cast<size_t>(wide) + count <= total) ? wide : start;
}

// Skin batch structure (24 bytes on disk)
struct M2BatchDisk {
    uint8_t flags;
    int8_t priorityPlane;
    uint16_t shader;
    uint16_t skinSectionIndex;
    uint16_t geosetIndex;           // Geoset index (not same as submesh ID)
    uint16_t colorIndex;
    uint16_t materialIndex;
    uint16_t materialLayer;
    uint16_t textureCount;
    uint16_t textureComboIndex;     // Index into texture lookup table
    uint16_t textureCoordIndex;     // Texture coordinate combo index
    uint16_t textureWeightIndex;    // Transparency lookup index
    uint16_t textureTransformIndex; // Texture animation lookup index
};
static_assert(sizeof(M2BatchDisk) == 24,
              "M2BatchDisk is read straight from the file: 24 bytes, no padding");

// Compressed quaternion (on-disk) for rotation tracks
struct CompressedQuat {
    int16_t x, y, z, w;
};

// M2 texture transform (on-disk, 3 × M2TrackDisk = 60 bytes)
struct M2TextureTransformDisk {
    M2TrackDisk translation;    // 20
    M2TrackDisk rotation;       // 20
    M2TrackDisk scaling;        // 20
};
static_assert(sizeof(M2TextureTransformDisk) == 60,
              "M2TextureTransformDisk is read straight from the file: 60 bytes, no padding");

// Vanilla M2 texture transform (3 × 28-byte tracks = 84 bytes)
struct M2TextureTransformDiskVanilla {
    M2TrackDiskVanilla translation; // 28
    M2TrackDiskVanilla rotation;    // 28
    M2TrackDiskVanilla scaling;     // 28
};
static_assert(sizeof(M2TextureTransformDiskVanilla) == 84,
              "M2TextureTransformDiskVanilla is read straight from the file: 84 bytes, no padding");

// M2 attachment point (on-disk, WotLK - 40 bytes)
struct M2AttachmentDisk {
    uint32_t id;
    uint16_t bone;
    uint16_t unknown;
    float position[3];
    M2TrackDisk animateAttached;          // not read
};
static_assert(sizeof(M2AttachmentDisk) == 40,
              "M2AttachmentDisk is read straight from the file: 40 bytes, no padding");

// M2 attachment point (on-disk, vanilla - 48 bytes, track is 28 bytes)
struct M2AttachmentDiskVanilla {
    uint32_t id;
    uint16_t bone;
    uint16_t unknown;
    float position[3];
    M2TrackDiskVanilla animateAttached;   // not read
};
static_assert(sizeof(M2AttachmentDiskVanilla) == 48,
              "M2AttachmentDiskVanilla is read straight from the file: 48 bytes, no padding");

// M2 camera (on-disk, WotLK - 100 bytes; tracks are 20 bytes)
struct M2CameraDisk {
    uint32_t type;
    float fov;
    float farClip;
    float nearClip;
    M2TrackDisk positionTrack;
    float positionBase[3];
    M2TrackDisk targetTrack;
    float targetBase[3];
    M2TrackDisk rollTrack;
};

// M2 camera (on-disk, vanilla - 124 bytes; tracks are 28 bytes)
struct M2CameraDiskVanilla {
    uint32_t type;
    float fov;
    float farClip;
    float nearClip;
    M2TrackDiskVanilla positionTrack;     // not read
    float positionBase[3];
    M2TrackDiskVanilla targetTrack;       // not read
    float targetBase[3];
    M2TrackDiskVanilla rollTrack;         // not read
};

// A wrong stride here reads garbage positions and would fling the backdrop
// somewhere arbitrary rather than fail.
static_assert(sizeof(M2CameraDisk) == 100, "M2CameraDisk must match the WotLK on-disk layout");
static_assert(sizeof(M2CameraDiskVanilla) == 124, "M2CameraDiskVanilla must match the vanilla on-disk layout");

// M2 event (on-disk, WotLK - 36 bytes). Its timestamps are a track with no
// keys: one M2Array of timestamps per sequence, behind `timestamps`.
struct M2EventDisk {
    char identifier[4];         // e.g. "$FSD", a footfall
    uint32_t data;
    uint32_t bone;
    float position[3];
    uint16_t interpolationType;
    int16_t globalSequence;
    M2ArrayDisk timestamps;     // -> M2ArrayDisk[nSequences]
};
static_assert(sizeof(M2EventDisk) == 36,
              "M2EventDisk is read straight from the file: 36 bytes, no padding");

// M2 event (on-disk, vanilla/TBC - 44 bytes): the track carries interpolation
// ranges, and its timestamps are one flat array on the global timeline.
struct M2EventDiskVanilla {
    char identifier[4];
    uint32_t data;
    uint32_t bone;
    float position[3];
    uint16_t interpolationType;
    int16_t globalSequence;
    M2ArrayDisk ranges;         // not read
    M2ArrayDisk timestamps;     // -> uint32_t[count]
};
static_assert(sizeof(M2EventDiskVanilla) == 44,
              "M2EventDiskVanilla is read straight from the file: 44 bytes, no padding");

// M2Color: a vec3 colour track and a fixed16 alpha track, back to back.
struct M2ColorDisk {
    M2TrackDisk color;
    M2TrackDisk alpha;
};
struct M2ColorDiskVanilla {
    M2TrackDiskVanilla color;
    M2TrackDiskVanilla alpha;
};
static_assert(sizeof(M2ColorDisk) == m2ColorRecordSize(true) &&
              offsetof(M2ColorDisk, alpha) == m2ColorAlphaTrackOffset(true),
              "M2ColorDisk must agree with m2_color_track.hpp's WotLK layout");
static_assert(sizeof(M2ColorDiskVanilla) == m2ColorRecordSize(false) &&
              offsetof(M2ColorDiskVanilla, alpha) == m2ColorAlphaTrackOffset(false),
              "M2ColorDiskVanilla must agree with m2_color_track.hpp's vanilla layout");

// The first 0x34 bytes of a particle emitter, the same in every version.
struct M2ParticleEmitterHeaderDisk {
    int32_t particleId;             // 0x00
    uint32_t flags;                 // 0x04
    float position[3];              // 0x08
    uint16_t bone;                  // 0x14
    uint16_t texture;               // 0x16
    M2ArrayDisk geometryModel;      // 0x18 - not read
    M2ArrayDisk recursionModel;     // 0x20 - not read
    uint8_t blendingType;           // 0x28
    uint8_t emitterType;            // 0x29
    uint16_t particleColorIndex;    // 0x2A
    uint8_t particleType;           // 0x2C - not read
    uint8_t headOrTail;             // 0x2D - not read
    int16_t textureTileRotation;    // 0x2E
    uint16_t textureRows;           // 0x30
    uint16_t textureCols;           // 0x32
};
static_assert(sizeof(M2ParticleEmitterHeaderDisk) == 0x34,
              "M2ParticleEmitterHeaderDisk is read straight from the file: 0x34 bytes, no padding");

// WotLK particle emitter (M2ParticleOld, 0x1DC bytes). The float tracks are
// not contiguous: lifespan and emission rate each have a variance after them.
struct M2ParticleEmitterDisk {
    M2ParticleEmitterHeaderDisk header;
    M2TrackDisk emissionSpeed;      // 0x34
    M2TrackDisk speedVariation;     // 0x48
    M2TrackDisk verticalRange;      // 0x5C
    M2TrackDisk horizontalRange;    // 0x70
    M2TrackDisk gravity;            // 0x84
    M2TrackDisk lifespan;           // 0x98
    float lifespanVary;             // 0xAC
    M2TrackDisk emissionRate;       // 0xB0
    float emissionRateVary;         // 0xC4
    M2TrackDisk emissionAreaLength; // 0xC8
    M2TrackDisk emissionAreaWidth;  // 0xDC
    M2TrackDisk zSource;            // 0xF0 - emitter +0xbc
    FBlockDisk color;               // 0x104
    FBlockDisk alpha;               // 0x114
    FBlockDisk scale;               // 0x124
    float scaleVary[2];             // 0x134
    FBlockDisk headCell;            // 0x13C
    FBlockDisk tailCell;            // 0x14C - emitter +0xf0
    float tailLength;               // 0x15C - emitter +0xac
    float twinkleSpeed;             // 0x160 - emitter +0x13c
    float twinklePercent;           // 0x164 - emitter +0x140
    float twinkleScale[2];          // 0x168 - min, max: emitter +0x144, +0x148
    float burstMultiplier;          // 0x170 - not read
    float drag;                     // 0x174 - emitter +0x168
    float baseSpin;                 // 0x178 - emitter +0xc0
    float baseSpinVary;             // 0x17C - emitter +0xc4
    float spin;                     // 0x180 - emitter +0xc8
    float spinVary;                 // 0x184 - emitter +0xcc
    uint8_t notRead1[0x18];         // 0x188 - tumble
    float windVector[3];            // 0x1A0 - emitter +0x16c
    float windTime;                 // 0x1AC - emitter +0x178
    uint8_t notRead2[0x10];         // 0x1B0 - follow speeds and scales
    M2ArrayDisk splinePoints;       // 0x1C0 - a spline emitter's curve (type 3)
    M2TrackDisk enabledIn;          // 0x1C8
};
static_assert(sizeof(M2ParticleEmitterDisk) == 0x1DC,
              "M2ParticleEmitterDisk is read straight from the file: 0x1DC bytes, no padding");
static_assert(offsetof(M2ParticleEmitterDisk, lifespanVary) == 0xAC &&
              offsetof(M2ParticleEmitterDisk, emissionRateVary) == 0xC4 &&
              offsetof(M2ParticleEmitterDisk, color) == 0x104 &&
              offsetof(M2ParticleEmitterDisk, scaleVary) == 0x134 &&
              offsetof(M2ParticleEmitterDisk, headCell) == 0x13C &&
              offsetof(M2ParticleEmitterDisk, twinkleSpeed) == 0x160 &&
              offsetof(M2ParticleEmitterDisk, twinkleScale) == 0x168 &&
              offsetof(M2ParticleEmitterDisk, drag) == 0x174 &&
              offsetof(M2ParticleEmitterDisk, baseSpin) == 0x178 &&
              offsetof(M2ParticleEmitterDisk, spinVary) == 0x184 &&
              offsetof(M2ParticleEmitterDisk, windVector) == 0x1A0 &&
              offsetof(M2ParticleEmitterDisk, windTime) == 0x1AC &&
              offsetof(M2ParticleEmitterDisk, splinePoints) == 0x1C0 &&
              offsetof(M2ParticleEmitterDisk, enabledIn) == 0x1C8,
              "M2ParticleEmitterDisk fields must sit where the WotLK client reads them");

// Vanilla particle emitter (0x1F8 bytes): ten contiguous 28-byte tracks, and
// no FBlocks - colour, opacity and scale are three static values each over
// the particle's life, split at `midpoint` (layout confirmed from real files).
struct M2ParticleEmitterDiskVanilla {
    M2ParticleEmitterHeaderDisk header;
    M2TrackDiskVanilla emissionSpeed;      // 0x34
    M2TrackDiskVanilla speedVariation;     // 0x50
    M2TrackDiskVanilla verticalRange;      // 0x6C
    M2TrackDiskVanilla horizontalRange;    // 0x88
    M2TrackDiskVanilla gravity;            // 0xA4
    M2TrackDiskVanilla lifespan;           // 0xC0
    M2TrackDiskVanilla emissionRate;       // 0xDC
    M2TrackDiskVanilla emissionAreaLength; // 0xF8
    M2TrackDiskVanilla emissionAreaWidth;  // 0x114
    M2TrackDiskVanilla deceleration;       // 0x130
    float midpoint;                        // 0x14C - lifecycle split: 0 -> mid -> 1
    uint32_t colorValues[3];               // 0x150 - BGRA, A is the opacity
    float scaleValues[3];                  // 0x15C
    uint8_t notRead[0x90];                 // 0x168
};
static_assert(sizeof(M2ParticleEmitterDiskVanilla) == 0x1F8,
              "M2ParticleEmitterDiskVanilla is read straight from the file: 0x1F8 bytes, no padding");
static_assert(offsetof(M2ParticleEmitterDiskVanilla, deceleration) == 0x130 &&
              offsetof(M2ParticleEmitterDiskVanilla, midpoint) == 0x14C &&
              offsetof(M2ParticleEmitterDiskVanilla, colorValues) == 0x150 &&
              offsetof(M2ParticleEmitterDiskVanilla, scaleValues) == 0x15C,
              "M2ParticleEmitterDiskVanilla fields must sit where vanilla files keep them");

// WotLK ribbon emitter (0xB0 bytes).
struct M2RibbonEmitterDisk {
    int32_t ribbonId;               // 0x00
    uint32_t bone;                  // 0x04
    float position[3];              // 0x08
    M2ArrayDisk textureIndices;     // 0x14 - uint16_t each
    M2ArrayDisk materialIndices;    // 0x1C - uint16_t each
    M2TrackDisk colorTrack;         // 0x24 - vec3 RGB 0..1
    M2TrackDisk alphaTrack;         // 0x38 - fixed16
    M2TrackDisk heightAboveTrack;   // 0x4C - float
    M2TrackDisk heightBelowTrack;   // 0x60 - float
    float edgesPerSecond;           // 0x74
    float edgeLifetime;             // 0x78
    float gravity;                  // 0x7C
    uint16_t textureRows;           // 0x80
    uint16_t textureCols;           // 0x82
    M2TrackDisk texSlotTrack;       // 0x84 - uint16
    M2TrackDisk visibilityTrack;    // 0x98 - uint8 0/1
    int16_t priorityPlane;          // 0xAC
    uint16_t pad;                   // 0xAE
};
// 0xB0 a record in a WotLK model: the emitters of CD_Altar_02.m2 and
// SC_Crystal.m2 sit 0xB0 apart (their bones run 9, 10, 11...). Read 0xAC
// apart, every emitter after the first came from the middle of the one
// before it - its bone, its texture and its tracks garbage - and drew as
// white sheets ("texture 2368 of 3 missing").
static_assert(sizeof(M2RibbonEmitterDisk) == 0xB0,
              "M2RibbonEmitterDisk is read straight from the file: 0xB0 bytes, no padding");
static_assert(offsetof(M2RibbonEmitterDisk, edgesPerSecond) == 0x74 &&
              offsetof(M2RibbonEmitterDisk, texSlotTrack) == 0x84,
              "M2RibbonEmitterDisk fields must sit where the client reads them");

// WotLK light (0x9c bytes), the layout the client walks: two shorts, the
// position, and seven tracks.
struct M2LightDisk {
    uint16_t type;                  // 0x00
    int16_t bone;                   // 0x02
    float position[3];              // 0x04
    M2TrackDisk ambientColor;       // 0x10 - vec3
    M2TrackDisk ambientIntensity;   // 0x24 - float
    M2TrackDisk diffuseColor;       // 0x38 - vec3
    M2TrackDisk diffuseIntensity;   // 0x4C - float
    M2TrackDisk attenuationStart;   // 0x60 - float
    M2TrackDisk attenuationEnd;     // 0x74 - float
    M2TrackDisk visibility;         // 0x88 - uint8
};
static_assert(sizeof(M2LightDisk) == 0x9c,
              "M2LightDisk is read straight from the file: 0x9c bytes, no padding");
static_assert(offsetof(M2LightDisk, ambientColor) == 0x10 &&
                  offsetof(M2LightDisk, diffuseColor) == 0x38 &&
                  offsetof(M2LightDisk, visibility) == 0x88,
              "M2LightDisk tracks must sit where the client fixes them up");

template<typename T>
T readValue(const std::vector<uint8_t>& data, uint32_t offset) {
    if (offset + sizeof(T) > data.size()) {
        return T{};
    }
    T value;
    std::memcpy(&value, &data[offset], sizeof(T));
    return value;
}

// Sanity caps for header-supplied counts. Real-game M2 maximums are
// far below these (Blizzard's largest bones-per-model is ~256, largest
// animations-per-model is ~600). The caps exist purely so a hostile
// or corrupted M2 can't trigger a huge `reserve()` allocation or run
// a multi-billion iteration loop before hitting the per-element bounds
// check inside the loop.
constexpr uint32_t kMaxM2Bones        = 65536;
constexpr uint32_t kMaxM2Animations   = 65536;
constexpr uint32_t kMaxM2UVAnims      = 16384;
constexpr uint32_t kMaxM2Attachments  = 4096;
constexpr uint32_t kMaxM2Cameras      = 64;

inline uint32_t capCount(uint32_t value, uint32_t maxValue, const char* what) {
    if (value > maxValue) {
        core::Logger::getInstance().warning(
            "M2: header field ", what, "=", value,
            " exceeds sanity cap ", maxValue, ", clamping");
        return maxValue;
    }
    return value;
}

template<typename T>
std::vector<T> readArray(const std::vector<uint8_t>& data, uint32_t offset, uint32_t count) {
    std::vector<T> result;
    if (count == 0) return result;
    // Overflow-safe bounds check: avoid uint32 wrap on count * sizeof(T)
    size_t totalBytes = static_cast<size_t>(count) * sizeof(T);
    if (totalBytes / sizeof(T) != count) return result;  // multiplication overflowed
    if (static_cast<size_t>(offset) + totalBytes > data.size()) return result;
    // Sanity cap: refuse allocations > 64MB to prevent garbage counts from OOMing
    if (totalBytes > 64 * 1024 * 1024) return result;

    result.resize(count);
    std::memcpy(result.data(), &data[offset], totalBytes);
    return result;
}

std::string readString(const std::vector<uint8_t>& data, uint32_t offset, uint32_t length) {
    // Use size_t arithmetic to prevent uint32 wraparound (same fix as readArray).
    // A crafted M2 with offset=0xFFFFFFFF, length=2 would wrap to 1 in uint32,
    // passing the check and reading out of bounds.
    if (static_cast<size_t>(offset) + static_cast<size_t>(length) > data.size()) {
        return "";
    }

    // M2 string blocks are C-strings. Some extracted files have a valid
    // string terminated early with embedded NUL and garbage bytes after it.
    // Respect first NUL within the declared length.
    uint32_t actualLen = 0;
    while (actualLen < length && data[offset + actualLen] != 0) {
        actualLen++;
    }

    return std::string(reinterpret_cast<const char*>(&data[offset]), actualLen);
}

enum class TrackType { VEC3, QUAT_COMPRESSED, FLOAT, FIXED16, BYTE_BOOL,
                       QUAT_FLOAT,   // float x,y,z,w: a texture transform's rotation
                       UINT16 };     // a ribbon's texture slot  // float x,y,z,w: a texture transform's rotation

// M2 sequence flag: when set, keyframe data is embedded in the M2 file.
// When clear, data lives in an external .anim file and the M2 offsets are
// .anim-relative - reading them from the M2 produces garbage.
constexpr uint32_t kM2SeqFlagEmbeddedData = 0x20;

/// Sequence `index` of a WotLK camera track of spline keys: the sub-array
/// headers from the M2, the times and keys from `source` (the M2 itself, or
/// the sequence's .anim file). Each key is `components` floats of value, then
/// in- and out-tangent. False where they do not fit.
bool readSplineSequence(const std::vector<uint8_t>& m2, const std::vector<uint8_t>& source, const M2TrackDisk& disk,
                        uint32_t index, uint32_t components, M2SplineTrack::SequenceKeys& out) {
    const uint32_t tsHeader = disk.ofsTimestamps + index * kM2ArrayDiskSize;
    const uint32_t keyHeader = disk.ofsKeys + index * kM2ArrayDiskSize;
    if (static_cast<size_t>(tsHeader) + kM2ArrayDiskSize > m2.size() ||
        static_cast<size_t>(keyHeader) + kM2ArrayDiskSize > m2.size()) {
        return false;
    }
    const M2ArrayDisk times = readValue<M2ArrayDisk>(m2, tsHeader);
    const M2ArrayDisk keys = readValue<M2ArrayDisk>(m2, keyHeader);
    if (times.count == 0 || times.count != keys.count || times.count > 65536) return false;
    auto stamps = readArray<uint32_t>(source, times.offset, times.count);
    auto values = readArray<float>(source, keys.offset, keys.count * components * 3);
    if (stamps.size() != times.count || values.size() != static_cast<size_t>(keys.count) * components * 3) return false;
    out.timestamps = std::move(stamps);
    out.keys = std::move(values);
    return true;
}

/// A WotLK camera track (M2Track<M2SplineKey<T>>); a sequence whose data is
/// in an .anim file (no flag 0x20) is left empty for loadAnimFile.
void readSplineTrack(const std::vector<uint8_t>& m2, const M2TrackDisk& disk, uint32_t components,
                     const std::vector<uint32_t>& sequenceFlags, M2SplineTrack& out) {
    out.interpolationType = disk.interpolationType;
    out.globalSequence = disk.globalSequence;
    out.components = components;
    out.sequences.clear();
    const uint32_t count = std::min(disk.nTimestamps, disk.nKeys);
    if (count == 0 || count > 4096) return;
    out.sequences.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (i < sequenceFlags.size() && !(sequenceFlags[i] & kM2SeqFlagEmbeddedData)) continue;
        readSplineSequence(m2, m2, disk, i, components, out.sequences[i]);
    }
}

// Parse an M2 animation track from the binary data.
// The track uses an "array of arrays" layout: nTimestamps pairs of {count, offset}.
// sequenceFlags: per-sequence flags; sequences without kM2SeqFlagEmbeddedData store
// their keyframe data in external .anim files, so their sub-array offsets must be skipped.
void parseAnimTrack(const std::vector<uint8_t>& data,
                    const M2TrackDisk& disk,
                    M2AnimationTrack& track,
                    TrackType type,
                    const std::vector<uint32_t>& sequenceFlags = {}) {
    track.interpolationType = disk.interpolationType;
    track.globalSequence = disk.globalSequence;

    if (disk.nTimestamps == 0 || disk.nKeys == 0) return;

    uint32_t numSubArrays = disk.nTimestamps;
    // Sanity cap: no model has >4096 animation sequences; garbage counts cause OOM
    if (numSubArrays > 4096) return;
    track.sequences.resize(numSubArrays);

    for (uint32_t i = 0; i < numSubArrays; i++) {
        // Sequences without flag 0x20 have their animation data in external .anim files.
        // Their sub-array offsets are .anim-file-relative, not M2-relative, so reading
        // from the M2 file would produce garbage data.
        if (i < sequenceFlags.size() && !(sequenceFlags[i] & kM2SeqFlagEmbeddedData)) continue;
        // Each sequence's timestamps and keys are an M2Array of their own.
        uint32_t tsHeaderOfs = disk.ofsTimestamps + i * kM2ArrayDiskSize;
        uint32_t keyHeaderOfs = disk.ofsKeys + i * kM2ArrayDiskSize;

        if (tsHeaderOfs + kM2ArrayDiskSize > data.size() ||
            keyHeaderOfs + kM2ArrayDiskSize > data.size()) continue;

        const M2ArrayDisk tsArray = readValue<M2ArrayDisk>(data, tsHeaderOfs);
        const M2ArrayDisk keyArray = readValue<M2ArrayDisk>(data, keyHeaderOfs);
        uint32_t tsCount = tsArray.count;
        uint32_t tsOffset = tsArray.offset;
        uint32_t keyCount = keyArray.count;
        uint32_t keyOffset = keyArray.offset;

        if (tsCount == 0 || keyCount == 0) continue;

        // Validate offsets are within file data (external .anim files have out-of-range offsets)
        if (tsOffset + tsCount * sizeof(uint32_t) > data.size()) continue;

        // Read timestamps
        auto timestamps = readArray<uint32_t>(data, tsOffset, tsCount);
        track.sequences[i].timestamps = std::move(timestamps);

        // Validate key data offset
        size_t keyElementSize;
        if (type == TrackType::FLOAT) keyElementSize = sizeof(float);
        else if (type == TrackType::FIXED16) keyElementSize = sizeof(int16_t);
        else if (type == TrackType::BYTE_BOOL) keyElementSize = sizeof(uint8_t);
        else if (type == TrackType::UINT16) keyElementSize = sizeof(uint16_t);
        else if (type == TrackType::VEC3) keyElementSize = sizeof(float) * 3;
        else if (type == TrackType::QUAT_FLOAT) keyElementSize = sizeof(float) * 4;
        else keyElementSize = sizeof(int16_t) * 4;
        if (keyOffset + keyCount * keyElementSize > data.size()) {
            track.sequences[i].timestamps.clear();
            continue;
        }

        // Read key values
        if (type == TrackType::FLOAT) {
            auto values = readArray<float>(data, keyOffset, keyCount);
            track.sequences[i].floatValues = std::move(values);
        } else if (type == TrackType::FIXED16) {
            // fixed16: int16 where 0x7FFF = 1.0 (color/transparency alpha tracks)
            auto raw = readArray<int16_t>(data, keyOffset, keyCount);
            track.sequences[i].floatValues.reserve(raw.size());
            for (int16_t v : raw) {
                track.sequences[i].floatValues.push_back(
                    std::clamp(static_cast<float>(v) / 32767.0f, 0.0f, 1.0f));
            }
        } else if (type == TrackType::BYTE_BOOL) {
            // One byte per key, and only ever 0 or 1. Reading these as floats
            // turns a 1 into a denormal of about 1.4e-45, which passes for
            // zero at every threshold downstream and hides the ribbon.
            track.sequences[i].floatValues.reserve(keyCount);
            for (uint32_t k = 0; k < keyCount; k++) {
                track.sequences[i].floatValues.push_back(
                    readValue<uint8_t>(data, keyOffset + k) != 0 ? 1.0f : 0.0f);
            }
        } else if (type == TrackType::UINT16) {
            auto raw = readArray<uint16_t>(data, keyOffset, keyCount);
            track.sequences[i].floatValues.reserve(raw.size());
            for (uint16_t v : raw) track.sequences[i].floatValues.push_back(static_cast<float>(v));
        } else if (type == TrackType::QUAT_FLOAT) {
            // Uncompressed C4Quaternion, x y z w: the client steps a texture
            // transform's rotation keys 16 bytes apart.
            struct QuatDisk { float x, y, z, w; };
            auto values = readArray<QuatDisk>(data, keyOffset, keyCount);
            track.sequences[i].quatValues.reserve(values.size());
            for (const auto& v : values) {
                glm::quat q(v.w, v.x, v.y, v.z);
                const float len = glm::length(q);
                track.sequences[i].quatValues.push_back(
                    (std::isfinite(len) && len > 0.001f) ? q / len : glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
            }
        } else if (type == TrackType::VEC3) {
            // Translation/scale: float[3] per key
            struct Vec3Disk { float x, y, z; };
            auto values = readArray<Vec3Disk>(data, keyOffset, keyCount);
            track.sequences[i].vec3Values.reserve(values.size());
            for (const auto& v : values) {
                track.sequences[i].vec3Values.emplace_back(v.x, v.y, v.z);
            }
        } else {
            // Rotation: compressed quaternion int16[4] per key
            auto compressed = readArray<CompressedQuat>(data, keyOffset, keyCount);
            track.sequences[i].quatValues.reserve(compressed.size());
            for (const auto& cq : compressed) {
                // M2 compressed quaternion: offset mapping, NOT simple division
                // int16 range [-32768..32767] maps to float [-1..1] with offset
                // Kept as the file has it (PackedQuat), decoded and normalised as
                // this did when read.
                track.sequences[i].quatValues.push_back(PackedQuat::fromDisk(cq.x, cq.y, cq.z, cq.w));
            }
        }
    }
    // The sequences skipped above (in an .anim file, out of range, unreadable)
    // keep no record (M2AnimationTrack::SequenceTable).
    track.sequences.dropEmpty();
}

// Vanilla M2 range: indices into flat timestamp/key arrays for a given sequence
struct M2Range { uint32_t start; uint32_t end; };

// Parse a vanilla/TBC M2 animation track (version < 264).
// Both use flat arrays with per-sequence M2Range indices, unlike WotLK's array-of-arrays.
// Rotation key format differs by version:
//   - Vanilla (v256): C4Quaternion, full float[4] (16 bytes/key)
//   - TBC (v260-263): compressed int16[4] quaternion (8 bytes/key), like WotLK
// Set compressedQuat=true for TBC rotation tracks.
void parseAnimTrackVanilla(const std::vector<uint8_t>& data,
                           const M2TrackDiskVanilla& disk,
                           M2AnimationTrack& track,
                           TrackType type,
                           bool compressedQuat = false) {
    track.interpolationType = disk.interpolationType;
    track.globalSequence = disk.globalSequence;

    if (disk.nTimestamps == 0 || disk.nKeys == 0) return;
    // Sanity caps
    if (disk.nTimestamps > 100000 || disk.nKeys > 100000) return;

    // Validate flat timestamp array
    if (disk.ofsTimestamps + disk.nTimestamps * sizeof(uint32_t) > data.size()) return;
    auto allTimestamps = readArray<uint32_t>(data, disk.ofsTimestamps, disk.nTimestamps);

    // Validate flat key array. Rotation key stride depends on version:
    // vanilla = float[4] (16 bytes), TBC = compressed int16[4] (8 bytes).
    size_t keySize;
    if (type == TrackType::FLOAT) keySize = sizeof(float);
    else if (type == TrackType::FIXED16) keySize = sizeof(int16_t);
    else if (type == TrackType::VEC3) keySize = sizeof(float) * 3;
    else keySize = compressedQuat ? sizeof(int16_t) * 4 : sizeof(float) * 4;
    if (disk.ofsKeys + disk.nKeys * keySize > data.size()) return;

    // Read per-sequence ranges
    std::vector<M2Range> ranges;
    if (disk.nRanges > 0 && disk.ofsRanges > 0 &&
        disk.nRanges < 4096 &&
        disk.ofsRanges + disk.nRanges * sizeof(M2Range) <= data.size()) {
        ranges = readArray<M2Range>(data, disk.ofsRanges, disk.nRanges);
    }

    // If no ranges, treat entire array as one sequence
    if (ranges.empty()) {
        ranges.push_back({.start = 0, .end = disk.nTimestamps});
    }

    // Read the flat key array ONCE before the per-sequence loop. Previously
    // readArray was called inside the loop on every iteration, re-parsing and
    // copying the entire array (O(sequences × keys) redundant memcpy).
    struct Vec3Disk { float x, y, z; };
    struct C4Quaternion { float x, y, z, w; };
    std::vector<float> allFloatKeys;
    std::vector<Vec3Disk> allVec3Keys;
    std::vector<C4Quaternion> allQuatKeys;
    std::vector<CompressedQuat> allCompQuatKeys;
    if (type == TrackType::FLOAT) {
        allFloatKeys = readArray<float>(data, disk.ofsKeys, disk.nKeys);
    } else if (type == TrackType::FIXED16) {
        auto raw = readArray<int16_t>(data, disk.ofsKeys, disk.nKeys);
        allFloatKeys.reserve(raw.size());
        for (int16_t v : raw) {
            allFloatKeys.push_back(std::clamp(static_cast<float>(v) / 32767.0f, 0.0f, 1.0f));
        }
    } else if (type == TrackType::VEC3) {
        allVec3Keys = readArray<Vec3Disk>(data, disk.ofsKeys, disk.nKeys);
    } else if (compressedQuat) {
        allCompQuatKeys = readArray<CompressedQuat>(data, disk.ofsKeys, disk.nKeys);
    } else {
        allQuatKeys = readArray<C4Quaternion>(data, disk.ofsKeys, disk.nKeys);
    }

    track.sequences.resize(ranges.size());

    for (size_t i = 0; i < ranges.size(); i++) {
        uint32_t start = ranges[i].start;
        uint32_t end = ranges[i].end;
        if (start >= end || start >= disk.nTimestamps) continue;
        end = std::min(end, disk.nTimestamps);

        track.sequences[i].timestamps.assign(
            allTimestamps.begin() + start, allTimestamps.begin() + end);
        if (!track.sequences[i].timestamps.empty()) {
            uint32_t firstTime = track.sequences[i].timestamps[0];
            for (auto& ts : track.sequences[i].timestamps) {
                ts -= firstTime;
            }
        }

        if (start >= disk.nKeys) continue;
        uint32_t keyEnd = std::min(end, disk.nKeys);
        uint32_t keyCount = keyEnd - start;

        if (type == TrackType::FLOAT || type == TrackType::FIXED16) {
            track.sequences[i].floatValues.assign(
                allFloatKeys.begin() + start, allFloatKeys.begin() + start + keyCount);
        } else if (type == TrackType::VEC3) {
            track.sequences[i].vec3Values.reserve(keyCount);
            for (uint32_t k = start; k < start + keyCount; k++) {
                track.sequences[i].vec3Values.emplace_back(
                    allVec3Keys[k].x, allVec3Keys[k].y, allVec3Keys[k].z);
            }
        } else if (compressedQuat) {
            // TBC: compressed int16[4] quaternion - same offset mapping as WotLK
            track.sequences[i].quatValues.reserve(keyCount);
            for (uint32_t k = start; k < start + keyCount; k++) {
                const auto& cq = allCompQuatKeys[k];
                // Kept as the file has it (PackedQuat), decoded and normalised as
                // this did when read.
                track.sequences[i].quatValues.push_back(PackedQuat::fromDisk(cq.x, cq.y, cq.z, cq.w));
            }
        } else {
            // Vanilla: C4Quaternion - full float[4] per key (XYZW on disk)
            track.sequences[i].quatValues.reserve(keyCount);
            for (uint32_t k = start; k < start + keyCount; k++) {
                const auto& fq = allQuatKeys[k];
                // Disk order: XYZW, glm::quat constructor: (w, x, y, z)
                glm::quat q(fq.w, fq.x, fq.y, fq.z);
                float len = glm::length(q);
                if (len > 0.001f) q = q / len;
                else q = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
                track.sequences[i].quatValues.push_back(q);
            }
        }
    }
    track.sequences.dropEmpty();
}

// What an FBlock's keys are.
enum class FBlockValue {
    Color,  // C3Vector, 3 floats in 0-255 range
    Alpha,  // uint16, 32767 = opaque
    Scale,  // float pair, x kept
    Cell,   // uint16 texture cell, kept as it is
};

// Parse an FBlock (particle lifetime curve) from its 16-byte on-disk header.
// FBlocks are like M2Track but WITHOUT the interpolationType/globalSequence prefix.
void parseFBlock(const std::vector<uint8_t>& data, const FBlockDisk& disk,
                 M2FBlock& fb, FBlockValue valueType) {
    if (disk.nTimestamps == 0 || disk.nKeys == 0) return;
    // Sanity cap: particle FBlocks typically have 3 keyframes
    if (disk.nTimestamps > 1024 || disk.nKeys > 1024) return;

    // FBlock timestamps are uint16 (not sub-arrays), stored directly
    if (disk.ofsTimestamps + disk.nTimestamps * sizeof(uint16_t) > data.size()) return;

    auto rawTs = readArray<uint16_t>(data, disk.ofsTimestamps, disk.nTimestamps);
    uint16_t maxTs = 1;
    for (auto t : rawTs) { if (t > maxTs) maxTs = t; }
    fb.timestamps.reserve(rawTs.size());
    for (auto t : rawTs) {
        fb.timestamps.push_back(static_cast<float>(t) / static_cast<float>(maxTs));
    }

    uint32_t nKeys = disk.nKeys;
    uint32_t ofsKeys = disk.ofsKeys;

    if (valueType == FBlockValue::Color) {
        // Color: C3Vector (3 × float per key, values in 0-255 range)
        if (ofsKeys + nKeys * 12 > data.size()) return;
        fb.vec3Values.reserve(nKeys);
        for (uint32_t i = 0; i < nKeys; i++) {
            float r = readValue<float>(data, ofsKeys + i * 12 + 0);
            float g = readValue<float>(data, ofsKeys + i * 12 + 4);
            float b = readValue<float>(data, ofsKeys + i * 12 + 8);
            fb.vec3Values.emplace_back(r / 255.0f, g / 255.0f, b / 255.0f);
        }
    } else if (valueType == FBlockValue::Cell) {
        // Cell numbers: uint16 per key, kept as they are
        if (ofsKeys + nKeys * sizeof(uint16_t) > data.size()) return;
        auto rawCells = readArray<uint16_t>(data, ofsKeys, nKeys);
        fb.floatValues.reserve(nKeys);
        for (auto c : rawCells) fb.floatValues.push_back(static_cast<float>(c));
    } else if (valueType == FBlockValue::Alpha) {
        // Alpha: uint16 per key
        if (ofsKeys + nKeys * sizeof(uint16_t) > data.size()) return;
        auto rawAlpha = readArray<uint16_t>(data, ofsKeys, nKeys);
        fb.floatValues.reserve(nKeys);
        for (auto a : rawAlpha) {
            fb.floatValues.push_back(static_cast<float>(a) / 32767.0f);
        }
    } else if (valueType == FBlockValue::Scale) {
        // Scale: float pair {x, y} per key, store x
        if (ofsKeys + nKeys * 8 > data.size()) return;
        fb.floatValues.reserve(nKeys);
        for (uint32_t i = 0; i < nKeys; i++) {
            float x = readValue<float>(data, ofsKeys + i * 8);
            fb.floatValues.push_back(x);
        }
    }
}

} // anonymous namespace

M2Model M2Loader::load(const std::vector<uint8_t>& m2Data) {
    M2Model model;

    // Read header with version-aware field parsing.
    // Vanilla M2 (version < 264) has 3 extra fields totaling +20 bytes:
    //   +8: playableAnimLookup M2Array (after animationLookup)
    //   +4: ofsViews (after nViews, making it a full M2Array)
    //   +8: unknown extra M2Array (after texReplace, before renderFlags)
    // See M2HeaderVanilla. Also: vanilla bones are 108 bytes (no boneNameCRC),
    // sequences are 68 bytes.
    constexpr size_t COMMON_PREFIX_SIZE = offsetof(M2Header, nBones); // magic through ofsAnimationLookup

    if (m2Data.size() < COMMON_PREFIX_SIZE + 16) { // Need at least some fields after prefix
        core::Logger::getInstance().error("M2 data too small");
        return model;
    }

    M2Header header;
    std::memset(&header, 0, sizeof(header));
    // Read common prefix (magic through ofsAnimationLookup) - same for all versions
    std::memcpy(&header, m2Data.data(), COMMON_PREFIX_SIZE);

    // Verify magic
    if (std::strncmp(header.magic, "MD20", 4) != 0) {
        core::Logger::getInstance().error("Invalid M2 magic: expected MD20");
        return model;
    }

    uint32_t ofsViews = 0;

    if (header.version < 264) {
        // Vanilla M2: the longer header, as far as the file has it. Fields
        // past the end of a short file stay zero, as do the bounds when the
        // file stops inside them.
        M2HeaderVanilla vanilla{};
        const size_t available = std::min(m2Data.size(), sizeof(vanilla)) & ~size_t{3};
        std::memcpy(&vanilla, m2Data.data(), available);
        model.hasVertexBox = m2Data.size() >= offsetof(M2HeaderVanilla, nBoundingTriangles);
        header = headerFromVanilla(vanilla, model.hasVertexBox);
        // nViews + ofsViews (vanilla has both, WotLK has only nViews)
        ofsViews = vanilla.ofsViews;

        core::Logger::getInstance().debug("Vanilla M2 (version ", header.version,
            "): nVerts=", header.nVertices, " nViews=", header.nViews,
            " ofsViews=", ofsViews, " nTex=", header.nTextures);
    } else {
        // WotLK: the header as it is on disk (no extra fields)
        if (m2Data.size() < sizeof(M2Header)) {
            core::Logger::getInstance().error("M2 data too small for WotLK header");
            return model;
        }
        std::memcpy(&header, m2Data.data(), sizeof(M2Header));
        model.hasVertexBox = true;
    }

    core::Logger::getInstance().debug("Loading M2 model (version ", header.version, ")");

    // Read model name
    if (header.nameLength > 0 && header.nameOffset > 0) {
        model.name = readString(m2Data, header.nameOffset, header.nameLength);
    }

    model.version = header.version;
    model.globalFlags = header.globalFlags;

    // M2 binary layout splits three ways, not two. TBC (v260-263) shares the
    // extended header / 68-byte sequences / 48-byte attachments / 504-byte
    // particle emitters with vanilla, but introduced the boneNameCRC field
    // (112-byte bones vs vanilla's 108), compressed int16[4] rotation
    // quaternions (vs vanilla's float[4]), and 48-byte embedded skin submeshes
    // (vs vanilla's 32). Treating TBC as plain vanilla misaligns every bone
    // after the first, producing garbage pivots - the "vertex explosion" bug.
    const bool isTBC = (header.version >= 260 && header.version < 264);

    // Bounding box
    model.boundMin = glm::vec3(header.boundingBox[0], header.boundingBox[1], header.boundingBox[2]);
    model.boundMax = glm::vec3(header.boundingBox[3], header.boundingBox[4], header.boundingBox[5]);
    model.boundRadius = header.boundingRadius;
    if (model.hasVertexBox) {
        model.vertexBoxMin = glm::vec3(header.vertexBox[0], header.vertexBox[1], header.vertexBox[2]);
        model.vertexBoxMax = glm::vec3(header.vertexBox[3], header.vertexBox[4], header.vertexBox[5]);
        model.vertexRadius = header.vertexRadius;
    }

    // Read vertices
    if (header.nVertices > 0 && header.ofsVertices > 0) {
        auto diskVerts = readArray<M2VertexDisk>(m2Data, header.ofsVertices, header.nVertices);
        model.vertices.reserve(diskVerts.size());

        for (const auto& dv : diskVerts) {
            M2Vertex v;
            v.position = glm::vec3(dv.pos[0], dv.pos[1], dv.pos[2]);
            std::memcpy(v.boneWeights, dv.boneWeights, 4);
            std::memcpy(v.boneIndices, dv.boneIndices, 4);
            v.normal = glm::vec3(dv.normal[0], dv.normal[1], dv.normal[2]);
            v.texCoords[0] = glm::vec2(dv.texCoords[0][0], dv.texCoords[0][1]);
            v.texCoords[1] = glm::vec2(dv.texCoords[1][0], dv.texCoords[1][1]);
            model.vertices.push_back(v);
        }

        core::Logger::getInstance().debug("  Vertices: ", model.vertices.size());
    }

    // Read animation sequences (needed before bones to know sequence count)
    // Vanilla/TBC sequences live on one shared global timeline; events and
    // tracks reference it via absolute timestamps, so keep each sequence's
    // [start, end) window for mapping those back to sequence-local time.
    std::vector<std::pair<uint32_t, uint32_t>> vanillaSeqWindows;
    if (header.nAnimations > 0 && header.ofsAnimations > 0) {
        header.nAnimations = capCount(header.nAnimations, kMaxM2Animations, "nAnimations");
        model.sequences.reserve(header.nAnimations);

        if (header.version < 264) {
            // Vanilla: 68-byte sequence struct (has startTimestamp + endTimestamp)
            auto diskSeqs = readArray<M2SequenceDiskVanilla>(m2Data, header.ofsAnimations, header.nAnimations);
            vanillaSeqWindows.reserve(diskSeqs.size());
            for (const auto& ds : diskSeqs) {
                vanillaSeqWindows.emplace_back(ds.startTimestamp, ds.endTimestamp);
                M2Sequence seq;
                seq.id = ds.id;
                seq.variationIndex = ds.variationIndex;
                seq.duration = (ds.endTimestamp > ds.startTimestamp)
                    ? (ds.endTimestamp - ds.startTimestamp) : ds.endTimestamp;
                seq.movingSpeed = ds.movingSpeed;
                seq.flags = ds.flags;
                seq.frequency = ds.frequency;
                seq.replayMin = ds.replayMin;
                seq.replayMax = ds.replayMax;
                seq.blendTime = ds.blendTime;
                seq.boundMin = glm::vec3(ds.bounds[0], ds.bounds[1], ds.bounds[2]);
                seq.boundMax = glm::vec3(ds.bounds[3], ds.bounds[4], ds.bounds[5]);
                seq.boundRadius = ds.boundRadius;
                seq.nextAnimation = ds.nextAnimation;
                seq.aliasNext = ds.aliasNext;
                model.sequences.push_back(seq);
            }
        } else {
            // WotLK: 64-byte sequence struct
            auto diskSeqs = readArray<M2SequenceDisk>(m2Data, header.ofsAnimations, header.nAnimations);
            for (const auto& ds : diskSeqs) {
                M2Sequence seq;
                seq.id = ds.id;
                seq.variationIndex = ds.variationIndex;
                seq.duration = ds.duration;
                seq.movingSpeed = ds.movingSpeed;
                seq.flags = ds.flags;
                seq.frequency = ds.frequency;
                seq.replayMin = ds.replayMin;
                seq.replayMax = ds.replayMax;
                seq.blendTime = ds.blendTime;
                seq.boundMin = glm::vec3(ds.bounds[0], ds.bounds[1], ds.bounds[2]);
                seq.boundMax = glm::vec3(ds.bounds[3], ds.bounds[4], ds.bounds[5]);
                seq.boundRadius = ds.boundRadius;
                seq.nextAnimation = ds.nextAnimation;
                seq.aliasNext = ds.aliasNext;
                model.sequences.push_back(seq);
            }
        }

        core::Logger::getInstance().debug("  Animation sequences: ", model.sequences.size());
    }

    // Read global sequence durations (used by environmental animations: smoke, fire, etc.)
    if (header.nGlobalSequences > 0 && header.ofsGlobalSequences > 0) {
        model.globalSequenceDurations = readArray<uint32_t>(m2Data,
            header.ofsGlobalSequences, header.nGlobalSequences);
        core::Logger::getInstance().debug("  Global sequences: ", model.globalSequenceDurations.size());
    }

    // Read animation events, keeping the $FSD (footfall) timestamps that sync
    // footstep audio to the frames where feet actually strike the ground.
    // WotLK events are 36 bytes with per-sequence timestamp arrays; vanilla/TBC
    // events are 44 bytes with a flat global-timeline array bucketed here by
    // each sequence's [start, end) window.
    if (header.nEvents > 0 && header.nEvents < 512 && header.ofsEvents > 0 &&
        !model.sequences.empty()) {
        const bool wotlkEvents = header.version >= 264;
        const size_t eventSize = wotlkEvents ? sizeof(M2EventDisk) : sizeof(M2EventDiskVanilla);
        model.footstepEventTimes.resize(model.sequences.size());

        size_t footfallStamps = 0;
        model.events.reserve(header.nEvents);
        for (uint32_t e = 0; e < header.nEvents; e++) {
            size_t base = header.ofsEvents + e * eventSize;
            if (base + eventSize > m2Data.size()) break;
            // The two layouts agree up to the track's interpolation ranges.
            const M2EventDisk disk = readValue<M2EventDisk>(m2Data, base);
            M2Model::M2Event event;
            std::memcpy(&event.id, disk.identifier, sizeof(event.id));
            event.data = disk.data;
            event.bone = disk.bone;
            event.globalSequence = disk.globalSequence;
            event.position = glm::vec3(disk.position[0], disk.position[1], disk.position[2]);
            event.times.resize(model.sequences.size());

            if (wotlkEvents) {
                uint32_t nArrays = disk.timestamps.count;
                uint32_t ofsArrays = disk.timestamps.offset;
                uint32_t count = std::min<uint32_t>(nArrays, model.sequences.size());
                for (uint32_t s = 0; s < count; s++) {
                    // Count and offset read one at a time: a table cut off
                    // between them keeps its count.
                    const uint32_t arrayOfs = ofsArrays + s * kM2ArrayDiskSize;
                    uint32_t nTs = readValue<uint32_t>(m2Data, arrayOfs + offsetof(M2ArrayDisk, count));
                    uint32_t ofsTs = readValue<uint32_t>(m2Data, arrayOfs + offsetof(M2ArrayDisk, offset));
                    if (nTs == 0 || nTs > 1024) continue;
                    if (ofsTs + nTs * sizeof(uint32_t) > m2Data.size()) continue;
                    event.times[s] = readArray<uint32_t>(m2Data, ofsTs, nTs);
                }
            } else {
                const M2EventDiskVanilla vanillaDisk = readValue<M2EventDiskVanilla>(m2Data, base);
                uint32_t nTs = vanillaDisk.timestamps.count;
                uint32_t ofsTs = vanillaDisk.timestamps.offset;
                if (nTs != 0 && nTs <= 100000 && ofsTs + nTs * sizeof(uint32_t) <= m2Data.size()) {
                    auto stamps = readArray<uint32_t>(m2Data, ofsTs, nTs);
                    for (size_t s = 0; s < vanillaSeqWindows.size() && s < event.times.size(); s++) {
                        uint32_t start = vanillaSeqWindows[s].first;
                        uint32_t end = vanillaSeqWindows[s].second;
                        if (start >= end) continue;
                        for (uint32_t ts : stamps) {
                            if (ts >= start && ts < end) event.times[s].push_back(ts - start);
                        }
                    }
                }
            }
            for (auto& list : event.times) std::sort(list.begin(), list.end());

            if (std::memcmp(disk.identifier, "$FSD", 4) == 0) {
                for (size_t s = 0; s < event.times.size(); s++) {
                    auto& out = model.footstepEventTimes[s];
                    out.insert(out.end(), event.times[s].begin(), event.times[s].end());
                    footfallStamps += event.times[s].size();
                }
            }
            model.events.push_back(std::move(event));
        }

        for (auto& list : model.footstepEventTimes) {
            std::sort(list.begin(), list.end());
        }
        if (footfallStamps > 0) {
            core::Logger::getInstance().debug("  Footfall events: ", footfallStamps, " timestamps");
        }
    }

    // Read bones with full animation track data
    if (header.nBones > 0 && header.ofsBones > 0) {
        header.nBones = capCount(header.nBones, kMaxM2Bones, "nBones");
        size_t boneStructSize = (header.version >= 264) ? sizeof(M2BoneDisk)
                              : isTBC                    ? sizeof(M2BoneDiskTBC)
                                                         : sizeof(M2BoneDiskVanilla);
        uint64_t expectedBoneSize = static_cast<uint64_t>(header.nBones) * boneStructSize;
        if (header.ofsBones + expectedBoneSize > m2Data.size()) {
            core::Logger::getInstance().warning("M2 bone data extends beyond file, loading with fallback");
        }

        model.bones.reserve(header.nBones);
        int bonesWithKeyframes = 0;

        // Build per-sequence flags to skip external-data sequences during M2 parse
        std::vector<uint32_t> seqFlags;
        seqFlags.reserve(model.sequences.size());
        for (const auto& seq : model.sequences) {
            seqFlags.push_back(seq.flags);
        }

        for (uint32_t boneIdx = 0; boneIdx < header.nBones; boneIdx++) {
            uint32_t boneOffset = header.ofsBones + boneIdx * boneStructSize;
            if (boneOffset + boneStructSize > m2Data.size()) {
                // Fallback: create identity bone
                M2Bone bone;
                bone.keyBoneId = -1;
                bone.flags = 0;
                bone.parentBone = -1;
                bone.submeshId = 0;
                bone.pivot = glm::vec3(0.0f);
                model.bones.push_back(bone);
                continue;
            }

            M2Bone bone;

            if (header.version >= 264) {
                // WotLK: 88-byte bone, array-of-arrays tracks, compressed quats
                M2BoneDisk db = readValue<M2BoneDisk>(m2Data, boneOffset);
                bone.keyBoneId = db.keyBoneId;
                bone.flags = db.flags;
                bone.parentBone = db.parentBone;
                bone.submeshId = db.submeshId;
                bone.pivot = glm::vec3(db.pivot[0], db.pivot[1], db.pivot[2]);
                parseAnimTrack(m2Data, db.translation, bone.translation, TrackType::VEC3, seqFlags);
                parseAnimTrack(m2Data, db.rotation, bone.rotation, TrackType::QUAT_COMPRESSED, seqFlags);
                parseAnimTrack(m2Data, db.scale, bone.scale, TrackType::VEC3, seqFlags);
            } else if (isTBC) {
                // TBC: 112-byte bone (boneNameCRC), flat tracks with ranges,
                // compressed int16[4] rotation quaternions.
                M2BoneDiskTBC db = readValue<M2BoneDiskTBC>(m2Data, boneOffset);
                bone.keyBoneId = db.keyBoneId;
                bone.flags = db.flags;
                bone.parentBone = db.parentBone;
                bone.submeshId = db.submeshId;
                bone.pivot = glm::vec3(db.pivot[0], db.pivot[1], db.pivot[2]);
                parseAnimTrackVanilla(m2Data, db.translation, bone.translation, TrackType::VEC3);
                parseAnimTrackVanilla(m2Data, db.rotation, bone.rotation, TrackType::QUAT_COMPRESSED, /*compressedQuat=*/true);
                parseAnimTrackVanilla(m2Data, db.scale, bone.scale, TrackType::VEC3);
            } else {
                // Vanilla: 108-byte bone (no boneNameCRC), flat tracks with
                // ranges, full float[4] rotation quaternions.
                M2BoneDiskVanilla db = readValue<M2BoneDiskVanilla>(m2Data, boneOffset);
                bone.keyBoneId = db.keyBoneId;
                bone.flags = db.flags;
                bone.parentBone = db.parentBone;
                bone.submeshId = db.submeshId;
                bone.pivot = glm::vec3(db.pivot[0], db.pivot[1], db.pivot[2]);
                parseAnimTrackVanilla(m2Data, db.translation, bone.translation, TrackType::VEC3);
                parseAnimTrackVanilla(m2Data, db.rotation, bone.rotation, TrackType::QUAT_COMPRESSED);
                parseAnimTrackVanilla(m2Data, db.scale, bone.scale, TrackType::VEC3);
            }

            if (bone.translation.hasData() || bone.rotation.hasData() || bone.scale.hasData()) {
                bonesWithKeyframes++;
            }

            model.bones.push_back(bone);
        }

        core::Logger::getInstance().debug("  Bones: ", model.bones.size(),
            " (", bonesWithKeyframes, " with keyframes)");
    }

    // Read textures
    if (header.nTextures > 0 && header.ofsTextures > 0) {
        auto diskTextures = readArray<M2TextureDisk>(m2Data, header.ofsTextures, header.nTextures);
        model.textures.reserve(diskTextures.size());

        for (const auto& dt : diskTextures) {
            M2Texture tex;
            tex.type = dt.type;
            tex.flags = dt.flags;

            if (dt.nameLength > 0 && dt.nameOffset > 0) {
                tex.filename = readString(m2Data, dt.nameOffset, dt.nameLength);
            }

            model.textures.push_back(tex);
        }

        core::Logger::getInstance().debug("  Textures: ", model.textures.size());
    }

    // Read texture lookup
    if (header.nTexLookup > 0 && header.ofsTexLookup > 0) {
        model.textureLookup = readArray<uint16_t>(m2Data, header.ofsTexLookup, header.nTexLookup);
    }
    if (header.nTexUnits > 0 && header.ofsTexUnits > 0) {
        model.textureCoordCombos = readArray<uint16_t>(m2Data, header.ofsTexUnits, header.nTexUnits);
    }
    // The combiner combos sit after the WotLK header, present when global flag
    // 0x8 says so.
    if (header.version >= 264 && (header.globalFlags & 0x8) != 0 &&
        m2Data.size() >= sizeof(M2Header) + sizeof(M2ArrayDisk)) {
        const M2ArrayDisk combos = readValue<M2ArrayDisk>(m2Data, sizeof(M2Header));
        if (combos.count > 0 && combos.count < 65536 && combos.offset > 0) {
            model.textureCombinerCombos = readArray<uint16_t>(m2Data, combos.offset, combos.count);
        }
    }

    // Parse color animation alpha tracks (M2Color: vec3 color track + fixed16 alpha track).
    // WotLK: two 20-byte M2TrackDisk headers (40 bytes/color).
    // Vanilla/TBC (<264): two 28-byte M2TrackDiskVanilla headers (56 bytes/color).
    // The alpha track gates per-batch visibility per animation - e.g. the peasant
    // lumberjack's carry model has two wood-bundle submeshes, and only one is
    // alpha-1 in any given animation.
    if (header.nColors > 0 && header.ofsColors > 0 && header.nColors < 4096) {
        std::vector<uint32_t> seqFlags;
        seqFlags.reserve(model.sequences.size());
        for (const auto& seq : model.sequences) seqFlags.push_back(seq.flags);

        const bool wotlk = header.version >= 264;
        const uint32_t colorSize = m2ColorRecordSize(wotlk);       // M2ColorDisk(Vanilla)
        const uint32_t alphaOfs  = m2ColorAlphaTrackOffset(wotlk); // skip the vec3 color track
        model.colorAlphas.reserve(header.nColors);
        model.colorRGB.reserve(header.nColors);
        model.colorAlphaTracks.resize(header.nColors);
        model.colorRGBTracks.resize(header.nColors);
        for (uint32_t ci = 0; ci < header.nColors; ci++) {
            uint32_t alphaTrackOfs = header.ofsColors + ci * colorSize + alphaOfs;
            M2AnimationTrack& track = model.colorAlphaTracks[ci];
            if (wotlk) {
                if (alphaTrackOfs + sizeof(M2TrackDisk) <= m2Data.size()) {
                    M2TrackDisk td = readValue<M2TrackDisk>(m2Data, alphaTrackOfs);
                    parseAnimTrack(m2Data, td, track, TrackType::FIXED16, seqFlags);
                }
            } else {
                if (alphaTrackOfs + sizeof(M2TrackDiskVanilla) <= m2Data.size()) {
                    M2TrackDiskVanilla td = readValue<M2TrackDiskVanilla>(m2Data, alphaTrackOfs);
                    parseAnimTrackVanilla(m2Data, td, track, TrackType::FIXED16);
                }
            }
            // At-rest alpha (first key of the first sequence with data) - used by
            // renderers that don't evaluate the track per frame.
            float alpha = 1.0f;
            for (const auto& seq : track.sequences) {
                if (!seq.floatValues.empty()) {
                    alpha = seq.floatValues[0];
                    break;
                }
            }
            model.colorAlphas.push_back(alpha);

            // The vec3 colour track sits at the front of the same record, and
            // its at-rest value is what tints the batch. Skipping it left every
            // tinted card the colour of its texture: Orgrimmar's bonfire glow
            // is authored white and carries (1.0, 0.329, 0.0) here, so the
            // fire rendered as a white blob.
            // The vec3 colour track sits at the front of the same record and
            // its at-rest value tints the batch. The two versions store the
            // keys differently and reading one as the other gives a plausible
            // colour rather than a failure: WotLK nests an array per sequence
            // behind the track's key array, vanilla points straight at the
            // values. See m2ColorTrackFirstKeyOffset.
            glm::vec3 rgb(1.0f);
            const uint32_t colorTrackOfs = header.ofsColors + ci * colorSize;
            // The whole track, for the renderers that animate it.
            if (wotlk) {
                if (colorTrackOfs + sizeof(M2TrackDisk) <= m2Data.size()) {
                    parseAnimTrack(m2Data, readValue<M2TrackDisk>(m2Data, colorTrackOfs),
                                   model.colorRGBTracks[ci], TrackType::VEC3, seqFlags);
                }
            } else if (colorTrackOfs + sizeof(M2TrackDiskVanilla) <= m2Data.size()) {
                parseAnimTrackVanilla(m2Data, readValue<M2TrackDiskVanilla>(m2Data, colorTrackOfs),
                                      model.colorRGBTracks[ci], TrackType::VEC3);
            }
            uint32_t rgbOfs = 0;
            if (m2ColorTrackFirstKeyOffset(m2Data.size(), colorTrackOfs, wotlk,
                                           [&](uint32_t at) {
                                               return readValue<uint32_t>(m2Data, at);
                                           },
                                           rgbOfs)) {
                rgb.x = readValue<float>(m2Data, rgbOfs + 0);
                rgb.y = readValue<float>(m2Data, rgbOfs + 4);
                rgb.z = readValue<float>(m2Data, rgbOfs + 8);
                if (!std::isfinite(rgb.x) || !std::isfinite(rgb.y) ||
                    !std::isfinite(rgb.z)) {
                    rgb = glm::vec3(1.0f);
                }
                rgb = glm::clamp(rgb, glm::vec3(0.0f), glm::vec3(1.0f));
            }
            model.colorRGB.push_back(rgb);
        }
    }

    // Read bone lookup table (vertex bone indices reference this to get actual bone index)
    if (header.nBoneLookupTable > 0 && header.ofsBoneLookupTable > 0) {
        model.boneLookupTable = readArray<uint16_t>(m2Data, header.ofsBoneLookupTable, header.nBoneLookupTable);
        core::Logger::getInstance().debug("  BoneLookupTable: ", model.boneLookupTable.size(), " entries");
    }

    // Read render flags / materials (blend modes)
    if (header.nRenderFlags > 0 && header.ofsRenderFlags > 0) {
        struct M2MaterialDisk { uint16_t flags; uint16_t blendMode; };
        auto diskMats = readArray<M2MaterialDisk>(m2Data, header.ofsRenderFlags, header.nRenderFlags);
        model.materials.reserve(diskMats.size());
        for (const auto& dm : diskMats) {
            M2Material mat;
            mat.flags = dm.flags;
            mat.blendMode = dm.blendMode;
            model.materials.push_back(mat);
        }
        core::Logger::getInstance().debug("  Materials: ", model.materials.size());
    }

    // Read texture transforms (UV animation data)
    if (header.nUVAnimation > 0 && header.ofsUVAnimation > 0) {
        // Build per-sequence flags for skipping external .anim data
        std::vector<uint32_t> seqFlags;
        seqFlags.reserve(model.sequences.size());
        for (const auto& seq : model.sequences) {
            seqFlags.push_back(seq.flags);
        }

        size_t uvStructSize = (header.version >= 264)
            ? sizeof(M2TextureTransformDisk)
            : sizeof(M2TextureTransformDiskVanilla);

        header.nUVAnimation = capCount(header.nUVAnimation, kMaxM2UVAnims, "nUVAnimation");
        model.textureTransforms.reserve(header.nUVAnimation);
        for (uint32_t i = 0; i < header.nUVAnimation; i++) {
            uint32_t ofs = header.ofsUVAnimation + i * uvStructSize;
            if (ofs + uvStructSize > m2Data.size()) break;

            M2TextureTransform tt;
            if (header.version >= 264) {
                M2TextureTransformDisk dt = readValue<M2TextureTransformDisk>(m2Data, ofs);
                parseAnimTrack(m2Data, dt.translation, tt.translation, TrackType::VEC3, seqFlags);
                // Float quaternions, unlike a bone's: the client reads these
                // keys 16 bytes apart. Read as compressed they were garbage.
                parseAnimTrack(m2Data, dt.rotation, tt.rotation, TrackType::QUAT_FLOAT, seqFlags);
                parseAnimTrack(m2Data, dt.scaling, tt.scale, TrackType::VEC3, seqFlags);
            } else {
                M2TextureTransformDiskVanilla dt = readValue<M2TextureTransformDiskVanilla>(m2Data, ofs);
                parseAnimTrackVanilla(m2Data, dt.translation, tt.translation, TrackType::VEC3);
                parseAnimTrackVanilla(m2Data, dt.rotation, tt.rotation, TrackType::QUAT_COMPRESSED, /*compressedQuat=*/isTBC);
                parseAnimTrackVanilla(m2Data, dt.scaling, tt.scale, TrackType::VEC3);
            }
            model.textureTransforms.push_back(std::move(tt));
        }
        core::Logger::getInstance().debug("  Texture transforms: ", model.textureTransforms.size());
    }

    // Read transparency lookup (indexed by batch.transparencyIndex).
    if (header.nTransLookup > 0 && header.ofsTransLookup > 0) {
        model.textureWeightLookup = readArray<uint16_t>(m2Data, header.ofsTransLookup, header.nTransLookup);
    }

    // Read texture-animation lookup (indexed by batch.textureAnimIndex).
    if (header.nUVAnimLookup > 0 && header.ofsUVAnimLookup > 0) {
        model.textureTransformLookup = readArray<uint16_t>(m2Data, header.ofsUVAnimLookup, header.nUVAnimLookup);
    }

    // Parse transparency tracks (M2Track<fixed16>) - controls per-batch opacity.
    // fixed16 = uint16_t / 32767.0f, range 0 (transparent) to 1 (opaque).
    // Keep the full track for runtime evaluation; using only its first key makes
    // pulsing weapon glints such as Sparkle_A stay at full intensity continuously.
    if (header.nTransparency > 0 && header.ofsTransparency > 0 &&
        header.nTransparency < 4096) {
        std::vector<uint32_t> seqFlags;
        seqFlags.reserve(model.sequences.size());
        for (const auto& seq : model.sequences) seqFlags.push_back(seq.flags);

        model.textureWeights.reserve(header.nTransparency);
        model.textureWeightTracks.resize(header.nTransparency);
        const bool wotlk = header.version >= 264;
        const uint32_t trackSize = wotlk ? sizeof(M2TrackDisk) : sizeof(M2TrackDiskVanilla);
        for (uint32_t ti = 0; ti < header.nTransparency; ti++) {
            uint32_t trackOfs = header.ofsTransparency + ti * trackSize;
            if (trackOfs + trackSize > m2Data.size()) {
                model.textureWeights.push_back(1.0f);
                continue;
            }
            M2AnimationTrack& track = model.textureWeightTracks[ti];
            if (wotlk) {
                M2TrackDisk td = readValue<M2TrackDisk>(m2Data, trackOfs);
                parseAnimTrack(m2Data, td, track, TrackType::FIXED16, seqFlags);
            } else {
                M2TrackDiskVanilla td = readValue<M2TrackDiskVanilla>(m2Data, trackOfs);
                parseAnimTrackVanilla(m2Data, td, track, TrackType::FIXED16);
            }
            float opacity = 1.0f;
            for (const auto& seq : track.sequences) {
                if (!seq.floatValues.empty()) {
                    opacity = seq.floatValues[0];
                    break;
                }
            }
            model.textureWeights.push_back(opacity);
        }
    }

    // Read attachment points (vanilla uses 48-byte struct, WotLK uses 40-byte)
    if (header.nAttachments > 0 && header.ofsAttachments > 0) {
        header.nAttachments = capCount(header.nAttachments, kMaxM2Attachments, "nAttachments");
        model.attachments.reserve(header.nAttachments);
        if (header.version < 264) {
            auto diskAttachments = readArray<M2AttachmentDiskVanilla>(m2Data, header.ofsAttachments, header.nAttachments);
            for (const auto& da : diskAttachments) {
                M2Attachment att;
                att.id = da.id;
                att.bone = da.bone;
                att.position = glm::vec3(da.position[0], da.position[1], da.position[2]);
                model.attachments.push_back(att);
            }
        } else {
            auto diskAttachments = readArray<M2AttachmentDisk>(m2Data, header.ofsAttachments, header.nAttachments);
            for (const auto& da : diskAttachments) {
                M2Attachment att;
                att.id = da.id;
                att.bone = da.bone;
                att.position = glm::vec3(da.position[0], da.position[1], da.position[2]);
                model.attachments.push_back(att);
            }
        }
        core::Logger::getInstance().debug("  Attachments: ", model.attachments.size());
    }

    // Read attachment lookup
    if (header.nAttachmentLookup > 0 && header.ofsAttachmentLookup > 0) {
        model.attachmentLookup = readArray<uint16_t>(m2Data, header.ofsAttachmentLookup, header.nAttachmentLookup);
    }

    // Cameras - the static base position/target frame a scene model; the
    // animated tracks (WotLK) are what a cinematic camera flies by.
    if (header.nCameras > 0 && header.ofsCameras > 0) {
        const uint32_t cameraCount = capCount(header.nCameras, kMaxM2Cameras, "nCameras");
        model.cameras.reserve(cameraCount);
        auto pushCamera = [&model](uint32_t type, float fov, float farClip, float nearClip,
                                   const float* posBase, const float* tgtBase) {
            // type 0 is the portrait camera and 1 the character-sheet one;
            // 0xFFFFFFFF is neither. It used to be discarded, which left no way
            // to tell the two apart and no way to frame a portrait by the one
            // the artist placed.
            M2Camera cam;
            cam.type = static_cast<int32_t>(type);
            cam.fov = fov;
            cam.farClip = farClip;
            cam.nearClip = nearClip;
            cam.positionBase = glm::vec3(posBase[0], posBase[1], posBase[2]);
            cam.targetBase = glm::vec3(tgtBase[0], tgtBase[1], tgtBase[2]);
            model.cameras.push_back(cam);
        };
        if (header.version < 264) {
            auto disk = readArray<M2CameraDiskVanilla>(m2Data, header.ofsCameras, cameraCount);
            for (const auto& dc : disk)
                pushCamera(dc.type, dc.fov, dc.farClip, dc.nearClip, dc.positionBase, dc.targetBase);
        } else {
            auto disk = readArray<M2CameraDisk>(m2Data, header.ofsCameras, cameraCount);
            std::vector<uint32_t> seqFlags;
            seqFlags.reserve(model.sequences.size());
            for (const auto& seq : model.sequences) seqFlags.push_back(seq.flags);
            for (const auto& dc : disk) {
                pushCamera(dc.type, dc.fov, dc.farClip, dc.nearClip, dc.positionBase, dc.targetBase);
                M2Camera& cam = model.cameras.back();
                readSplineTrack(m2Data, dc.positionTrack, 3, seqFlags, cam.positionTrack);
                readSplineTrack(m2Data, dc.targetTrack, 3, seqFlags, cam.targetTrack);
                readSplineTrack(m2Data, dc.rollTrack, 1, seqFlags, cam.rollTrack);
            }
        }
        core::Logger::getInstance().debug("  Cameras: ", model.cameras.size());
    }

    // Parse particle emitters - struct size differs between versions:
    //   WotLK (version >= 264): M2ParticleOld = 0x1DC (476) bytes, M2TrackDisk (20 bytes), FBlocks
    //   Vanilla (version < 264): 0x1F8 (504) bytes, M2TrackDiskVanilla (28 bytes), static lifecycle arrays
    if (header.nParticleEmitters > 0 && header.ofsParticleEmitters > 0 &&
        header.nParticleEmitters < 256) {

        const bool isVanilla = (header.version < 264);
        const uint32_t emitterSize = isVanilla ? sizeof(M2ParticleEmitterDiskVanilla)
                                               : sizeof(M2ParticleEmitterDisk);

        // Once every emitter lies inside the file, the reads below need no
        // bounds checks of their own.
        if (static_cast<size_t>(header.ofsParticleEmitters) +
                static_cast<size_t>(header.nParticleEmitters) * emitterSize <= m2Data.size()) {

        // Build sequence flags for parseAnimTrack (WotLK only)
        std::vector<uint32_t> emSeqFlags;
        if (!isVanilla) {
            emSeqFlags.reserve(model.sequences.size());
            for (const auto& seq : model.sequences) {
                emSeqFlags.push_back(seq.flags);
            }
        }

        // Header fields (0x00-0x33) are the same for both versions
        const auto readEmitterHeader = [](const M2ParticleEmitterHeaderDisk& h, M2ParticleEmitter& em) {
            em.particleId = h.particleId;
            em.flags      = h.flags;
            em.position   = glm::vec3(h.position[0], h.position[1], h.position[2]);
            em.bone       = h.bone;
            em.texture    = h.texture;
            em.blendingType = h.blendingType;
            em.emitterType  = h.emitterType;
            em.particleColorIndex = h.particleColorIndex;
            em.textureTileRotation = h.textureTileRotation;
            em.textureRows = h.textureRows;
            em.textureCols = h.textureCols;
            if (em.textureRows == 0) em.textureRows = 1;
            if (em.textureCols == 0) em.textureCols = 1;
        };

        for (uint32_t ei = 0; ei < header.nParticleEmitters; ei++) {
            uint32_t base = header.ofsParticleEmitters + ei * emitterSize;

            M2ParticleEmitter em;

            if (isVanilla) {
                const auto disk = readValue<M2ParticleEmitterDiskVanilla>(m2Data, base);
                readEmitterHeader(disk.header, em);

                // Vanilla: 10 contiguous M2TrackDiskVanilla tracks (28 bytes each) at 0x34
                parseAnimTrackVanilla(m2Data, disk.emissionSpeed, em.emissionSpeed, TrackType::FLOAT);
                parseAnimTrackVanilla(m2Data, disk.speedVariation, em.speedVariation, TrackType::FLOAT);
                parseAnimTrackVanilla(m2Data, disk.verticalRange, em.verticalRange, TrackType::FLOAT);
                parseAnimTrackVanilla(m2Data, disk.horizontalRange, em.horizontalRange, TrackType::FLOAT);
                parseAnimTrackVanilla(m2Data, disk.gravity, em.gravity, TrackType::FLOAT);
                parseAnimTrackVanilla(m2Data, disk.lifespan, em.lifespan, TrackType::FLOAT);
                parseAnimTrackVanilla(m2Data, disk.emissionRate, em.emissionRate, TrackType::FLOAT);
                parseAnimTrackVanilla(m2Data, disk.emissionAreaLength, em.emissionAreaLength, TrackType::FLOAT);
                parseAnimTrackVanilla(m2Data, disk.emissionAreaWidth, em.emissionAreaWidth, TrackType::FLOAT);
                parseAnimTrackVanilla(m2Data, disk.deceleration, em.zSource, TrackType::FLOAT);

                // Vanilla: NO FBlocks - color/alpha/scale are static inline
                // values, three each over the particle's life.
                float midpoint = disk.midpoint;
                if (midpoint < 0.0f || midpoint > 1.0f) midpoint = 0.5f;

                // Synthesize color FBlock from static BGRA values
                // Vanilla M2 stores 3x uint32 as BGRA (little-endian: byte0=B, byte1=G, byte2=R, byte3=A)
                {
                    em.particleColor.timestamps = {0.0f, midpoint, 1.0f};
                    em.particleColor.vec3Values.resize(3);
                    em.particleAlpha.timestamps = {0.0f, midpoint, 1.0f};
                    em.particleAlpha.floatValues.resize(3);
                    for (int c = 0; c < 3; c++) {
                        uint32_t bgra = disk.colorValues[c];
                        float b = ((bgra >>  0) & 0xFF) / 255.0f;
                        float g = ((bgra >>  8) & 0xFF) / 255.0f;
                        float r = ((bgra >> 16) & 0xFF) / 255.0f;
                        float a = ((bgra >> 24) & 0xFF) / 255.0f;
                        em.particleColor.vec3Values[c] = glm::vec3(r, g, b);
                        em.particleAlpha.floatValues[c] = a;
                    }
                    // If all alpha zero, use sensible default (fade out)
                    bool allZero = true;
                    for (auto v : em.particleAlpha.floatValues) {
                        if (v > 0.01f) { allZero = false; break; }
                    }
                    if (allZero) {
                        em.particleAlpha.floatValues = {1.0f, 1.0f, 0.0f};
                    }
                }

                // Synthesize scale FBlock from static float values
                {
                    em.particleScale.timestamps = {0.0f, midpoint, 1.0f};
                    em.particleScale.floatValues.resize(3);
                    for (int s = 0; s < 3; s++) {
                        float scale = disk.scaleValues[s];
                        if (scale < 0.001f || scale > 100.0f) scale = 1.0f;
                        em.particleScale.floatValues[s] = scale;
                    }
                }
            } else {
                const auto disk = readValue<M2ParticleEmitterDisk>(m2Data, base);
                readEmitterHeader(disk.header, em);

                // WotLK: M2TrackDisk (20 bytes) at known offsets with vary floats interspersed
                parseAnimTrack(m2Data, disk.emissionSpeed, em.emissionSpeed, TrackType::FLOAT, emSeqFlags);
                parseAnimTrack(m2Data, disk.speedVariation, em.speedVariation, TrackType::FLOAT, emSeqFlags);
                parseAnimTrack(m2Data, disk.verticalRange, em.verticalRange, TrackType::FLOAT, emSeqFlags);
                parseAnimTrack(m2Data, disk.horizontalRange, em.horizontalRange, TrackType::FLOAT, emSeqFlags);
                parseAnimTrack(m2Data, disk.gravity, em.gravity, TrackType::FLOAT, emSeqFlags);
                parseAnimTrack(m2Data, disk.lifespan, em.lifespan, TrackType::FLOAT, emSeqFlags);
                parseAnimTrack(m2Data, disk.emissionRate, em.emissionRate, TrackType::FLOAT, emSeqFlags);
                parseAnimTrack(m2Data, disk.emissionAreaLength, em.emissionAreaLength, TrackType::FLOAT, emSeqFlags);
                parseAnimTrack(m2Data, disk.emissionAreaWidth, em.emissionAreaWidth, TrackType::FLOAT, emSeqFlags);
                parseAnimTrack(m2Data, disk.zSource, em.zSource, TrackType::FLOAT, emSeqFlags);
                parseAnimTrack(m2Data, disk.enabledIn, em.enabledTrack, TrackType::BYTE_BOOL, emSeqFlags);

                em.lifespanVary = disk.lifespanVary;
                em.emissionRateVary = disk.emissionRateVary;
                em.scaleVary = glm::vec2(disk.scaleVary[0], disk.scaleVary[1]);
                em.drag = disk.drag;
                em.baseSpin = disk.baseSpin;
                em.baseSpinVary = disk.baseSpinVary;
                em.spin = disk.spin;
                em.spinVary = disk.spinVary;
                em.windVector = glm::vec3(disk.windVector[0], disk.windVector[1], disk.windVector[2]);
                em.windTime = disk.windTime;
                em.twinkleSpeed = disk.twinkleSpeed;
                em.twinklePercent = disk.twinklePercent;
                em.twinkleScaleMin = disk.twinkleScale[0];
                em.twinkleScaleMax = disk.twinkleScale[1];
                // A spline emitter's points; the client hands them to the curve
                // only for type 3.
                if (em.emitterType == 3) {
                    const uint32_t n = disk.splinePoints.count;
                    const uint32_t ofs = disk.splinePoints.offset;
                    if (n > 0 && n < 4096 &&
                        static_cast<size_t>(ofs) + static_cast<size_t>(n) * 12 <= m2Data.size()) {
                        em.splinePoints.reserve(n);
                        for (uint32_t i = 0; i < n; ++i) {
                            em.splinePoints.emplace_back(readValue<float>(m2Data, ofs + i * 12),
                                                         readValue<float>(m2Data, ofs + i * 12 + 4),
                                                         readValue<float>(m2Data, ofs + i * 12 + 8));
                        }
                    }
                }

                // Parse FBlocks (color, alpha, scale) - FBlocks are 16 bytes each
                parseFBlock(m2Data, disk.color, em.particleColor, FBlockValue::Color);
                parseFBlock(m2Data, disk.alpha, em.particleAlpha, FBlockValue::Alpha);
                parseFBlock(m2Data, disk.scale, em.particleScale, FBlockValue::Scale);
                parseFBlock(m2Data, disk.headCell, em.headCell, FBlockValue::Cell);
                // What a particle is drawn as: a
                // quad about it for file flag 0x20000, a streak behind it for
                // 0x40000 - as long as its velocity times the tail length, no
                // longer than its age under 0x400 - with its own cell track.
                em.drawsHead = (em.flags & 0x20000) != 0;
                em.drawsTail = (em.flags & 0x40000) != 0;
                em.tailLength = disk.tailLength;
                em.tailNoLongerThanAge = (em.flags & 0x400) != 0;
                parseFBlock(m2Data, disk.tailCell, em.tailCell, FBlockValue::Cell);
            }

            model.particleEmitters.push_back(std::move(em));
        }
        core::Logger::getInstance().debug("  Particle emitters: ", model.particleEmitters.size());
        } // end size check
    }

    // Parse ribbon emitters (WotLK only; vanilla format TBD).
    // WotLK M2RibbonEmitter = 0xB0 (176) bytes per entry.
    if (header.nRibbonEmitters > 0 && header.ofsRibbonEmitters > 0 &&
        header.nRibbonEmitters < 64 && header.version >= 264) {

        // As with the particle emitters, this check covers every read of the
        // records themselves.
        if (static_cast<size_t>(header.ofsRibbonEmitters) +
                static_cast<size_t>(header.nRibbonEmitters) * sizeof(M2RibbonEmitterDisk) <= m2Data.size()) {

            // Build sequence flags for parseAnimTrack
            std::vector<uint32_t> ribSeqFlags;
            ribSeqFlags.reserve(model.sequences.size());
            for (const auto& seq : model.sequences) {
                ribSeqFlags.push_back(seq.flags);
            }

            for (uint32_t ri = 0; ri < header.nRibbonEmitters; ri++) {
                const uint32_t base = header.ofsRibbonEmitters +
                                      ri * static_cast<uint32_t>(sizeof(M2RibbonEmitterDisk));
                const auto disk = readValue<M2RibbonEmitterDisk>(m2Data, base);

                M2RibbonEmitter rib;
                rib.ribbonId     = disk.ribbonId;
                rib.bone         = disk.bone;
                rib.position     = glm::vec3(disk.position[0], disk.position[1], disk.position[2]);

                // The texture (0x14) and material (0x1c) index arrays. The
                // client pairs them up to the texture count, reading the
                // material at the same place.
                {
                    const uint32_t nTex = disk.textureIndices.count;
                    const uint32_t ofsTex = disk.textureIndices.offset;
                    const uint32_t nMat = disk.materialIndices.count;
                    const uint32_t ofsMat = disk.materialIndices.offset;
                    const auto fits = [&](uint32_t ofs, uint32_t i) {
                        return static_cast<size_t>(ofs) + (static_cast<size_t>(i) + 1) * sizeof(uint16_t) <=
                               m2Data.size();
                    };
                    for (uint32_t i = 0; i < nTex && i < 64 && fits(ofsTex, i); ++i) {
                        M2RibbonEmitter::Material m;
                        m.textureIndex = readValue<uint16_t>(m2Data, ofsTex + i * 2);
                        // Read whatever material index is there, as the
                        // client does; with none, the default material.
                        const uint16_t matIdx = (i < nMat && fits(ofsMat, i))
                                                    ? readValue<uint16_t>(m2Data, ofsMat + i * 2)
                                                    : UINT16_MAX;
                        if (i == 0) {
                            rib.textureIndex = m.textureIndex;
                            if (matIdx != UINT16_MAX) rib.materialIndex = matIdx;
                        }
                        if (matIdx < model.materials.size()) {
                            m.flags = model.materials[matIdx].flags;
                            m.blendMode = model.materials[matIdx].blendMode;
                        }
                        rib.materials.push_back(m);
                    }
                }

                // colorTrack (vec3 RGB 0..1)
                parseAnimTrack(m2Data, disk.colorTrack, rib.colorTrack, TrackType::VEC3, ribSeqFlags);

                // alphaTrack (fixed16: int16/32767)
                // Same nested-array layout as parseAnimTrack but keys are int16.
                parseAnimTrack(m2Data, disk.alphaTrack, rib.alphaTrack, TrackType::FIXED16, ribSeqFlags);

                // heightAboveTrack, heightBelowTrack (float)
                parseAnimTrack(m2Data, disk.heightAboveTrack, rib.heightAboveTrack, TrackType::FLOAT, ribSeqFlags);
                parseAnimTrack(m2Data, disk.heightBelowTrack, rib.heightBelowTrack, TrackType::FLOAT, ribSeqFlags);

                rib.edgesPerSecond = disk.edgesPerSecond;
                rib.edgeLifetime   = disk.edgeLifetime;
                rib.gravity        = disk.gravity;
                rib.textureRows    = disk.textureRows;
                rib.textureCols    = disk.textureCols;
                if (rib.textureRows == 0) rib.textureRows = 1;
                if (rib.textureCols == 0) rib.textureCols = 1;
                // The rate and lifetime as the file has them: the emitter
                // rounds the rate up and holds the lifetime to a quarter of a
                // second. A rate that is not a number is none.
                if (!std::isfinite(rib.edgesPerSecond) || rib.edgesPerSecond < 0.0f ||
                    rib.edgesPerSecond > 10000.0f) {
                    rib.edgesPerSecond = 0.0f;
                }
                if (!std::isfinite(rib.edgeLifetime) || rib.edgeLifetime > 1000.0f) rib.edgeLifetime = 0.0f;

                // texSlotTrack (uint16)
                parseAnimTrack(m2Data, disk.texSlotTrack, rib.texSlotTrack, TrackType::UINT16, ribSeqFlags);

                // visibilityTrack - keys are uint8 (0/1), NOT float.
                // Must read as uint8 and convert to float, else 0x01 reads as
                // float ~1.4e-45 which fails the visibility > 0.5 check.
                parseAnimTrack(m2Data, disk.visibilityTrack, rib.visibilityTrack, TrackType::BYTE_BOOL, ribSeqFlags);

                // Skip garbage emitters (common M2 artifact: alternating emitters
                // have bone=UINT_MAX or other invalid state)
                if (rib.bone == 0xFFFFFFFF) {
                    continue;
                }

                model.ribbonEmitters.push_back(std::move(rib));
            }
            core::Logger::getInstance().debug("  Ribbon emitters: ", model.ribbonEmitters.size());
        }
    }

    // Lights (WotLK layout only, as the ribbons above).
    if (header.version >= 264 && header.nLights > 0) {
        std::vector<uint32_t> lightSeqFlags;
        lightSeqFlags.reserve(model.sequences.size());
        for (const auto& seq : model.sequences) lightSeqFlags.push_back(seq.flags);
        model.lights = parseM2Lights(m2Data, header.nLights, header.ofsLights, lightSeqFlags);
    }

    // Read collision mesh (bounding triangles/vertices/normals)
    if (header.nBoundingVertices > 0 && header.ofsBoundingVertices > 0) {
        struct Vec3Disk { float x, y, z; };
        auto diskVerts = readArray<Vec3Disk>(m2Data, header.ofsBoundingVertices, header.nBoundingVertices);
        model.collisionVertices.reserve(diskVerts.size());
        for (const auto& v : diskVerts) {
            model.collisionVertices.emplace_back(v.x, v.y, v.z);
        }
    }
    if (header.nBoundingTriangles > 0 && header.ofsBoundingTriangles > 0) {
        model.collisionIndices = readArray<uint16_t>(m2Data, header.ofsBoundingTriangles, header.nBoundingTriangles);
    }
    if (header.nBoundingNormals > 0 && header.ofsBoundingNormals > 0) {
        // Three floats each: the client steps 12 bytes per normal. Read as
        // four, every normal after the first was the next one's components
        // shifted by one.
        struct Vec3Disk { float x, y, z; };
        auto diskNormals = readArray<Vec3Disk>(m2Data, header.ofsBoundingNormals, header.nBoundingNormals);
        model.collisionNormals.reserve(diskNormals.size());
        for (const auto& n : diskNormals) {
            model.collisionNormals.emplace_back(n.x, n.y, n.z);
        }
    }
    if (!model.collisionVertices.empty()) {
        core::Logger::getInstance().debug("  Collision mesh: ", model.collisionVertices.size(),
            " verts, ", model.collisionIndices.size() / 3, " tris, ",
            model.collisionNormals.size(), " normals");
    }

    // Load embedded skin for vanilla M2 (version < 264)
    // Vanilla M2 files contain skin profiles directly, no external .skin files.
    if (header.version < 264 && header.nViews > 0 && ofsViews > 0 &&
        ofsViews + sizeof(M2SkinProfileEmbedded) <= m2Data.size()) {

        const M2SkinProfileEmbedded skinProfile = readValue<M2SkinProfileEmbedded>(m2Data, ofsViews);

        // Read vertex lookup table (maps skin-local indices to global vertex indices)
        std::vector<uint16_t> vertexLookup;
        if (skinProfile.nIndices > 0 && skinProfile.ofsIndices > 0) {
            vertexLookup = readArray<uint16_t>(m2Data, skinProfile.ofsIndices, skinProfile.nIndices);
        }

        // Read triangle indices (indices into the vertex lookup table)
        std::vector<uint16_t> triangles;
        if (skinProfile.nTriangles > 0 && skinProfile.ofsTriangles > 0) {
            triangles = readArray<uint16_t>(m2Data, skinProfile.ofsTriangles, skinProfile.nTriangles);
        }

        // Resolve two-level indirection: triangle index -> lookup table -> global vertex
        model.indices.clear();
        model.indices.reserve(triangles.size());
        for (uint16_t triIdx : triangles) {
            if (triIdx < vertexLookup.size()) {
                uint16_t globalIdx = vertexLookup[triIdx];
                if (globalIdx < model.vertices.size()) {
                    model.indices.push_back(globalIdx);
                } else {
                    model.indices.push_back(0);
                }
            } else {
                model.indices.push_back(0);
            }
        }

        // Read submeshes. Stride differs by version: vanilla (v256) = 32 bytes
        // (no sortCenter/sortRadius), TBC (v260-263) = 48 bytes (full M2SkinSubmesh,
        // same as WotLK's external .skin). Wrong stride scrambles the submesh→batch
        // vertex/index ranges.
        std::vector<M2SkinSubmesh> submeshes;
        if (skinProfile.nSubmeshes > 0 && skinProfile.ofsSubmeshes > 0) {
            if (isTBC) {
                submeshes = readArray<M2SkinSubmesh>(m2Data,
                    skinProfile.ofsSubmeshes, skinProfile.nSubmeshes);
            } else {
                auto vanillaSubmeshes = readArray<M2SkinSubmeshVanilla>(m2Data,
                    skinProfile.ofsSubmeshes, skinProfile.nSubmeshes);
                submeshes.reserve(vanillaSubmeshes.size());
                for (const auto& vs : vanillaSubmeshes) {
                    M2SkinSubmesh sm;
                    sm.id = vs.id;
                    sm.level = vs.level;
                    sm.vertexStart = vs.vertexStart;
                    sm.vertexCount = vs.vertexCount;
                    sm.indexStart = vs.indexStart;
                    sm.indexCount = vs.indexCount;
                    sm.boneCount = vs.boneCount;
                    sm.boneStart = vs.boneStart;
                    sm.boneInfluences = vs.boneInfluences;
                    sm.centerBoneIndex = vs.centerBoneIndex;
                    std::memcpy(sm.centerPosition, vs.centerPosition, sizeof(sm.centerPosition));
                    std::memset(sm.sortCenterPosition, 0, sizeof(sm.sortCenterPosition));
                    sm.sortRadius = 0;
                    submeshes.push_back(sm);
                }
            }
        }

        // Read batches
        if (skinProfile.nBatches > 0 && skinProfile.ofsBatches > 0) {
            auto diskBatches = readArray<M2BatchDisk>(m2Data,
                skinProfile.ofsBatches, skinProfile.nBatches);
            model.batches.clear();
            model.batches.reserve(diskBatches.size());

            for (const auto& db : diskBatches) {
                M2Batch batch;
                batch.flags = db.flags;
                batch.priorityPlane = db.priorityPlane;
                batch.shader = db.shader;
                batch.skinSectionIndex = db.skinSectionIndex;
                batch.colorIndex = db.colorIndex;
                batch.materialIndex = db.materialIndex;
                batch.materialLayer = db.materialLayer;
                batch.textureCount = db.textureCount;
                batch.textureIndex = db.textureComboIndex;
                batch.textureUnit = db.textureCoordIndex;
                batch.transparencyIndex = db.textureWeightIndex;
                batch.textureAnimIndex = db.textureTransformIndex;

                if (db.skinSectionIndex < submeshes.size()) {
                    const auto& sm = submeshes[db.skinSectionIndex];
                    batch.indexStart = skinSectionStart(sm.indexStart, sm.level, sm.indexCount,
                                                        model.indices.size());
                    batch.indexCount = sm.indexCount;
                    batch.vertexStart = skinSectionStart(sm.vertexStart, sm.level, sm.vertexCount,
                                                         model.vertices.size());
                    batch.vertexCount = sm.vertexCount;
                    batch.submeshId = sm.id;
                    batch.submeshLevel = sm.level;
                } else {
                    batch.indexStart = 0;
                    batch.indexCount = model.indices.size();
                    batch.vertexStart = 0;
                    batch.vertexCount = model.vertices.size();
                }

                model.batches.push_back(batch);
            }
        }

        core::Logger::getInstance().debug("Vanilla M2: embedded skin loaded - ",
            model.indices.size(), " indices, ", model.batches.size(), " batches");
    }

    static int m2LoadLogBudget = 200;
    if (m2LoadLogBudget-- > 0) {
        core::Logger::getInstance().debug("M2 model loaded: ", model.name);
    }
    return model;
}

bool M2Loader::loadSkin(const std::vector<uint8_t>& skinData, M2Model& model) {
    if (skinData.size() < sizeof(M2SkinHeader)) {
        core::Logger::getInstance().error("Skin data too small");
        return false;
    }

    // Read skin header
    M2SkinHeader header;
    std::memcpy(&header, skinData.data(), sizeof(M2SkinHeader));

    // Verify magic
    if (std::strncmp(header.magic, "SKIN", 4) != 0) {
        core::Logger::getInstance().error("Invalid skin magic: expected SKIN");
        return false;
    }

    core::Logger::getInstance().debug("Loading M2 skin file");

    // Read vertex lookup table (maps skin-local indices to global vertex indices)
    std::vector<uint16_t> vertexLookup;
    if (header.nIndices > 0 && header.ofsIndices > 0) {
        vertexLookup = readArray<uint16_t>(skinData, header.ofsIndices, header.nIndices);
    }

    // Read triangle indices (indices into the vertex lookup table)
    std::vector<uint16_t> triangles;
    if (header.nTriangles > 0 && header.ofsTriangles > 0) {
        triangles = readArray<uint16_t>(skinData, header.ofsTriangles, header.nTriangles);
    }

    // Resolve two-level indirection: triangle index -> lookup table -> global vertex
    model.indices.clear();
    model.indices.reserve(triangles.size());
    uint32_t outOfBounds = 0;
    for (uint16_t triIdx : triangles) {
        if (triIdx < vertexLookup.size()) {
            uint16_t globalIdx = vertexLookup[triIdx];
            if (globalIdx < model.vertices.size()) {
                model.indices.push_back(globalIdx);
            } else {
                model.indices.push_back(0);
                outOfBounds++;
            }
        } else {
            model.indices.push_back(0);
            outOfBounds++;
        }
    }
    core::Logger::getInstance().debug("  Resolved ", model.indices.size(), " final indices");
    if (outOfBounds > 0) {
        core::Logger::getInstance().warning("  ", outOfBounds, " out-of-bounds indices clamped to 0");
    }


    // Read submeshes (proper vertex/index ranges)
    std::vector<M2SkinSubmesh> submeshes;
    if (header.nSubmeshes > 0 && header.ofsSubmeshes > 0) {
        submeshes = readArray<M2SkinSubmesh>(skinData, header.ofsSubmeshes, header.nSubmeshes);
        core::Logger::getInstance().debug("  Submeshes: ", submeshes.size());
        (void)submeshes;
    }

    // Read batches with proper submesh references
    if (header.nBatches > 0 && header.ofsBatches > 0) {
        auto diskBatches = readArray<M2BatchDisk>(skinData, header.ofsBatches, header.nBatches);
        model.batches.clear();
        model.batches.reserve(diskBatches.size());

        for (const auto& db : diskBatches) {
            M2Batch batch;

            batch.flags = db.flags;
            batch.priorityPlane = db.priorityPlane;
            batch.shader = db.shader;
            batch.skinSectionIndex = db.skinSectionIndex;
            batch.colorIndex = db.colorIndex;
            batch.materialIndex = db.materialIndex;
            batch.materialLayer = db.materialLayer;
            batch.textureCount = db.textureCount;
            batch.textureIndex = db.textureComboIndex;
            batch.textureUnit = db.textureCoordIndex;
            batch.transparencyIndex = db.textureWeightIndex;
            batch.textureAnimIndex = db.textureTransformIndex;

            // Look up proper vertex/index ranges from submesh
            if (db.skinSectionIndex < submeshes.size()) {
                const auto& sm = submeshes[db.skinSectionIndex];
                batch.indexStart = skinSectionStart(sm.indexStart, sm.level, sm.indexCount,
                                                    model.indices.size());
                batch.indexCount = sm.indexCount;
                batch.vertexStart = skinSectionStart(sm.vertexStart, sm.level, sm.vertexCount,
                                                     model.vertices.size());
                batch.vertexCount = sm.vertexCount;
                batch.submeshId = sm.id;
                batch.submeshLevel = sm.level;
            } else {
                // Fallback: render entire model as one batch
                batch.indexStart = 0;
                batch.indexCount = model.indices.size();
                batch.vertexStart = 0;
                batch.vertexCount = model.vertices.size();
            }

            model.batches.push_back(batch);
        }

    // A batch that reaches past the model's own indices is emptied here, after
    // the last of them is built, where every renderer that draws this model
    // shares the check.
    //
    // Placed after the loop rather than before it, which is where this first
    // went: the guard ran between the two batch-building paths and so checked
    // batches that did not exist yet, leaving the skin path - the one character
    // models take - unguarded.
    //
    // A submesh
    // read from the wrong offset gives a start that no buffer could satisfy,
    // and vkCmdDrawIndexed does not check. One such batch - start 6,290,784 in
    // a 768-index model - was read 25 MB past the end forty-six times and took
    // the GPU with it. Emptied rather than dropped so nothing downstream has to
    // cope with a batch list that changed length.
    {
        const uint32_t total = static_cast<uint32_t>(model.indices.size());
        uint32_t emptied = 0;
        for (auto& batch : model.batches) {
            const uint64_t end = static_cast<uint64_t>(batch.indexStart) + batch.indexCount;
            if (end <= total) continue;
            batch.indexStart = 0;
            batch.indexCount = 0;
            ++emptied;
        }
        if (emptied > 0) {
            core::Logger::getInstance().warning(
                "  ", emptied, " batch(es) index past the model's ", total,
                " indices - emptied; this model's submeshes are being read from "
                "the wrong offset");
        }
    }


        core::Logger::getInstance().debug("  Batches: ", model.batches.size());
    }

    rendering::m2FoldLayers(model);
    return true;
}

void M2Loader::loadAnimFile(const std::vector<uint8_t>& m2Data,
                            const std::vector<uint8_t>& animData,
                            uint32_t sequenceIndex,
                            M2Model& model) {
    if (m2Data.size() < sizeof(M2Header) || animData.empty()) return;

    M2Header header;
    std::memcpy(&header, m2Data.data(), sizeof(M2Header));

    if (sequenceIndex >= model.sequences.size()) return;

    // The cameras' tracks for this sequence, where the M2 left them empty.
    if (header.version >= 264 && header.nCameras > 0 && header.ofsCameras > 0) {
        for (uint32_t c = 0; c < header.nCameras && c < model.cameras.size(); ++c) {
            const size_t at = static_cast<size_t>(header.ofsCameras) + c * sizeof(M2CameraDisk);
            if (at + sizeof(M2CameraDisk) > m2Data.size()) break;
            const M2CameraDisk dc = readValue<M2CameraDisk>(m2Data, static_cast<uint32_t>(at));
            M2Camera& cam = model.cameras[c];
            const std::pair<const M2TrackDisk*, M2SplineTrack*> tracks[] = {
                {&dc.positionTrack, &cam.positionTrack},
                {&dc.targetTrack, &cam.targetTrack},
                {&dc.rollTrack, &cam.rollTrack},
            };
            for (const auto& [disk, track] : tracks) {
                if (sequenceIndex >= track->sequences.size()) continue;
                auto& keys = track->sequences[sequenceIndex];
                if (keys.timestamps.empty()) {
                    readSplineSequence(m2Data, animData, *disk, sequenceIndex, track->components, keys);
                }
            }
        }
    }

    if (header.nBones == 0 || header.ofsBones == 0) return;

    int patchedTracks = 0;

    for (uint32_t boneIdx = 0; boneIdx < header.nBones && boneIdx < model.bones.size(); boneIdx++) {
        uint32_t boneOffset = header.ofsBones + boneIdx * sizeof(M2BoneDisk);
        if (boneOffset + sizeof(M2BoneDisk) > m2Data.size()) continue;

        M2BoneDisk db = readValue<M2BoneDisk>(m2Data, boneOffset);
        auto& bone = model.bones[boneIdx];

        // Helper to patch one track for this sequence index
        auto patchTrack = [&](const M2TrackDisk& disk, M2AnimationTrack& track, TrackType type) {
            if (disk.nTimestamps == 0 || disk.nKeys == 0) return;
            if (sequenceIndex >= disk.nTimestamps) return;

            // Ensure track.sequences is large enough
            if (track.sequences.size() <= sequenceIndex) {
                track.sequences.resize(sequenceIndex + 1);
            }

            auto& seqKeys = track.sequences[sequenceIndex];

            // Already has data (loaded from main M2 file)
            if (!seqKeys.timestamps.empty()) return;

            // Read sub-array header for this sequence from the M2 file
            uint32_t tsHeaderOfs = disk.ofsTimestamps + sequenceIndex * kM2ArrayDiskSize;
            uint32_t keyHeaderOfs = disk.ofsKeys + sequenceIndex * kM2ArrayDiskSize;
            if (tsHeaderOfs + kM2ArrayDiskSize > m2Data.size() ||
                keyHeaderOfs + kM2ArrayDiskSize > m2Data.size()) return;

            const M2ArrayDisk tsArray = readValue<M2ArrayDisk>(m2Data, tsHeaderOfs);
            const M2ArrayDisk keyArray = readValue<M2ArrayDisk>(m2Data, keyHeaderOfs);
            uint32_t tsCount = tsArray.count;
            uint32_t tsOffset = tsArray.offset;
            uint32_t keyCount = keyArray.count;
            uint32_t keyOffset = keyArray.offset;

            if (tsCount == 0 || keyCount == 0) return;

            // These offsets point into the .anim file data
            if (tsOffset + tsCount * sizeof(uint32_t) > animData.size()) return;

            size_t keyElementSize = (type == TrackType::VEC3) ? sizeof(float) * 3 : sizeof(int16_t) * 4;
            if (keyOffset + keyCount * keyElementSize > animData.size()) return;

            // Read timestamps from .anim data
            auto timestamps = readArray<uint32_t>(animData, tsOffset, tsCount);
            seqKeys.timestamps = std::move(timestamps);

            // Read key values from .anim data
            if (type == TrackType::VEC3) {
                struct Vec3Disk { float x, y, z; };
                auto values = readArray<Vec3Disk>(animData, keyOffset, keyCount);
                seqKeys.vec3Values.reserve(values.size());
                for (const auto& v : values) {
                    seqKeys.vec3Values.emplace_back(v.x, v.y, v.z);
                }
            } else {
                auto compressed = readArray<CompressedQuat>(animData, keyOffset, keyCount);
                seqKeys.quatValues.reserve(compressed.size());
                for (const auto& cq : compressed) {
                    // Kept as the file has it (PackedQuat), decoded and normalised as
                    // this did when read.
                    seqKeys.quatValues.push_back(PackedQuat::fromDisk(cq.x, cq.y, cq.z, cq.w));
                }
            }
            patchedTracks++;
        };

        patchTrack(db.translation, bone.translation, TrackType::VEC3);
        patchTrack(db.rotation, bone.rotation, TrackType::QUAT_COMPRESSED);
        patchTrack(db.scale, bone.scale, TrackType::VEC3);
        // A track this file had nothing for keeps no record for it.
        bone.translation.sequences.dropEmpty();
        bone.rotation.sequences.dropEmpty();
        bone.scale.sequences.dropEmpty();
    }

    core::Logger::getInstance().debug("Loaded .anim for sequence ", sequenceIndex,
        " (id=", model.sequences[sequenceIndex].id, "): patched ", patchedTracks, " bone tracks");
}


std::vector<M2Light> parseM2Lights(const std::vector<uint8_t>& data, uint32_t count, uint32_t offset,
                                   const std::vector<uint32_t>& sequenceFlags) {
    std::vector<M2Light> lights;
    // No model has more than a handful; a count past this is a damaged file.
    constexpr uint32_t kMaxLights = 256;
    if (count == 0 || offset == 0) return lights;
    count = std::min(count, kMaxLights);
    lights.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t base = static_cast<size_t>(offset) + static_cast<size_t>(i) * sizeof(M2LightDisk);
        if (base + sizeof(M2LightDisk) > data.size()) break;
        const auto disk = readValue<M2LightDisk>(data, static_cast<uint32_t>(base));
        M2Light light;
        light.type = disk.type;
        light.bone = disk.bone;
        light.position = glm::vec3(disk.position[0], disk.position[1], disk.position[2]);
        if (!std::isfinite(light.position.x) || !std::isfinite(light.position.y) ||
            !std::isfinite(light.position.z)) {
            light.position = glm::vec3(0.0f);
        }
        parseAnimTrack(data, disk.ambientColor, light.ambientColor, TrackType::VEC3, sequenceFlags);
        parseAnimTrack(data, disk.ambientIntensity, light.ambientIntensity, TrackType::FLOAT, sequenceFlags);
        parseAnimTrack(data, disk.diffuseColor, light.diffuseColor, TrackType::VEC3, sequenceFlags);
        parseAnimTrack(data, disk.diffuseIntensity, light.diffuseIntensity, TrackType::FLOAT, sequenceFlags);
        parseAnimTrack(data, disk.attenuationStart, light.attenuationStart, TrackType::FLOAT, sequenceFlags);
        parseAnimTrack(data, disk.attenuationEnd, light.attenuationEnd, TrackType::FLOAT, sequenceFlags);
        // One byte a key, as a ribbon's visibility: read as a float a 1 would
        // be a denormal that every test takes for zero.
        parseAnimTrack(data, disk.visibility, light.visibility, TrackType::BYTE_BOOL, sequenceFlags);
        lights.push_back(std::move(light));
    }
    return lights;
}

std::string skinPathForM2(const std::string& m2Path) {
    const size_t dot = m2Path.rfind('.');
    const size_t slash = m2Path.find_last_of("\\/");
    // Only an extension in the last component counts; a dot in a folder name is
    // part of the folder.
    const bool hasExt = dot != std::string::npos &&
                        (slash == std::string::npos || dot > slash);
    return (hasExt ? m2Path.substr(0, dot) : m2Path) + "00.skin";
}


std::vector<uint32_t> externalSequenceIndices(const M2Model& model,
                                              std::initializer_list<uint32_t> wantedAnimIds) {
    std::vector<uint32_t> out;
    for (uint32_t si = 0; si < model.sequences.size(); si++) {
        const M2Sequence& seq = model.sequences[si];
        if (seq.flags & 0x20) continue;
        if (wantedAnimIds.size() > 0 &&
            std::find(wantedAnimIds.begin(), wantedAnimIds.end(), seq.id) == wantedAnimIds.end()) {
            continue;
        }
        out.push_back(si);
    }
    return out;
}

std::string modelPathToM2(const std::string& modelPath) {
    if (modelPath.size() < 4) return modelPath;
    std::string ext = modelPath.substr(modelPath.size() - 4);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext == ".mdx" || ext == ".mdl") {
        return modelPath.substr(0, modelPath.size() - 4) + ".m2";
    }
    return modelPath;
}

} // namespace pipeline
} // namespace wowee
