// The Direct3D 11 contexts. Each records into a console D3D12 command list: the immediate one's is submitted
// on flushes, fences and presents, a deferred one's where the immediate context executes it.

#include "hle/d3d11/d3d11_objects.h"

#include <stdlib.h>
#include <string.h>

#include "common/log.h"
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
struct D3d11Batch {
    D3d11Batch* next;
    ConsoleCommandAllocator* allocator;
    ConsoleCommandList* list;
    u64 submission;
    void* command_memory; // a deferred context's, see start_batch
    D3d11Use* uses;       // a deferred context's
    u32 use_count;
    u32 use_capacity;
    D3d11DescriptorBlock* descriptors;
    D3d11Query* queries;       // that end in it, until it is submitted
    ConsoleResource** retired; // textures the title let go of while it was recorded
    u32 retired_count;
    u32 retired_capacity;
};

static const GUID k_iid_context_x = {
    0x48800095, 0x7134, 0x4be7, {0x91, 0x86, 0xb8, 0x6b, 0xec, 0xb2, 0x64, 0x77}};
static const GUID* const k_context_iids[] = {
    &__uuidof(ID3D11DeviceChild),    &__uuidof(ID3D11DeviceContext),       &__uuidof(ID3D11DeviceContext1),
    &__uuidof(ID3D11DeviceContext2), &__uuidof(ID3DUserDefinedAnnotation), &k_iid_context_x};
struct D3d11CommandList {
    D3d11DeviceChild child;
    D3d11Batch* batch;
};

static SRWLOCK g_batch_lock = SRWLOCK_INIT; // guards the variables below and the immediate context's batch
static D3d11Batch* g_submitted_first;       // batches to reuse once the GPU is done with them, oldest first
static D3d11Batch* g_submitted_last;

static void* const* g_context_table;
static void* const* g_command_list_table;

static const D3d11Class k_context_class = {"ID3D11DeviceContext", k_context_iids, ARRAY_COUNT(k_context_iids),
                                           nullptr};

// --- submissions -------------------------------------------------------------------------------------

bool d3d11_submission_done(const D3d11Context* self, u64 submission) {
    return self->fence->desktop->GetCompletedValue() >= submission;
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
            if (b->command_memory && d3d11_submission_done(g_d3d11_context, b->submission)) {
                memory = b->command_memory;
                b->command_memory = nullptr;
            }
        ReleaseSRWLockExclusive(&g_batch_lock);
        free_command_memory(memory); // calls title code, so without the lock
    } while (memory);
}

// A batch to record on, its list open: the oldest submitted one if the GPU is done with it, else a new one.
static D3d11Batch* take_batch() {
    AcquireSRWLockExclusive(&g_batch_lock);
    D3d11Batch* b = g_submitted_first;
    bool done = b && d3d11_submission_done(g_d3d11_context, b->submission);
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
        free_command_memory(b->command_memory);
        b->command_memory = nullptr;
        if (FAILED(allocator_reset(b->allocator)) || FAILED(list_reset(b->list, b->allocator, nullptr)))
            FATAL("a command list of a Direct3D 11 context can't be recorded again");
        return b;
    }
    b = (D3d11Batch*)calloc(1, sizeof(D3d11Batch));
    ConsoleCommandListDesc desc = {};
    desc.type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ConsoleDevice* device = g_d3d11_device->d3d12;
    if (!b ||
        FAILED(console_create_command_allocator(device, desc.type, __uuidof(ID3D12CommandAllocator),
                                                (void**)&b->allocator)) ||
        FAILED(console_create_command_list(device, &desc, b->allocator, nullptr,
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
    D3d11Batch* next = take_batch();
    if (self->deferred) {
        next->command_memory = xmem_alloc(COMMAND_MEMORY_SIZE, command_memory_attributes());
        if (!next->command_memory)
            FATAL("no command memory for a deferred context");
    }
    AcquireSRWLockExclusive(&g_batch_lock);
    self->batch = next;
    self->list = next->list;
    ReleaseSRWLockExclusive(&g_batch_lock);
}

static bool anything_recorded(const D3d11Context* self) {
    return self->list->desktop.used || self->list->work->segment_count > 1;
}

static void submit_batch(D3d11Context* self, D3d11Batch* batch) {
    queue_execute_command_lists(self->queue, 1, &batch->list);
    batch->submission = ++self->submitted;
    for (D3d11Query* q = batch->queries; q; q = q->next)
        q->submission = batch->submission;
    batch->queries = nullptr;
    queue_signal(self->queue, self->fence, batch->submission);
}

u64 d3d11_submit(D3d11Context* self) {
    if (!anything_recorded(self))
        return self->submitted;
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

D3d11Query** d3d11_batch_queries(D3d11Context* self) {
    return &self->batch->queries;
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
    give_batch(batch);
}

static const GUID* const k_command_list_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11CommandList)};
static const D3d11Class k_command_list_class = {"ID3D11CommandList", k_command_list_iids,
                                                ARRAY_COUNT(k_command_list_iids), command_list_destroy};

static HRESULT WINAPI context_finish_command_list(D3d11Context* self, BOOL restore, D3d11CommandList** out) {
    if (!self->deferred)
        return DXGI_ERROR_INVALID_CALL;
    D3d11Batch* batch = self->batch;
    HRESULT hr = list_close(self->list);
    D3d11CommandList* l = (D3d11CommandList*)d3d11_alloc_child(sizeof(D3d11CommandList),
                                                               &k_command_list_class, g_command_list_table);
    l->batch = batch;
    start_batch(self);
    if (!restore)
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
    d3d11_use(self, view->resource, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list_clear_render_target_view(self->list, view->target, color, 0, nullptr);
    d3d11_draw_state_unbound(self);
}

static void WINAPI context_clear_depth_stencil_view(D3d11Context* self, D3d11View* view, UINT flags,
                                                    FLOAT depth, UINT8 stencil) {
    if (!view)
        return;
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

static void WINAPI context_write_value_bottom_of_pipe(D3d11Context* self, void* destination, UINT value) {
    list_write_32bit_bottom_of_pipe_x(self->list, (u64)destination, value, 0, 0);
    d3d11_draw_state_unbound(self);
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
    CONSOLE_ENTRY(214, context_write_value_bottom_of_pipe),
    CONSOLE_ENTRY(215, context_copy_memory_to_memory),
    CONSOLE_ENTRY(216, context_fill_memory_with_value),
    CONSOLE_ENTRY(252, context_write_timestamp_to_memory),
};

static D3d11Context* new_context(bool deferred) {
    D3d11Context* c =
        (D3d11Context*)d3d11_alloc_child(sizeof(D3d11Context), &k_context_class, g_context_table);
    memcpy(c->functions, g_context_table, sizeof(c->functions));
    c->out_of_line = D3D11_OUT_OF_LINE_FAST_RESOURCES | D3D11_OUT_OF_LINE_FAST_SEMANTICS;
    c->deferred = deferred;
    c->draw = d3d11_draw_state_new();
    d3d11_draw_state_clear(c);
    return c;
}

HRESULT WINAPI d3d11_create_deferred_context(D3d11Device*, UINT, D3d11Context** out) {
    if (!out)
        return E_INVALIDARG;
    *out = new_context(true);
    start_batch(*out);
    return S_OK;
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
    D3d11Context* c = new_context(false);

    D3D12_COMMAND_QUEUE_DESC queue = {};
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HRESULT hr =
        console_create_command_queue(device->d3d12, &queue, __uuidof(ID3D12CommandQueue), (void**)&c->queue);
    if (SUCCEEDED(hr))
        hr = console_create_fence(device->d3d12, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                                  (void**)&c->fence);
    if (FAILED(hr))
        return hr;
    start_batch(c);
    g_d3d11_context = c;
    return S_OK;
}
