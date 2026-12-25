#pragma once

#include "hle/d3d12/d3d12_objects.h"
#include "hle/d3d12/view_records.h"

// Render target, depth and UAV textures share video memory where their title memory is the same.
//
// Such a texture's desktop texture is reserved and its tiles are those of the title memory under it, for
// its class (gpu/shared_tiles.h, gpu/tile_classes.h): its tile i belongs to the page i * 64 KiB into its
// memory. Textures of the same description from the same place (one class) share every tile, and so their
// texels, as on console: a texture made again over its memory finds what it held. Desktop drivers lay out
// each description's texels in their own way, so one's bytes are garbage to another: a class has tiles of
// its own until a title barrier starts its contents anew (from the undefined layout, or discarding them),
// which says it needs nothing the memory holds. From then on it shares tiles with the other such classes
// over its memory. One started over memory another still uses (the title didn't take that one to the
// undefined layout) gets tiles of its own again, for good. (What passes between textures of other
// descriptions goes through views, hle/d3d12/placed_targets.h.) Tiles past the title memory's last whole
// page (desktop layouts can be larger) and tiles of pages without memory are the texture's own.
//
// Tiles follow the title's mappings: a mapping change under a texture remaps its tiles before the GPU
// next runs title work. Mapping runs on the tile queue (gpu_tile_queue), which title submissions wait for
// (gpu_queue_follow_tiles).
//
// Desktop render target and depth textures need their compression metadata initialized (a clear, copy
// or discard) before first use; console titles may draw into new targets without one. A new texture's
// subresources whose tiles hold no contents yet (fresh from the pool) are discarded on that queue right
// after their tiles are mapped, and every fresh tile of a new texture (render target, depth or UAV) gets
// zeros: on console, memory never written reads zero, and titles read new targets before writing them
// all (a discard keeps what the tile's last texture left). Subresources sharing tiles with a texture
// of their class keep them: on console that memory holds what the other texture left there.
//
// UAV twins of depth textures (hle/d3d12/depth_twins.h) share tiles the same way among themselves only, all
// of them: a twin's contents count just while its texture is in an unordered access layout, when the title's
// memory is that texture's.
//
// SLUDGE_TARGET_TILES=0 turns this off (whole desktop textures, as before), for comparisons.

void target_tiles_init();

// Whether a console resource's desktop texture shares tiles this way, by its description and memory
// (whether desktop D3D12 makes reserved textures of its kind is the caller's to check).
bool target_tiles_eligible(const ConsoleResource* r);

// Registers `texture`, a reserved texture just created for `r` from the desktop description `desc` in
// `layout`; its tiles stay unmapped (Tier 2+ reads return zeros) until first GPU use (`target_tiles_touch`)
// or an active same-class sibling shares its memory, then are mapped before the next title submission.
// Takes a reference of its own. False (logged) if its tiles can't be followed: the caller makes a whole
// texture instead. With `twin`, `texture` is the UAV twin of depth texture `r`, whose tiles are mapped before
// the next title submission.
bool target_tiles_add(ConsoleResource* r, ID3D12Resource* texture, const D3D12_RESOURCE_DESC1& desc,
                      D3D12_BARRIER_LAYOUT layout, bool twin = false);

// Marks `r` (or target texture `id`) as used so its tiles are resolved and mapped before the next
// submission; also activates untouched same-class siblings at the same address. Lock-free once active.
void target_tiles_touch(const ConsoleResource* r);
void target_tiles_touch_id(u32 id);
// SRV view show for target texture `id`: activates only if Tier 2+ NULL-tile zero reads aren't
// supported or a same-class shared tile already exists under its pages (otherwise leaves it unmapped
// so reads return deterministic zeros, re-checking on mapping changes). Lock-free once checked/active.
void target_tiles_touch_srv_id(u32 id);

// Whether showing/mirroring an image view of a target texture needs a target touch on show: SRV views
// record the id for `target_tiles_touch_srv_id` (deferring when no same-class tiles exist on Tier 2+);
// UAV views activate immediately except on depth textures that lose UAV access (their UAV views write
// whole-texture twins, and barrier twin copies touch on their own) and on textures the title created
// undefined: a barrier must take those to another layout before a shader writes them, and it touches them
// (titles keep views of targets they never use in their heaps).
inline bool target_tiles_view_touches(ViewKeyKind kind, bool has_target, bool loses_uav, bool undefined) {
    if (!has_target)
        return false;
    if (kind == VIEW_KEY_SRV)
        return true;
    return kind == VIEW_KEY_UAV && !loses_uav && !undefined;
}

// Before the resource is destroyed: its tiles (and its twin's) go back (once the GPU is done with them).
void target_tiles_remove(ConsoleResource* r);

// Before a title submission: maps the tiles of textures made or remapped since the last one, and unmaps
// those of removed textures, on the tile queue. The submission waits for that by itself (its queue follows
// the tile queue, see gpu_queue_follow_tiles).
void target_tiles_submit();

// A partial discard cannot release the tiles holding the other mips, slices or planes. With no
// mip count the barrier names one flattened subresource or the all-subresources sentinel.
inline bool target_tiles_whole_range(const D3D12_BARRIER_SUBRESOURCE_RANGE& s, u32 mips, u32 slices,
                                     u32 planes) {
    if (!s.NumMipLevels)
        return s.IndexOrFirstMipLevel == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
               (!s.IndexOrFirstMipLevel && mips == 1 && slices == 1 && planes == 1);
    return !s.IndexOrFirstMipLevel && s.NumMipLevels >= mips && !s.FirstArraySlice &&
           s.NumArraySlices >= slices && !s.FirstPlane && s.NumPlanes >= planes;
}

// Notes in `list` what a title barrier on `r` (its layouts already desktop ones) says of its contents: that
// they start anew, or that the title is done with all of them.
void target_tiles_note(ListRecording* list, const ConsoleResource* r, const D3D12_TEXTURE_BARRIER& b);
// Before `list` is submitted, in the order the title submits: what its barriers say decides which textures
// share tiles with textures of other classes from here on.
void target_tiles_follow(const ListRecording* list);

// The id of a resource's target texture (registered by target_tiles_add), or 0. Ids aren't reused: a
// removed texture's id names nothing. Call while the title holds the resource.
u32 target_tiles_id(const ConsoleResource* r);

struct TargetTileUsage {
    u32 textures;
    u32 active;     // textures touched and resolved/scheduled for tile mapping
    u64 shared;     // bytes of tiles named by title memory, each counted once
    u64 own;        // bytes of tiles of one texture's own
    u64 referenced; // bytes the same tiles would take as textures of their own
};
void target_tiles_usage(TargetTileUsage* out);
