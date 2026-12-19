#pragma once

#include "common/types.h"

// Decode a cached achievement image (the JPEG or PNG openxbl_http.cpp saved) and write exactly
// width x height RGBA8 pixels at stride. The image is center-cropped to the destination's aspect
// ratio, then scaled to the requested size. False when the file is missing, is not JPEG/PNG, or
// cannot be decoded. Needs windowscodecs and ole32; callable from any thread, in any apartment.
bool achievement_pixels(const wchar_t* path, u8* rgba, u32 width, u32 height, u32 stride);
