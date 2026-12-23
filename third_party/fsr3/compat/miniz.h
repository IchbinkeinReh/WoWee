// Stands in for miniz, which the SDK's shader-blob helper includes for its
// compressed blobs. WoWee's blobs are plain SPIR-V and pass through it
// untouched; a compressed one would fail here and then at module creation.
#pragma once
typedef unsigned char mz_uint8;
typedef unsigned long mz_ulong;
enum { MZ_OK = 0, MZ_DATA_ERROR = -3 };
static inline int mz_uncompress(unsigned char*, mz_ulong*, const unsigned char*, mz_ulong) { return MZ_DATA_ERROR; }
