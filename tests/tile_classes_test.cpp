// Tests for shared tiles by description class (gpu/tile_classes): classes, holders and owners.

#include <string.h>

#include "gpu/shared_tiles.h"
#include "gpu/tile_classes.h"
#include "hle/d3d12/target_tiles.h"
#include "test.h"

static D3D12_RESOURCE_DESC1 target_desc(DXGI_FORMAT format, u64 width, u32 height) {
    D3D12_RESOURCE_DESC1 d;
    memset(&d, 0, sizeof(d));
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = width;
    d.Height = height;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    return d;
}

// Equal descriptions are one class; any difference in what lays out or compresses texels is another.
// Flags that don't matter don't split classes.
static void test_classes() {
    D3D12_RESOURCE_DESC1 a = target_desc(DXGI_FORMAT_R8G8B8A8_UNORM, 2560, 1440);
    D3D12_RESOURCE_DESC1 b = a;
    u64 ca = target_texture_class(a, 1, 0x10000);
    CHECK(ca != 0);
    CHECK(target_texture_class(b, 1, 0x10000) == ca);
    b.Alignment = 65536; // not part of the class
    b.Flags = (D3D12_RESOURCE_FLAGS)(b.Flags | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
    CHECK(target_texture_class(b, 1, 0x10000) == ca);

    b = a;
    b.Format = DXGI_FORMAT_R32_UINT; // same bytes per texel, other format
    CHECK(target_texture_class(b, 1, 0x10000) != ca);
    b = a;
    b.Width = 1280;
    CHECK(target_texture_class(b, 1, 0x10000) != ca);
    b = a;
    b.Height = 720;
    CHECK(target_texture_class(b, 1, 0x10000) != ca);
    b = a;
    b.DepthOrArraySize = 2;
    CHECK(target_texture_class(b, 1, 0x10000) != ca);
    b = a;
    b.SampleDesc.Count = 4;
    CHECK(target_texture_class(b, 1, 0x10000) != ca);
    b = a;
    b.Flags = (D3D12_RESOURCE_FLAGS)(b.Flags | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    CHECK(target_texture_class(b, 1, 0x10000) != ca);
    CHECK(target_texture_class(a, 2, 0x10000) != ca); // mips
    CHECK(target_texture_class(a, 1, 0x20000) != ca); // the same description from another place
}

// (key, class) entries: a key's entries of different classes are apart, and the map grows and stays
// right through erases.
static void test_map() {
    TileClassMap m = {};
    const u64 key = SHARED_TILE_FRAME | 5, x = 0x100;
    CHECK(!tile_class_find(&m, key, 0));
    *tile_class_get(&m, key, 0) = 7;
    *tile_class_get(&m, key, x) = 9;
    CHECK(*tile_class_find(&m, key, 0) == 7 && *tile_class_find(&m, key, x) == 9);
    CHECK(!tile_class_get(&m, SHARED_TILE_PRIVATE, 0)); // not a key
    tile_class_erase(&m, key, x);
    CHECK(!tile_class_find(&m, key, x) && *tile_class_find(&m, key, 0) == 7);
    tile_class_erase(&m, key, 0);
    CHECK(m.live == 0);
    for (u32 i = 2; i < 5000; i++)
        *tile_class_get(&m, i, i % 3 ? 0 : x) = i;
    for (u32 i = 2; i < 5000; i += 2)
        tile_class_erase(&m, i, i % 3 ? 0 : x);
    for (u32 i = 2; i < 5000; i++) {
        const u64* v = tile_class_find(&m, i, i % 3 ? 0 : x);
        CHECK(i % 2 ? v && *v == i : !v);
    }
    tile_class_map_free(&m);
}

static void test_target_view_touches() {
    // SRV views record the target id so `target_tiles_touch_srv_id` checks whether same-class tiles
    // already exist (deferring on Tier 2+ when none do).
    CHECK(target_tiles_view_touches(VIEW_KEY_SRV, true, false, false));
    CHECK(target_tiles_view_touches(VIEW_KEY_SRV, true, true, false));
    // UAV writes activate immediately, except depth textures that lose UAV access (they write twins).
    CHECK(target_tiles_view_touches(VIEW_KEY_UAV, true, false, false));
    CHECK(!target_tiles_view_touches(VIEW_KEY_UAV, true, true, false));
    // Created undefined: the barrier it needs before any use touches it.
    CHECK(!target_tiles_view_touches(VIEW_KEY_UAV, true, false, true));
    // No target texture behind the view, or another kind: nothing to touch.
    CHECK(!target_tiles_view_touches(VIEW_KEY_SRV, false, false, false));
    CHECK(!target_tiles_view_touches(VIEW_KEY_UAV, false, false, false));
    CHECK(!target_tiles_view_touches(VIEW_KEY_SAMPLER, true, false, false));
}

void test_tile_classes() {
    CHECK(target_tiles_whole_range({D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES}, 3, 2, 2));
    CHECK(target_tiles_whole_range({}, 1, 1, 1));
    CHECK(!target_tiles_whole_range({}, 1, 1, 2));
    CHECK(!target_tiles_whole_range({0, 3, 0, 2, 0, 1}, 3, 2, 2));
    CHECK(!target_tiles_whole_range({0, 3, 0, 2, 1, 1}, 3, 2, 2));
    CHECK(!target_tiles_whole_range({0, 2, 0, 2, 0, 2}, 3, 2, 2));
    CHECK(!target_tiles_whole_range({0, 3, 0, 1, 0, 2}, 3, 2, 2));
    CHECK(target_tiles_whole_range({0, 3, 0, 2, 0, 2}, 3, 2, 2));
    test_classes();
    test_map();
    test_target_view_touches();
}
