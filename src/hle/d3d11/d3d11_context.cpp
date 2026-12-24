// The Direct3D 11 contexts. Each records into a console D3D12 command list: the immediate one's is submitted
// on flushes, fences and presents, a deferred one's where the immediate context executes it.

#include "hle/d3d11/d3d11_objects.h"

#include <libdeflate.h>
#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "core/console_profile.h"
#include "core/memory.h"
#include "hle/d3d12/barriers.h"
#include "hle/xmem/xmem.h"

D3d11Context* g_d3d11_context = nullptr;

// A texture a deferred context records with: its state is only known when the list executes.
struct D3d11Use {
    D3d11Resource* texture; // referenced
    u32 first, last;        // the D3D12_RESOURCE_STATES the list expects it in and leaves it in
};

#define COMMAND_MEMORY_SIZE KiB(4)

// A command list and what it needs until the GPU is done with it.
// Titles keep thousands of small command lists around, and a desktop allocator takes at least a megabyte:
// each context records this many batches in a row on one.
#define ALLOCATOR_BATCHES 32

struct D3d11Allocator {
    D3d11Allocator* next; // while free
    ConsoleCommandAllocator* console;
    u32 references; // its unfinished batches, and the context recording on it
    u32 batches;    // since it was reset
};

struct D3d11Batch {
    D3d11Batch* next;
    D3d11Allocator* allocator; // null for draw bundles
    ConsoleCommandList* list;
    u64 submission;
    void* command_memory; // a deferred context's, see start_batch
    D3d11Use* uses;       // a deferred context's
    u32 use_count;
    u32 use_capacity;
    D3d11DescriptorBlock* descriptors;
    D3d11Block* blocks;
    D3d11Bundle* bundle;       // instead of `list`
    D3d11Query** queries;      // that end in it, until it is submitted; a reference each
    u32 query_count;
    u32 query_capacity;
    ConsoleResource** retired; // textures the title let go of while it was recorded
    u32 retired_count;
    u32 retired_capacity;
};

static const GUID k_iid_context_x = {
    0x48800095, 0x7134, 0x4be7, {0x91, 0x86, 0xb8, 0x6b, 0xec, 0xb2, 0x64, 0x77}};
static const GUID k_iid_performance_context_x = { // the same object, like the device's
    0x9458fe06,
    0xc78d,
    0x47f7,
    {0x96, 0xa0, 0xec, 0x7b, 0x72, 0x7b, 0xe1, 0xe9}};
static const GUID* const k_context_iids[] = {
    &__uuidof(ID3D11DeviceChild),    &__uuidof(ID3D11DeviceContext),       &__uuidof(ID3D11DeviceContext1),
    &__uuidof(ID3D11DeviceContext2), &__uuidof(ID3DUserDefinedAnnotation), &k_iid_context_x,
    &k_iid_performance_context_x};
struct D3d11CommandList {
    D3d11DeviceChild child;
    D3d11Batch* batch;
};

static SRWLOCK g_batch_lock = SRWLOCK_INIT; // guards the variables below and the immediate context's batch
static D3d11Batch* g_submitted_first;       // batches to reuse once the GPU is done with them, oldest first
static D3d11Batch* g_submitted_last;
static D3d11Allocator* g_free_allocators;

static void* const* g_context_table;
static void* const* g_dma_context_table;
static void* const* g_command_list_table;

static volatile long long g_context_indices = 1; // those taken; the first is the immediate context's

static void context_destroy(void* object) {
    InterlockedAnd64(&g_context_indices, ~(1ll << ((D3d11Context*)object)->index));
}

static const D3d11Class k_context_class = {"ID3D11DeviceContext", k_context_iids, ARRAY_COUNT(k_context_iids),
                                           context_destroy};

// --- submissions -------------------------------------------------------------------------------------

static D3d11Context* g_submitting[D3D11_CONTEXTS]; // the contexts with a queue, by index

// The context a submission's number is of, or nullptr.
static D3d11Context* submitter(u64 submission) {
    u64 index = submission >> D3D11_SUBMISSION_INDEX_SHIFT;
    return index < D3D11_CONTEXTS ? g_submitting[index] : nullptr;
}

bool d3d11_submission_done(u64 submission) {
    const D3d11Context* c = submitter(submission);
    return !c || c->fence->desktop->GetCompletedValue() >= submission;
}

void d3d11_submission_wait(u64 submission) {
    if (!d3d11_submission_done(submission)) // without an event it returns when the submission is done
        submitter(submission)->fence->desktop->SetEventOnCompletion(submission, nullptr);
}

void d3d11_retire(ConsoleResource* resource) {
    D3d11Context* self = g_d3d11_context;
    AcquireSRWLockExclusive(&g_batch_lock);
    D3d11Batch* b = self->batch;
    if (b->retired_count == b->retired_capacity) {
        u32 capacity = b->retired_capacity ? b->retired_capacity * 2 : 64;
        ConsoleResource** grown = (ConsoleResource**)realloc(b->retired, capacity * sizeof(*grown));
        if (!grown)
            FATAL("out of memory releasing a texture");
        b->retired = grown;
        b->retired_capacity = capacity;
    }
    b->retired[b->retired_count++] = resource;
    ReleaseSRWLockExclusive(&g_batch_lock);
}

void d3d11_retire_block(D3d11Block* block) {
    AcquireSRWLockExclusive(&g_batch_lock);
    block->next = g_d3d11_context->batch->blocks;
    g_d3d11_context->batch->blocks = block;
    ReleaseSRWLockExclusive(&g_batch_lock);
}

static u64 command_memory_attributes() {
    return xmem_d3d_attributes(XMEM_D3D_OBJECT_RESOURCE, XMEM_TYPE_GRAPHICS_COMMAND_BUFFER_CACHEABLE,
                               COMMAND_MEMORY_SIZE, KiB(4), false);
}

static void free_command_memory(void* memory) {
    if (memory)
        xmem_free(memory, command_memory_attributes());
}

void WINAPI d3d11_garbage_collect(D3d11Device*, UINT) {
    void* memory;
    do {
        memory = nullptr;
        AcquireSRWLockExclusive(&g_batch_lock);
        for (D3d11Batch* b = g_submitted_first; b && !memory; b = b->next)
            if (b->command_memory && d3d11_submission_done(b->submission)) {
                memory = b->command_memory;
                b->command_memory = nullptr;
            }
        ReleaseSRWLockExclusive(&g_batch_lock);
        free_command_memory(memory); // calls title code, so without the lock
    } while (memory);
}

static void release_allocator(D3d11Allocator* a) {
    AcquireSRWLockExclusive(&g_batch_lock);
    if (!--a->references) {
        a->next = g_free_allocators;
        g_free_allocators = a;
    }
    ReleaseSRWLockExclusive(&g_batch_lock);
}

// The allocator for a context's next batch. The previous batch's list is closed, as sharing one needs.
static D3d11Allocator* take_allocator(D3d11Context* self) {
    D3d11Allocator* a = self->allocator;
    if (a && a->batches == ALLOCATOR_BATCHES) {
        release_allocator(a);
        a = nullptr;
    }
    AcquireSRWLockExclusive(&g_batch_lock);
    bool fresh = !a;
    if (fresh && (a = g_free_allocators) != nullptr)
        g_free_allocators = a->next;
    if (a)
        a->references++;
    ReleaseSRWLockExclusive(&g_batch_lock);
    if (fresh) {
        if (a ? FAILED(allocator_reset(a->console))
              : !(a = (D3d11Allocator*)calloc(1, sizeof(D3d11Allocator))) ||
                    FAILED(console_create_command_allocator(
                        g_d3d11_device->d3d12, D3D12_COMMAND_LIST_TYPE_DIRECT,
                        __uuidof(ID3D12CommandAllocator), (void**)&a->console)))
            FATAL("no command allocator for a Direct3D 11 context");
        a->references = 2;
        a->batches = 0;
        self->allocator = a;
    }
    a->batches++;
    return a;
}

// A batch to record on, its list open: the oldest submitted one if the GPU is done with it, else a new one.
static D3d11Batch* take_batch(D3d11Context* self) {
    AcquireSRWLockExclusive(&g_batch_lock);
    D3d11Batch* b = g_submitted_first;
    bool done = b && d3d11_submission_done(b->submission);
    if (done) {
        g_submitted_first = b->next;
        if (!b->next)
            g_submitted_last = nullptr;
    }
    ReleaseSRWLockExclusive(&g_batch_lock);
    if (done) {
        for (u32 i = 0; i < b->retired_count; i++)
            console_release(b->retired[i]);
        b->retired_count = 0;
        b->next = nullptr;
        d3d11_give_descriptors(b->descriptors);
        b->descriptors = nullptr;
        d3d11_give_blocks(b->blocks);
        b->blocks = nullptr;
        free_command_memory(b->command_memory);
        b->command_memory = nullptr;
        if (b->allocator)
            release_allocator(b->allocator);
        b->allocator = nullptr;
    } else if (!(b = (D3d11Batch*)calloc(1, sizeof(D3d11Batch)))) {
        FATAL("out of memory for a Direct3D 11 context");
    }
    if (self->bundles)
        return b;
    b->allocator = take_allocator(self);
    ConsoleCommandListDesc desc = {};
    desc.type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(b->list
                   ? list_reset(b->list, b->allocator->console, nullptr)
                   : console_create_command_list(g_d3d11_device->d3d12, &desc, b->allocator->console, nullptr,
                                                 __uuidof(ID3D12GraphicsCommandList), (void**)&b->list)))
        FATAL("no command list for a Direct3D 11 context");
    return b;
}

// The batch is reused once the GPU is done with its submission.
static void give_batch(D3d11Batch* batch) {
    AcquireSRWLockExclusive(&g_batch_lock);
    (g_submitted_last ? g_submitted_last->next : g_submitted_first) = batch;
    g_submitted_last = batch;
    ReleaseSRWLockExclusive(&g_batch_lock);
}

// Deferred contexts take the memory of each command list from XMemAlloc, on the recording thread, before the
// call that starts the list returns: titles hook that to choose the memory and to keep data of their own
// beside the commands. Nothing is recorded there.
static void start_batch(D3d11Context* self) {
    static volatile long long s_lists;
    D3d11Batch* next = take_batch(self);
    if (self->deferred) {
        self->list_number = (u64)InterlockedIncrement64(&s_lists);
        next->command_memory = xmem_alloc(COMMAND_MEMORY_SIZE, command_memory_attributes());
        if (!next->command_memory)
            FATAL("no command memory for a deferred context");
    }
    AcquireSRWLockExclusive(&g_batch_lock);
    self->batch = next;
    self->list = self->bundles ? nullptr : next->list;
    ReleaseSRWLockExclusive(&g_batch_lock);
}

static bool anything_recorded(const D3d11Context* self) {
    return self->list->desktop.used || self->list->work->segment_count > 1;
}

static void drop_queries(D3d11Batch* batch) {
    for (u32 i = 0; i < batch->query_count; i++)
        d3d11_release(batch->queries[i]);
    batch->query_count = 0;
}

static void submit_batch(D3d11Context* self, D3d11Batch* batch) {
    queue_execute_command_lists(self->queue, 1, &batch->list);
    batch->submission = ++self->submitted;
    for (u32 i = 0; i < batch->query_count; i++)
        batch->queries[i]->submission = batch->submission;
    drop_queries(batch);
    queue_signal(self->queue, self->fence, batch->submission);
    self->waits = false;
}

u64 d3d11_submit(D3d11Context* self) {
    d3d11_float_10_finish(self);
    d3d11_pause_sample_count(self);
    if (!anything_recorded(self)) {
        if (self->waits) // an empty submission, done when what the queue waits for is
            queue_signal(self->queue, self->fence, ++self->submitted);
        self->waits = false;
        return self->submitted;
    }
    D3d11Batch* done = self->batch;
    list_close(self->list);
    submit_batch(self, done);
    start_batch(self);
    give_batch(done); // from here on nothing retires textures with it
    return self->submitted;
}

D3d11DescriptorBlock** d3d11_batch_descriptors(D3d11Context* self) {
    return &self->batch->descriptors;
}

void d3d11_batch_end_query(D3d11Context* self, D3d11Query* query) {
    D3d11Batch* batch = self->batch;
    for (u32 i = 0; i < batch->query_count; i++)
        if (batch->queries[i] == query)
            return;
    if (batch->query_count == batch->query_capacity) {
        u32 capacity = batch->query_capacity ? batch->query_capacity * 2 : 16;
        D3d11Query** grown = (D3d11Query**)realloc(batch->queries, capacity * sizeof(*grown));
        if (!grown)
            FATAL("out of memory recording a command list");
        batch->queries = grown;
        batch->query_capacity = capacity;
    }
    d3d11_add_ref(query);
    batch->queries[batch->query_count++] = query;
}

D3d11Block** d3d11_batch_blocks(D3d11Context* self) {
    return &self->batch->blocks;
}

static D3d11Use* find_use(D3d11Batch* batch, D3d11Resource* texture) {
    u32 hint = texture->use_hint; // other threads' lists write theirs there too
    if (hint < batch->use_count && batch->uses[hint].texture == texture)
        return &batch->uses[hint];
    for (u32 i = 0; i < batch->use_count; i++)
        if (batch->uses[i].texture == texture) {
            texture->use_hint = i;
            return &batch->uses[i];
        }
    return nullptr;
}

static void add_use(D3d11Batch* batch, D3d11Resource* texture, u32 state) {
    if (batch->use_count == batch->use_capacity) {
        u32 capacity = batch->use_capacity ? batch->use_capacity * 2 : 64;
        D3d11Use* grown = (D3d11Use*)realloc(batch->uses, capacity * sizeof(*grown));
        if (!grown)
            FATAL("out of memory recording a command list");
        batch->uses = grown;
        batch->use_capacity = capacity;
    }
    d3d11_add_ref(texture);
    texture->use_hint = batch->use_count;
    batch->uses[batch->use_count++] = {texture, state, state};
}

void d3d11_use(D3d11Context* self, D3d11Resource* texture, u32 state) {
    u32* current = &texture->state;
    if (self->deferred) {
        D3d11Use* use = find_use(self->batch, texture);
        if (!use) {
            add_use(self->batch, texture, state);
            return;
        }
        current = &use->last;
    }
    if (*current == state)
        return;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = (ID3D12Resource*)texture->d3d12; // a console object, as titles pass them
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = (D3D12_RESOURCE_STATES)*current;
    b.Transition.StateAfter = (D3D12_RESOURCE_STATES)state;
    console_record_resource_barriers(self->list, 1, &b);
    d3d11_draw_state_unbound(self);
    *current = state;
}

// --- command lists -----------------------------------------------------------------------------------

static void command_list_destroy(void* object) {
    D3d11Batch* batch = ((D3d11CommandList*)object)->batch;
    for (u32 i = 0; i < batch->use_count; i++)
        d3d11_release(batch->uses[i].texture);
    batch->use_count = 0;
    drop_queries(batch); // of a list that never ran
    if (batch->bundle)
        d3d11_bundle_free(batch->bundle);
    batch->bundle = nullptr;
    give_batch(batch);
}

static const GUID* const k_command_list_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11CommandList)};
static const D3d11Class k_command_list_class = {"ID3D11CommandList", k_command_list_iids,
                                                ARRAY_COUNT(k_command_list_iids), command_list_destroy};

static HRESULT WINAPI context_finish_command_list(D3d11Context* self, BOOL restore, D3d11CommandList** out) {
    if (!self->deferred)
        return DXGI_ERROR_INVALID_CALL;
    d3d11_float_10_finish(self);
    d3d11_pause_sample_count(self);
    D3d11Batch* batch = self->batch;
    HRESULT hr = self->bundles ? S_OK : list_close(self->list);
    D3d11CommandList* l = (D3d11CommandList*)d3d11_alloc_child(sizeof(D3d11CommandList),
                                                               &k_command_list_class, g_command_list_table);
    l->batch = batch;
    start_batch(self);
    if (self->bundles)
        self->batch->bundle = d3d11_bundle_start(self, restore);
    else if (!restore)
        d3d11_draw_state_clear(self);
    if (FAILED(hr) || !out) {
        d3d11_release(l);
        return hr;
    }
    *out = l;
    return S_OK;
}

static void WINAPI context_execute_command_list(D3d11Context* self, D3d11CommandList* list, BOOL restore) {
    if (self->deferred || !list) {
        LOG_W_ONCE("d3d11", "a deferred context executing a command list isn't supported");
        return;
    }
    D3d11Batch* batch = list->batch;
    if (batch->bundle) { // the context has its own state afterwards, whatever `restore` is
        d3d11_bundle_run(self, batch->bundle);
        batch->submission = self->submitted + 1;
        return;
    }
    for (u32 i = 0; i < batch->use_count; i++)
        d3d11_use(self, batch->uses[i].texture, batch->uses[i].first);
    d3d11_submit(self);
    submit_batch(self, batch);
    for (u32 i = 0; i < batch->use_count; i++)
        batch->uses[i].texture->state = batch->uses[i].last;
    if (!restore)
        d3d11_draw_state_clear(self);
}

static D3D11_DEVICE_CONTEXT_TYPE WINAPI context_get_type(D3d11Context* self) {
    return self->deferred ? D3D11_DEVICE_CONTEXT_DEFERRED : D3D11_DEVICE_CONTEXT_IMMEDIATE;
}

// --- entries -----------------------------------------------------------------------------------------

static void WINAPI context_clear_render_target_view(D3d11Context* self, D3d11View* view,
                                                    const FLOAT color[4]) {
    if (!view)
        return;
    if (view->resource->twin_of)
        d3d11_float_10_use(self, view->resource, true, true);
    else
        d3d11_float_10_finish(self);
    d3d11_use(self, view->resource, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list_clear_render_target_view(self->list, view->target, color, 0, nullptr);
    d3d11_draw_state_unbound(self);
}

static void WINAPI context_clear_render_target_view_x(D3d11Context* self, D3d11View* view, UINT,
                                                      const FLOAT color[4]) {
    static const FLOAT k_black[4] = {};
    context_clear_render_target_view(self, view, color ? color : k_black);
}

// The desktop keeps to itself what is compressed: for titles nothing is.
static UINT WINAPI context_get_resource_compression(D3d11Context*, D3d11Resource*) {
    return 0;
}

static void WINAPI context_clear_depth_stencil_view(D3d11Context* self, D3d11View* view, UINT flags,
                                                    FLOAT depth, UINT8 stencil) {
    if (!view)
        return;
    d3d11_float_10_finish(self);
    d3d11_use(self, view->resource, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    list_clear_depth_stencil_view(self->list, view->target, (D3D12_CLEAR_FLAGS)flags, depth, stencil, 0,
                                  nullptr);
    d3d11_draw_state_unbound(self);
}

static void WINAPI context_flush(D3d11Context* self) {
    d3d11_submit(self);
}

#define INSERT_FENCE_NO_KICKOFF 0x1

static UINT64 WINAPI context_insert_fence(D3d11Context* self, UINT flags) {
    if (flags & INSERT_FENCE_NO_KICKOFF)
        return self->submitted + (anything_recorded(self) ? 1 : 0);
    return d3d11_submit(self);
}

// Work recorded from here on waits for what another context submitted.
static void WINAPI context_insert_wait_on_fence(D3d11Context* self, UINT, UINT64 fence) {
    const D3d11Context* other = submitter(fence);
    if (self->deferred || !other || other == self)
        return;
    d3d11_submit(self);
    queue_wait(self->queue, other->fence, fence);
    self->waits = true;
}

static void WINAPI context_write_value_bottom_of_pipe(D3d11Context* self, void* destination, UINT value) {
    d3d11_pause_sample_count(self);
    list_write_32bit_bottom_of_pipe_x(self->list, (u64)destination, value, 0, 0);
    d3d11_draw_state_unbound(self);
}

static void WINAPI context_write_value_end_of_pipe_64(D3d11Context* self, void* destination, UINT64 value,
                                                      UINT) {
    d3d11_pause_sample_count(self);
    list_write_64bit_bottom_of_pipe_x(self->list, (u64)destination, value, 0, 0);
    d3d11_draw_state_unbound(self);
}

// Every depth unit of the hardware keeps an occlusion count of its own, all of which titles add up.
#define QUERY_USE_LAST_SETTINGS 0x100

static void WINAPI context_write_query(D3d11Context* self, UINT type, UINT index, UINT flags,
                                       D3d11Resource* buffer, UINT offset, UINT stride) {
    if (type != D3D11_QUERY_OCCLUSION || !buffer) {
        LOG_W_ONCE("d3d11", "queries of type %u aren't written", type);
        return;
    }
    if (flags & QUERY_USE_LAST_SETTINGS)
        LOG_W_ONCE("d3d11", "queries written with the settings of the last one aren't supported");
    if (index)
        LOG_W_ONCE("d3d11", "the second occlusion count is written as the first");
    u32 units = console_profile().model == CONSOLE_ONE_X ? 0xFF : 0xF;
    d3d11_write_sample_counts(self, d3d11_buffer_address(self, buffer) + offset, stride,
                              flags & 0xFF ? flags & units : units);
}

// shortcut: counts run on, which is the same to titles that take differences; to do once one reads a count
// alone.
static void WINAPI context_reset_query(D3d11Context*, UINT, UINT, UINT) {}
static void WINAPI context_configure_query(D3d11Context*, UINT, const void*, UINT) {}
static void WINAPI context_set_predication_from_query(D3d11Context*, UINT, D3d11Resource*, UINT, UINT) {}

// shortcut: waits for this context's own earlier work, which writes the values titles wait for. To do for
// those the CPU or a DMA engine writes once a title waits for one.
static void WINAPI context_insert_wait_on_memory(D3d11Context* self, const void*, UINT, D3D11_COMPARISON_FUNC,
                                                 UINT, UINT) {
    d3d11_full_barrier(self);
}

// Presents are done with a back buffer before later work of the same queue writes it.
static void WINAPI context_insert_wait_on_present(D3d11Context*, UINT, D3d11Resource*) {}

// How the console's shader engines share the work.
static void WINAPI context_set_draw_balancing(D3d11Context*, UINT, UINT) {}

static HRESULT WINAPI context_query_interface(D3d11Context* self, REFIID iid, void** out) {
    return SUCCEEDED(d3d11_query_private(self, iid, out)) ? S_OK : d3d11_query(self, iid, out);
}

static void WINAPI context_write_timestamp_to_memory(D3d11Context* self, void* destination) {
    list_write_64bit_bottom_of_pipe_x(self->list, (u64)destination, 0, 0, WRITE_BOTTOM_GPU_TIMESTAMP);
    d3d11_draw_state_unbound(self);
}

static void WINAPI context_fill_memory_with_value(D3d11Context* self, void* destination, UINT64 size,
                                                  UINT value) {
    list_fill_32bit_x(self->list, (u64)destination, size, value, 0);
    d3d11_draw_state_unbound(self);
}

static void WINAPI context_copy_memory_to_memory(D3d11Context* self, void* destination, void* source,
                                                 SIZE_T size) {
    list_copy_memory_to_memory_x(self->list, (u64)destination, (u64)source, size, 0);
    d3d11_draw_state_unbound(self);
}

void d3d11_full_barrier(D3d11Context* self) {
    D3D12_GLOBAL_BARRIER b = {D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COMMON,
                              D3D12_BARRIER_ACCESS_COMMON};
    D3D12_BARRIER_GROUP g = {};
    g.Type = D3D12_BARRIER_TYPE_GLOBAL;
    g.NumBarriers = 1;
    g.pGlobalBarriers = &b;
    self->list->desktop->Barrier(1, &g);
}

static void WINAPI context_insert_wait_until_idle(D3d11Context* self, UINT) {
    d3d11_full_barrier(self);
}

static void WINAPI context_flush_gpu_caches(D3d11Context* self, D3d11Resource*) {
    d3d11_full_barrier(self);
}

static void WINAPI context_flush_gpu_cache_range(D3d11Context* self, UINT, void*, SIZE_T) {
    d3d11_full_barrier(self);
}

// Events for the console's capture tools.
static INT WINAPI context_pix_begin_event(D3d11Context*, LPCWSTR) {
    return 0;
}

static INT WINAPI context_pix_end_event(D3d11Context*) {
    return 0;
}

static void WINAPI context_pix_set_marker(D3d11Context*, LPCWSTR) {}

static BOOL WINAPI context_pix_get_status(D3d11Context*) {
    return FALSE;
}

static const ConsoleEntry k_context_impl[] = {
    CONSOLE_ENTRY(0, context_query_interface),
    CONSOLE_ENTRY(15, d3d11_map),
    CONSOLE_ENTRY(16, d3d11_unmap),
    CONSOLE_ENTRY(50, context_clear_render_target_view),
    CONSOLE_ENTRY(53, context_clear_depth_stencil_view),
    CONSOLE_ENTRY(58, context_execute_command_list),
    CONSOLE_ENTRY(111, context_flush),
    CONSOLE_ENTRY(112, context_get_type),
    CONSOLE_ENTRY(114, context_finish_command_list),
    CONSOLE_ENTRY(140, context_pix_begin_event),
    CONSOLE_ENTRY(141, context_pix_end_event),
    CONSOLE_ENTRY(142, context_pix_set_marker),
    CONSOLE_ENTRY(143, context_pix_get_status),
    CONSOLE_ENTRY(151, context_flush_gpu_caches),
    CONSOLE_ENTRY(152, context_flush_gpu_cache_range),
    CONSOLE_ENTRY(153, context_insert_wait_until_idle),
    CONSOLE_ENTRY(154, context_insert_fence),
    CONSOLE_ENTRY(155, context_insert_wait_on_fence),
    CONSOLE_ENTRY(214, context_write_value_bottom_of_pipe),
    CONSOLE_ENTRY(215, context_copy_memory_to_memory),
    CONSOLE_ENTRY(224, context_insert_wait_on_present),
    CONSOLE_ENTRY(225, context_clear_render_target_view_x),
    CONSOLE_ENTRY(226, context_get_resource_compression),
    CONSOLE_ENTRY(251, context_insert_wait_on_memory),
    CONSOLE_ENTRY(256, context_write_query),
    CONSOLE_ENTRY(257, context_reset_query),
    CONSOLE_ENTRY(258, context_configure_query),
    CONSOLE_ENTRY(264, context_set_predication_from_query),
    CONSOLE_ENTRY(266, context_write_value_end_of_pipe_64),
    CONSOLE_ENTRY(272, context_set_draw_balancing),
    CONSOLE_ENTRY(216, context_fill_memory_with_value),
    CONSOLE_ENTRY(252, context_write_timestamp_to_memory),
};

// --- DMA contexts ------------------------------------------------------------------------------------

// Each has a queue of its own, as on the console, where they are engines beside the graphics one. What the
// GPU does for them is recorded like the immediate context's.

static const D3d11Class k_dma_context_class = {"ID3D11DmaEngineContextX", nullptr, 0, nullptr};

// shortcut: decompressed right here instead of later on the engine, so the calling thread waits for the GPU
// work ordered before. To do on a thread of its own once a title orders it after work it submits later.
static HRESULT WINAPI dma_lz_decompress_memory(D3d11Context* self, void* destination, const void* source,
                                               UINT size, UINT) {
    d3d11_submission_wait(d3d11_submit(self));
    MemRange range;
    libdeflate_decompressor* d = libdeflate_alloc_decompressor();
    if (!d)
        return E_OUTOFMEMORY;
    size_t written = 0;
    libdeflate_result result = LIBDEFLATE_BAD_DATA;
    if (mem_is_mapped(source, size) && mem_query_range(destination, &range)) {
        usize room = (u8*)range.base + range.size - (u8*)destination;
        const u8* s = (const u8*)source;
        bool header = size >= 2 && (s[0] & 0x0F) == 8 && (s[0] << 8 | s[1]) % 31 == 0;
        result = (header ? libdeflate_zlib_decompress
                         : libdeflate_deflate_decompress)(d, source, size, destination, room, &written);
    }
    libdeflate_free_decompressor(d);
    self->lz_error = result;
    if (result != LIBDEFLATE_SUCCESS)
        LOG_W("d3d11", "%u bytes of compressed data can't be decompressed (%d)", size, result);
    return S_OK;
}

static void WINAPI dma_copy_last_error_code_to_memory(D3d11Context* self, UINT* destination) {
    *destination = self->lz_error;
}

static D3d11Context* new_context(bool deferred, const D3d11Class* klass, void* const* table) {
    D3d11Context* c = (D3d11Context*)d3d11_alloc_child(sizeof(D3d11Context), klass, table);
    memcpy(c->functions, g_context_table, sizeof(c->functions));
    c->out_of_line = D3D11_OUT_OF_LINE_FAST_RESOURCES | D3D11_OUT_OF_LINE_FAST_SEMANTICS;
    c->deferred = deferred;
    c->draw = d3d11_draw_state_new();
    d3d11_draw_state_clear(c);
    return c;
}

static bool take_index(unsigned long* index) {
    do {
        if (!_BitScanForward64(index, ~(u64)g_context_indices)) {
            LOG_W("d3d11", "more than %u contexts at once", D3D11_CONTEXTS);
            return false;
        }
    } while (_interlockedbittestandset64(&g_context_indices, *index));
    return true;
}

#define CREATE_DRAW_BUNDLES             0x20000
#define CREATE_FAST_SEMANTICS           0x80000
#define CREATE_IMMEDIATE_FAST_SEMANTICS 0x02000000 // of the device

// Entries that record other work than draws, by number: none of it goes into draw bundles.
static const u8 k_not_in_bundles[] = {27, 28,  46,  47,  48,  49,  50,  51,  52,  53,  54,  57,
                                      58, 111, 151, 152, 153, 154, 155, 197, 214, 215, 216, 252};

static u32 context_place(u32 entry) {
    return d3d11_table_place(k_d3d11_context_entries, ARRAY_COUNT(k_d3d11_context_entries), entry);
}

static u64 WINAPI context_not_in_bundles() {
    LOG_W_ONCE("d3d11", "work other than draws in a draw bundle isn't supported");
    return 0;
}

HRESULT WINAPI d3d11_create_deferred_context(D3d11Device*, UINT flags, D3d11Context** out) {
    if (!out)
        return E_INVALIDARG;
    unsigned long index;
    if (!take_index(&index))
        return E_OUTOFMEMORY;
    *out = new_context(true, &k_context_class, g_context_table);
    (*out)->index = index;
    (*out)->bundles = flags & CREATE_DRAW_BUNDLES;
    (*out)->fast_semantics = flags & CREATE_FAST_SEMANTICS;
    start_batch(*out);
    if ((*out)->bundles) {
        for (u8 entry : k_not_in_bundles)
            (*out)->functions[context_place(entry)] = (void*)context_not_in_bundles;
        (*out)->batch->bundle = d3d11_bundle_start(*out, false);
    }
    return S_OK;
}

// Gives a context a queue, and its first batch.
static HRESULT make_submitting(D3d11Context* c, D3d11Device* device) {
    D3D12_COMMAND_QUEUE_DESC queue = {};
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    // From 1: titles take a fence of 0 for one that couldn't be inserted.
    c->submitted = (u64)c->index << D3D11_SUBMISSION_INDEX_SHIFT | 1;
    HRESULT hr =
        console_create_command_queue(device->d3d12, &queue, __uuidof(ID3D12CommandQueue), (void**)&c->queue);
    if (SUCCEEDED(hr))
        hr = console_create_fence(device->d3d12, c->submitted, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                                  (void**)&c->fence);
    if (FAILED(hr))
        return hr;
    g_submitting[c->index] = c;
    start_batch(c);
    return S_OK;
}

// Its index stays taken for good: its submissions' numbers may be asked about after it is released.
HRESULT WINAPI d3d11_create_dma_context(D3d11Device* self, const void*, D3d11Context** out) {
    if (!out)
        return E_INVALIDARG;
    unsigned long index;
    if (!take_index(&index))
        return E_OUTOFMEMORY;
    *out = new_context(false, &k_dma_context_class, g_dma_context_table);
    (*out)->index = index;
    return make_submitting(*out, self);
}

HRESULT d3d11_context_init(D3d11Device* device) {
    ConsoleEntry impl[ARRAY_COUNT(k_d3d11_context_entries)];
    memcpy(impl, k_context_impl, sizeof(k_context_impl));
    memcpy(impl + ARRAY_COUNT(k_context_impl), k_d3d11_draw_entries,
           k_d3d11_draw_entry_count * sizeof(ConsoleEntry));
    g_context_table = d3d11_build_table("ID3D11DeviceContext", k_d3d11_context_entries,
                                        ARRAY_COUNT(k_d3d11_context_entries), impl,
                                        ARRAY_COUNT(k_context_impl) + k_d3d11_draw_entry_count);
    d3d11_draw_init();
    g_command_list_table = d3d11_build_table("ID3D11CommandList", k_d3d11_shader_entries,
                                             ARRAY_COUNT(k_d3d11_shader_entries), nullptr, 0);
    const ConsoleEntry dma[] = {
        {9, g_context_table[context_place(47)]},  // CopyResource
        {10, g_context_table[context_place(46)]}, // CopySubresourceRegion
        CONSOLE_ENTRY(16, context_insert_fence),
        CONSOLE_ENTRY(17, context_insert_wait_on_fence),
        CONSOLE_ENTRY(18, context_flush),
        CONSOLE_ENTRY(19, dma_copy_last_error_code_to_memory),
        CONSOLE_ENTRY(21, context_copy_memory_to_memory),
        CONSOLE_ENTRY(22, context_fill_memory_with_value),
        CONSOLE_ENTRY(24, dma_lz_decompress_memory),
    };
    g_dma_context_table = d3d11_build_table("ID3D11DmaEngineContextX", k_d3d11_dma_context_entries,
                                            ARRAY_COUNT(k_d3d11_dma_context_entries), dma, ARRAY_COUNT(dma));
    D3d11Context* c = new_context(false, &k_context_class, g_context_table);
    c->fast_semantics = device->creation_flags & CREATE_IMMEDIATE_FAST_SEMANTICS;
    HRESULT hr = make_submitting(c, device);
    if (SUCCEEDED(hr))
        g_d3d11_context = c;
    return hr;
}
