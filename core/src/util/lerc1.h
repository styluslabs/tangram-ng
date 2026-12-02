#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Tangram {

// Decoder for legacy LERC1 ("CntZImage" version 11) single band float rasters, as served by ArcGIS
//  elevation ImageServer tile endpoints (e.g. WorldElevation3D/Terrain3D).  Format derived from Esri's
//  LERC library (Apache-2.0, https://github.com/Esri/lerc, Lerc1Decode/CntZImage.cpp).
// All reads are bounds checked; returns false for truncated or malformed input.  Invalid (masked) pixels
//  are set to 0.  Assumes little-endian host (as does the reference implementation).

bool isLerc1(const uint8_t* data, size_t length);

bool decodeLerc1(const uint8_t* data, size_t length, std::vector<float>& out, int& width, int& height);

}
