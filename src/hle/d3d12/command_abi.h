#pragma once

#include <string.h>
#include "common/types.h"

// gxdk.h emits NUL-separated build records in .xbld. Ignore GRDK (shared libraries can
// bring a different edition) and padding. Several GXDK updates may be linked together.
inline u32 gxdk_edition(const char* data, usize size) {
    constexpr char key[] = "_xbld_edition_sdktype=GXDK,";
    u32 newest = 0;
    while (size) {
        const char* end = (const char*)memchr(data, 0, size);
        if (!end)
            break;
        usize n = end - data;
        if (n == sizeof(key) - 1 + 6 && !memcmp(data, key, sizeof(key) - 1)) {
            u32 edition = 0;
            for (usize i = sizeof(key) - 1; i < n; ++i) {
                if (data[i] < '0' || data[i] > '9') {
                    edition = 0;
                    break;
                }
                edition = edition * 10 + (data[i] - '0');
            }
            if (edition > newest)
                newest = edition;
        }
        data = end + 1;
        size -= n + 1;
    }
    return newest;
}

// The April 2025 PIX context-marker change did not bump D3D12_SDK_VERSION (2.4, and 1.10 on Xbox One).
// A missing build record is not proof of an old ABI: use the current SDK layout.
constexpr bool markerless_commands(u32 version, u32 edition) {
    return (version == 0x20004 || version == 0x1000A) && edition != 0 && edition < 250400;
}
