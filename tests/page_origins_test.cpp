// Tests for where buffers without a size end (gpu/page_origins).

#include "gpu/page_origins.h"
#include "test.h"

static void map_pages(u64 address, u64 pages) {
    MemChange change = {(const u8*)address, pages * MEM_PAGE_SIZE};
    page_origins_mapped(&change, 1);
}

void test_page_origins() {
    const u64 base = GiB(40) - 2 * MEM_PAGE_SIZE; // its pages lie on both sides of a granule's end
    const u64 end = base + 16 * MEM_PAGE_SIZE;
    auto page = [&](u64 n) { return base + n * MEM_PAGE_SIZE; };
    CHECK(page_origins_reach_end(base, end) == end); // nothing known

    map_pages(page(0), 4);
    map_pages(page(4), 4);
    CHECK(page_origins_reach_end(base + 256, end) == end); // no texture there

    // A texture in the buffer's own mapping says nothing, one in the next does.
    u32 own = page_origins_add_texture(page(1), MEM_PAGE_SIZE);
    CHECK(page_origins_reach_end(base, end) == end);
    u32 a = page_origins_add_texture(page(5) + 4096, MEM_PAGE_SIZE);
    CHECK(page_origins_reach_end(base, end) == page(5));
    CHECK(page_origins_reach_end(base, page(3)) == page(3));
    CHECK(page_origins_reach_end(page(4), end) == end);

    // The page is another's until its last texture is gone.
    u32 b = page_origins_add_texture(page(5), 4096);
    CHECK(!page_origins_remove_texture(page(5) + 4096, MEM_PAGE_SIZE, a));
    CHECK(page_origins_reach_end(base, end) == page(5));
    CHECK(page_origins_remove_texture(page(5), 4096, b));
    CHECK(page_origins_reach_end(base, end) == end);
    CHECK(!page_origins_remove_texture(page(1), MEM_PAGE_SIZE, own)); // no reach ended there

    // Mapped again, a page forgets its textures, and their end changes nothing.
    u32 before = page_origins_add_texture(page(6), MEM_PAGE_SIZE);
    map_pages(page(4), 4);
    CHECK(page_origins_reach_end(base, end) == end);
    u32 after = page_origins_add_texture(page(6), MEM_PAGE_SIZE);
    CHECK(!page_origins_remove_texture(page(6), MEM_PAGE_SIZE, before));
    CHECK(page_origins_reach_end(base, end) == page(6));
    CHECK(page_origins_remove_texture(page(6), MEM_PAGE_SIZE, after));
}
