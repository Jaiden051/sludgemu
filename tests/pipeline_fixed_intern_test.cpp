// Interned pipeline fixed states and desktop pipeline variant slots: equal normalized states
// share one immutable copy, distinct states never alias (bucket collisions included), releasing
// the last reference unlinks the node and later interns of the same state are correct again, and
// a variant slot is published fully filled exactly once however many threads ask for it at once.

#include "string.h"
#include "windows.h"

#include "gpu/graphics_pipeline.h"
#include "test.h"

static PipelineFixedState make_fixed(u32 seed) {
    PipelineFixedState f;
    memset(&f, 0, sizeof(f));
    f.sample_mask = 0x1000u + seed * 7919u;
    f.topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    f.blend.RenderTarget[0].BlendEnable = TRUE;
    f.blend.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
    f.blend.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    f.blend.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    f.blend.RenderTarget[0].RenderTargetWriteMask = 0xF;
    f.rasterizer.FillMode = D3D12_FILL_MODE_SOLID;
    f.rasterizer.CullMode = D3D12_CULL_MODE_NONE;
    f.depth_stencil.DepthEnable = TRUE;
    f.depth_stencil.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    f.element_count = 2;
    f.elements[0].slot = 0;
    f.elements[0].offset = seed * 4u;
    f.elements[0].format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    f.elements[1].slot = 1;
    f.elements[1].offset = 16;
    f.elements[1].format = DXGI_FORMAT_R32_FLOAT;
    return f;
}

static u32 fixed_bucket(const PipelineFixedState& raw) {
    PipelineFixedState norm;
    pipeline_fixed_normalize(raw, &norm);
    return (u32)(pipeline_fixed_hash(norm, 0xcbf29ce484222325ull) % 2048u);
}

struct InternShared {
    PipelineFixedState norms[4];
    const PipelineFixedState* canonical[4];
    volatile long failures;
};

struct InternArg {
    InternShared* shared;
    u32 tid;
};

static DWORD WINAPI intern_worker(void* p) {
    InternArg* arg = (InternArg*)p;
    for (u32 iter = 0; iter != 250u; iter++) {
        u32 idx = (iter + arg->tid) % 4u;
        const PipelineFixedState* got = pipeline_fixed_intern(make_fixed(50 + idx));
        if (got != arg->shared->canonical[idx])
            InterlockedIncrement(&arg->shared->failures);
        if (got) {
            if (memcmp(got, &arg->shared->norms[idx], sizeof(PipelineFixedState)) != 0)
                InterlockedIncrement(&arg->shared->failures);
        }
        pipeline_fixed_release(got);
    }
    return 0;
}

static PipelineOutputs make_outputs(u32 seed) {
    PipelineOutputs o;
    memset(&o, 0, sizeof(o));
    o.render_target_count = 1;
    o.render_target_formats[0] = (u8)(seed + 1u);
    o.sample_count = 1;
    o.sample_mask = 0xFFFFu;
    return o;
}

struct VariantShared {
    PipelineVariantStore* store;
    PipelineOutputs key;
    u8 key_flags;
    volatile long added_count;
    volatile long failures;
    PipelineVariant* volatile seen;
};

static DWORD WINAPI variant_adder(void* p) {
    VariantShared* s = (VariantShared*)p;
    for (u32 iter = 0; iter != 200u; iter++) {
        bool added = false, oom = false;
        PipelineVariant* v = pipeline_variant_add(s->store, s->key, 0, &added, &oom, s->key_flags);
        if (!v)
            InterlockedIncrement(&s->failures);
        if (oom)
            InterlockedIncrement(&s->failures);
        if (added)
            InterlockedIncrement(&s->added_count);
        if (v) {
            if (!pipeline_outputs_equal(v->outputs, s->key))
                InterlockedIncrement(&s->failures);
            InterlockedCompareExchangePointer((void* volatile*)&s->seen, v, nullptr);
            if (v != s->seen)
                InterlockedIncrement(&s->failures);
        }
    }
    return 0;
}

static DWORD WINAPI variant_finder(void* p) {
    VariantShared* s = (VariantShared*)p;
    for (u32 iter = 0; iter != 2000u; iter++) {
        PipelineVariant* v = pipeline_variant_find_inline(s->store, s->key);
        if (v) {
            if (s->store->key_flags != s->key_flags)
                InterlockedIncrement(&s->failures);
            if (!pipeline_outputs_equal(v->outputs, s->key))
                InterlockedIncrement(&s->failures);
            if (v->state != VARIANT_BUILDING)
                InterlockedIncrement(&s->failures);
        }
    }
    return 0;
}

static volatile long g_retired_count = 0;

static void retire_counter(void* p) {
    (void)p;
    InterlockedIncrement(&g_retired_count);
}

void test_pipeline_fixed_intern() {
    // Reuse: equal states (garbage past the element count included) intern to the same copy,
    // whose bytes are the normalized form.
    {
        PipelineFixedState raw = make_fixed(7);
        const PipelineFixedState* a = pipeline_fixed_intern(raw);
        CHECK(a != nullptr);
        PipelineFixedState garbage = raw;
        memset(&garbage.elements[3], 0xA5, sizeof(garbage.elements[3]));
        memset(&garbage.elements[9], 0x3C, sizeof(garbage.elements[9]));
        memset(&garbage.element_step_rate[5], 0xFF, sizeof(garbage.element_step_rate[5]));
        const PipelineFixedState* b = pipeline_fixed_intern(garbage);
        CHECK(b == a);
        PipelineFixedState norm;
        pipeline_fixed_normalize(raw, &norm);
        CHECK(memcmp(a, &norm, sizeof(norm)) == 0);
        // One reference dropped: the copy is still the canonical one for the state.
        pipeline_fixed_release(b);
        CHECK(pipeline_fixed_intern(raw) == a);
        pipeline_fixed_release(a);
        pipeline_fixed_release(a); // the last reference: unlinked and freed
        // Re-interning after the last release gives a correct copy again.
        const PipelineFixedState* c = pipeline_fixed_intern(raw);
        CHECK(c != nullptr);
        CHECK(memcmp(c, &norm, sizeof(norm)) == 0);
        pipeline_fixed_release(c);
    }
    pipeline_fixed_release(nullptr);

    // Distinct states get distinct copies with their own contents.
    {
        const PipelineFixedState* a = pipeline_fixed_intern(make_fixed(11));
        const PipelineFixedState* b = pipeline_fixed_intern(make_fixed(12));
        CHECK(a != nullptr);
        CHECK(b != nullptr);
        CHECK(a != b);
        PipelineFixedState na, nb;
        pipeline_fixed_normalize(make_fixed(11), &na);
        pipeline_fixed_normalize(make_fixed(12), &nb);
        CHECK(memcmp(a, &na, sizeof(na)) == 0);
        CHECK(memcmp(b, &nb, sizeof(nb)) == 0);
        CHECK(memcmp(a, &nb, sizeof(na)) != 0);
        pipeline_fixed_release(a);
        pipeline_fixed_release(b);
    }

    // Bucket collisions: two distinct states hashing to one bucket chain together, and releasing
    // either one leaves the other's canonical copy reachable and correct.
    {
        static int seen[2048];
        for (u32 i = 0; i != 2048u; i++)
            seen[i] = -1;
        u32 s1 = 0, s2 = 0;
        bool found = false;
        for (u32 seed = 0; seed != 400000u; seed++) {
            u32 bucket = fixed_bucket(make_fixed(seed));
            if (seen[bucket] == -1) {
                seen[bucket] = (int)seed;
            } else if (seen[bucket] != (int)seed) {
                s1 = (u32)seen[bucket];
                s2 = seed;
                found = true;
                break;
            }
        }
        CHECK(found);
        if (found) {
            PipelineFixedState n1, n2;
            pipeline_fixed_normalize(make_fixed(s1), &n1);
            pipeline_fixed_normalize(make_fixed(s2), &n2);
            const PipelineFixedState* a = pipeline_fixed_intern(make_fixed(s1));
            const PipelineFixedState* b = pipeline_fixed_intern(make_fixed(s2));
            CHECK(a != nullptr);
            CHECK(b != nullptr);
            CHECK(a != b);
            CHECK(pipeline_fixed_intern(make_fixed(s1)) == a);
            CHECK(pipeline_fixed_intern(make_fixed(s2)) == b);
            pipeline_fixed_release(a);
            pipeline_fixed_release(a); // last reference to the first state
            CHECK(pipeline_fixed_intern(make_fixed(s2)) == b);
            CHECK(memcmp(b, &n2, sizeof(n2)) == 0);
            pipeline_fixed_release(b);
            pipeline_fixed_release(b); // last reference to the second state
            const PipelineFixedState* a2 = pipeline_fixed_intern(make_fixed(s1));
            CHECK(a2 != nullptr);
            CHECK(memcmp(a2, &n1, sizeof(n1)) == 0);
            pipeline_fixed_release(a2);
        }
    }

    // Many distinct states at once: all distinct copies, each re-interning to itself, and all
    // released without disturbing the rest.
    {
        enum { MANY = 4096 };
        static const PipelineFixedState* ptrs[MANY];
        for (u32 i = 0; i != MANY; i++)
            ptrs[i] = pipeline_fixed_intern(make_fixed(1000 + i));
        for (u32 i = 0; i != MANY; i++) {
            CHECK(ptrs[i] != nullptr);
            for (u32 j = 0; j != MANY; j++) {
                if (j != i)
                    CHECK(ptrs[j] != ptrs[i]);
            }
        }
        for (u32 i = 0; i != MANY; i++)
            CHECK(pipeline_fixed_intern(make_fixed(1000 + i)) == ptrs[i]);
        for (u32 i = 0; i != MANY; i++)
            pipeline_fixed_release(ptrs[i]); // the re-intern reference
        for (u32 i = MANY; i != 0; i--)
            pipeline_fixed_release(ptrs[i - 1]);
        PipelineFixedState want;
        pipeline_fixed_normalize(make_fixed(1000 + 1234), &want);
        const PipelineFixedState* again = pipeline_fixed_intern(make_fixed(1000 + 1234));
        CHECK(again != nullptr);
        CHECK(memcmp(again, &want, sizeof(want)) == 0);
        pipeline_fixed_release(again);
    }

    // Concurrent intern/release of shared states: always the canonical copy, contents stable.
    {
        static InternShared shared;
        memset(&shared, 0, sizeof(shared));
        for (u32 i = 0; i != 4u; i++) {
            pipeline_fixed_normalize(make_fixed(50 + i), &shared.norms[i]);
            shared.canonical[i] = pipeline_fixed_intern(make_fixed(50 + i));
            CHECK(shared.canonical[i] != nullptr);
        }
        InternArg args[8];
        HANDLE handles[8];
        for (u32 t = 0; t != 8u; t++) {
            args[t].shared = &shared;
            args[t].tid = t;
            handles[t] = CreateThread(nullptr, 0, intern_worker, &args[t], 0, nullptr);
            CHECK(handles[t] != nullptr);
        }
        WaitForMultipleObjects(8, handles, TRUE, INFINITE);
        for (u32 t = 0; t != 8u; t++)
            CloseHandle(handles[t]);
        CHECK(shared.failures == 0);
        for (u32 i = 0; i != 4u; i++)
            pipeline_fixed_release(shared.canonical[i]);
    }
}

void test_pipeline_variant_publication() {
    // Key comparison and masking helpers: exact 16-byte equality and selective flag masking.
    {
        PipelineOutputs a = make_outputs(3);
        a.depth_format = (u8)DXGI_FORMAT_D32_FLOAT;
        a.rect_list = 1;
        a.quad_mask = 1;
        PipelineOutputs b = a;
        CHECK(pipeline_outputs_equal(a, b));
        b.render_target_formats[7] = 1;
        CHECK(!pipeline_outputs_equal(a, b));
        b = a;
        b.sample_mask = 0x1234u;
        CHECK(!pipeline_outputs_equal(a, b));

        PipelineOutputs m = pipeline_outputs_mask(&a, VARIANT_KEY_IGNORE_DEPTH | VARIANT_KEY_IGNORE_RECT);
        CHECK(m.depth_format == DXGI_FORMAT_UNKNOWN);
        CHECK(m.rect_list == 0);
        CHECK(m.quad_mask == 1);
        CHECK(m.render_target_formats[0] == a.render_target_formats[0]);

        PipelineOutputs m_all = pipeline_outputs_mask(&a, VARIANT_KEY_IGNORE_DEPTH | VARIANT_KEY_IGNORE_RECT |
                                                              VARIANT_KEY_IGNORE_QUAD);
        CHECK(m_all.depth_format == DXGI_FORMAT_UNKNOWN);
        CHECK(m_all.rect_list == 0);
        CHECK(m_all.quad_mask == 0);

        PipelineOutputs m_null = pipeline_outputs_mask(nullptr, VARIANT_KEY_IGNORE_DEPTH);
        PipelineOutputs zero = {};
        CHECK(pipeline_outputs_equal(m_null, zero));
    }

    // Sequential: lazy allocation, reuse, capacity, OOM flag clear at capacity, key_flags publication,
    // destroy/reuse.
    {
        PipelineVariantStore store;
        pipeline_variant_store_init(&store, PIPELINE_MAX_VARIANTS);
        CHECK(store.key_flags == 0u);
        PipelineOutputs k0 = make_outputs(0);
        CHECK(pipeline_variant_find(&store, k0) == nullptr); // nothing allocated yet
        bool added = false, oom = true;
        const u8 first_flags = VARIANT_KEY_IGNORE_DEPTH | VARIANT_KEY_IGNORE_RECT;
        PipelineVariant* v0 = pipeline_variant_add(&store, k0, 7, &added, &oom, first_flags);
        CHECK(v0 != nullptr);
        CHECK(added);
        CHECK(!oom);
        CHECK(store.key_flags == first_flags);
        CHECK(v0->builder == 7u);
        CHECK(store.own_slots);
        CHECK(v0->build_claimed == 1);
        CHECK(v0->state == VARIANT_BUILDING);
        CHECK(pipeline_outputs_equal(v0->outputs, k0));
        CHECK(pipeline_variant_find(&store, k0) == v0);
        PipelineVariant* again = pipeline_variant_add(&store, k0, 0, &added, &oom, VARIANT_KEY_IGNORE_QUAD);
        CHECK(again == v0);
        CHECK(!added);
        CHECK(store.key_flags == first_flags);
        PipelineVariant* all[PIPELINE_MAX_VARIANTS];
        all[0] = v0;
        for (u32 i = 1; i != PIPELINE_MAX_VARIANTS; i++) {
            all[i] = pipeline_variant_add(&store, make_outputs(i), 0, &added, &oom, VARIANT_KEY_IGNORE_QUAD);
            CHECK(all[i] != nullptr);
            CHECK(added);
            CHECK(store.key_flags == first_flags);
            CHECK(pipeline_variant_find(&store, make_outputs(i)) == all[i]);
        }
        for (u32 i = 0; i != PIPELINE_MAX_VARIANTS; i++) {
            for (u32 j = 0; j != PIPELINE_MAX_VARIANTS; j++) {
                if (j != i)
                    CHECK(all[j] != all[i]);
            }
        }
        PipelineVariant* over = pipeline_variant_add(&store, make_outputs(99), 0, &added, &oom);
        CHECK(over == nullptr);
        CHECK(!added);
        CHECK(!oom); // full, not out of memory
        g_retired_count = 0;
        all[0]->desktop = (ID3D12PipelineState*)(uintptr_t)0x1234;
        all[3]->desktop = (ID3D12PipelineState*)(uintptr_t)0x5678;
        pipeline_variant_store_destroy(&store, retire_counter);
        CHECK(g_retired_count == PIPELINE_MAX_VARIANTS);
        CHECK(store.slots == nullptr);
        CHECK(store.count == 0);
        CHECK(store.key_flags == 0u);
        pipeline_variant_store_init(&store, PIPELINE_MAX_VARIANTS);
        PipelineVariant* reused = pipeline_variant_add(&store, k0, 0, &added, &oom);
        CHECK(reused != nullptr);
        CHECK(added);
        pipeline_variant_store_destroy(&store, nullptr);
    }

    // Compute store: exactly one slot, in a tail slot owned by the caller (as new_pipeline_state
    // puts it in the compute object's own allocation): adds never allocate, capacity is one, and
    // destroy leaves the caller's slot untouched.
    {
        PipelineVariantStore store;
        pipeline_variant_store_init(&store, 1);
        static PipelineVariant tail[1];
        memset(tail, 0, sizeof(tail));
        store.slots = tail;
        CHECK(!store.own_slots);
        bool added = false, oom = true;
        PipelineVariant* v = pipeline_variant_add(&store, make_outputs(0), 0, &added, &oom);
        CHECK(v == tail);
        CHECK(added);
        CHECK(!oom);
        CHECK(v->state == VARIANT_BUILDING);
        CHECK(pipeline_variant_add(&store, make_outputs(0), 0, &added, &oom) == v);
        CHECK(!added);
        CHECK(pipeline_variant_add(&store, make_outputs(1), 0, &added, &oom) == nullptr);
        CHECK(!oom);
        pipeline_variant_store_destroy(&store, nullptr);
        CHECK(store.slots == nullptr);
        CHECK(tail[0].state == VARIANT_BUILDING); // the caller's slot was not freed or cleared
    }

    // Concurrent publication: exactly one adder wins the slot, every finder sees it filled.
    {
        PipelineVariantStore store;
        pipeline_variant_store_init(&store, PIPELINE_MAX_VARIANTS);
        static VariantShared shared;
        memset(&shared, 0, sizeof(shared));
        shared.store = &store;
        shared.key = make_outputs(0);
        shared.key_flags = VARIANT_KEY_IGNORE_DEPTH | VARIANT_KEY_IGNORE_QUAD;
        HANDLE handles[8];
        u32 h = 0;
        for (u32 t = 0; t != 4u; t++)
            handles[h++] = CreateThread(nullptr, 0, variant_adder, &shared, 0, nullptr);
        for (u32 t = 0; t != 4u; t++)
            handles[h++] = CreateThread(nullptr, 0, variant_finder, &shared, 0, nullptr);
        for (u32 t = 0; t != 8u; t++)
            CHECK(handles[t] != nullptr);
        WaitForMultipleObjects(8, handles, TRUE, INFINITE);
        for (u32 t = 0; t != 8u; t++)
            CloseHandle(handles[t]);
        CHECK(shared.failures == 0);
        CHECK(shared.added_count == 1);
        CHECK(shared.seen != nullptr);
        CHECK(pipeline_variant_find(&store, shared.key) == shared.seen);
        CHECK(store.count == 1);
        pipeline_variant_store_destroy(&store, nullptr);
    }
}
