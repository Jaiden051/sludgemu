// loader/tls_donor_pool.cpp: the static TLS slots hand-mapped title DLLs borrow.
//
// Integration test, no test doubles: it loads the donor copies the build staged beside this
// executable through the same pool the loader uses, so a staging or donor regression fails here.
// What it pins down is the contract setup_dll_tls relies on:
//   - each staged copy loads and reports a static slot and a non-zero reserve;
//   - the copies have distinct slots (the loader keys modules by path);
//   - a template copied into a slot lands at the start of that thread's block, and a later copy
//     replaces it rather than accumulating;
//   - a thread created afterwards starts from the donor's empty template, so init_thread_tls has
//     to copy the title template in on that thread too.
#include <string.h>
#include <windows.h>

#include "loader/tls_donor_pool.h"
#include "test.h"

static wchar_t g_exe_dir[MAX_PATH];

static void test_fit_check() {
    CHECK(tls_template_fits(0, 0, 0));
    CHECK(tls_template_fits(8, 8, 16));
    CHECK(!tls_template_fits(9, 8, 16));
    CHECK(!tls_template_fits(8, 9, 16));
    // The sum must not wrap: a huge zero fill or template is refused, not accepted as small.
    CHECK(!tls_template_fits(0xFFFFFFFFu, 0x100, 0x10000));
    CHECK(!tls_template_fits(0x100, 0xFFFFFFFFu, 0x10000));
    CHECK(!tls_template_fits(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu));
}

static void test_staged_donors() {
    // Two slots prove the per-copy slots are distinct, which is what makes the pool work at all.
    TlsDonorPool pool;
    pool.init(g_exe_dir, true);
    u32 slot_a = 0, slot_b = 0, capacity_a = 0, capacity_b = 0;
    CHECK(pool.acquire(0, 0, &slot_a, &capacity_a));
    CHECK(pool.acquire(0, 0, &slot_b, &capacity_b));
    if (!capacity_a || !capacity_b)
        return; // nothing loaded: the CHECKs above already failed
    CHECK(capacity_a == capacity_b);
    CHECK(slot_a != slot_b);

    // The block the loader writes into must exist on this thread and be the donor's own reserve.
    u8* block_a = (u8*)TlsDonorPool::block(slot_a);
    u8* block_b = (u8*)TlsDonorPool::block(slot_b);
    CHECK(block_a != nullptr && block_b != nullptr && block_a != block_b);
    if (!block_a || !block_b)
        return;

    u8 tmpl[24];
    for (u32 i = 0; i < ARRAY_COUNT(tmpl); i++)
        tmpl[i] = (u8)(0xA0 + i);
    CHECK(TlsDonorPool::copy_template(slot_a, capacity_a, tmpl, sizeof(tmpl), 0));
    CHECK(memcmp(block_a, tmpl, sizeof(tmpl)) == 0);

    // A second template of a different length replaces the first and zero-fills its own tail.
    u8 tmpl2[4] = {1, 2, 3, 4};
    CHECK(TlsDonorPool::copy_template(slot_a, capacity_a, tmpl2, sizeof(tmpl2), 8));
    CHECK(memcmp(block_a, tmpl2, sizeof(tmpl2)) == 0);
    for (u32 i = sizeof(tmpl2); i < sizeof(tmpl2) + 8; i++)
        CHECK(block_a[i] == 0);

    // A template larger than the reserve is refused instead of overrunning the block.
    CHECK(!TlsDonorPool::copy_template(slot_a, capacity_a, tmpl, sizeof(tmpl), capacity_a));

    // It gets the larger donor instead, once.
    u32 slot_large = 0, capacity_large = 0;
    CHECK(pool.acquire(sizeof(tmpl), capacity_a, &slot_large, &capacity_large));
    CHECK(TlsDonorPool::copy_template(slot_large, capacity_large, tmpl, sizeof(tmpl), capacity_a));
    CHECK(!pool.acquire(sizeof(tmpl), capacity_a, &slot_large, &capacity_large));
}

struct ThreadCheck {
    u32 slot;
    u32 capacity;
    u32 template_size;
    bool started_empty; // the new thread's block held the donor's empty template
    bool copied;        // the title template could be copied in on that thread
    bool isolated;      // and the donor's slot still holds the template there
};

// Runs on a fresh thread. Everything the block says is checked here: once this thread exits its
// TLS block may be released, so the caller must not look at it afterwards.
static DWORD WINAPI thread_check(void* param) {
    ThreadCheck* c = (ThreadCheck*)param;
    u8* block = (u8*)TlsDonorPool::block(c->slot);
    if (!block)
        return 0;

    // The OS copied the donor's own (all zero) template, not this thread's earlier contents.
    bool zeroed = true;
    for (u32 i = 0; i < c->template_size; i++)
        zeroed = zeroed && block[i] == 0;
    c->started_empty = zeroed;

    u8 tmpl[8] = {9, 8, 7, 6, 5, 4, 3, 2};
    c->copied = TlsDonorPool::copy_template(c->slot, c->capacity, tmpl, sizeof(tmpl), 0) &&
                memcmp(block, tmpl, sizeof(tmpl)) == 0;
    c->isolated = memcmp(block, tmpl, sizeof(tmpl)) == 0;
    return 0;
}

static void test_new_thread_blocks(TlsDonorPool& pool) {
    u32 slot = 0, capacity = 0;
    CHECK(pool.acquire(0, 0, &slot, &capacity));
    if (!capacity)
        return; // no donor: already reported

    u8* main_block = (u8*)TlsDonorPool::block(slot);
    CHECK(main_block != nullptr);
    if (!main_block)
        return;

    // Give this thread a recognisable template. A new thread must not inherit it.
    u8 main_tmpl[16];
    memset(main_tmpl, 0x5A, sizeof(main_tmpl));
    CHECK(TlsDonorPool::copy_template(slot, capacity, main_tmpl, sizeof(main_tmpl), 0));
    CHECK(memcmp(main_block, main_tmpl, sizeof(main_tmpl)) == 0);

    ThreadCheck c = {};
    c.slot = slot;
    c.capacity = capacity;
    c.template_size = sizeof(main_tmpl);
    HANDLE thread = CreateThread(nullptr, 0, thread_check, &c, 0, nullptr);
    CHECK(thread != nullptr);
    if (thread) {
        CHECK(WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0);
        CloseHandle(thread);
    }
    CHECK(c.started_empty);
    CHECK(c.copied);
    CHECK(c.isolated);

    // The other thread's writes never reached this thread's block.
    CHECK(memcmp(main_block, main_tmpl, sizeof(main_tmpl)) == 0);
}

void test_tls_donor() {
    DWORD n = GetModuleFileNameW(nullptr, g_exe_dir, ARRAY_COUNT(g_exe_dir));
    CHECK(n && n < ARRAY_COUNT(g_exe_dir));
    if (!n || n >= ARRAY_COUNT(g_exe_dir))
        return;
    // Strip the file name: the staged copies sit beside this executable.
    wchar_t* slash = wcsrchr(g_exe_dir, L'\\');
    if (slash)
        *slash = 0;

    test_fit_check();
    test_staged_donors();

    // A pool initialised once, like the loader's: slots come out in order, are all distinct, and
    // run out at the last staged copy instead of pretending there is a donor where there is none.
    TlsDonorPool pool;
    pool.init(g_exe_dir, true);
    test_new_thread_blocks(pool);
    u32 slots[16];
    u32 capacity = 0, count = 0;
    while (count < ARRAY_COUNT(slots) && pool.acquire(0, 0, &slots[count], &capacity))
        count++;
    CHECK(count > 0 && count < ARRAY_COUNT(slots));
    CHECK(capacity > 0);
    for (u32 i = 0; i < count; i++)
        for (u32 j = i + 1; j < count; j++)
            CHECK(slots[i] != slots[j]);
    printf("tls donors: %u staged slots (up to 0x%x bytes), distinct and filled per thread\n", count,
           capacity);
}
