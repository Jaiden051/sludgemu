#pragma once

#include <windows.h>
#include <d3d11_2.h>

#include "hle/d3d11/d3d11_tables.h"
#include "hle/d3d12/command_list.h"
#include "hle/d3d12/d3d12_objects.h"

// Direct3D 11 of the first Xbox One system (d3d11_x.dll), on the console D3D12 layer (hle/d3d12): resources
// are its resources, over the title's memory, and the immediate context records into one of its command
// lists. Like there, objects start with a function table and public members title code reads directly, but
// the tables' order and the headers are other ones.

struct D3d11Class {
    const char* name;
    const GUID* const* iids; // interfaces the object answers to (IUnknown is implied)
    u32 iid_count;
    void (*destroy)(void* object); // optional
};

struct D3d11Object {
    void* const* function_table;
    volatile long ref_count;
    u32 reserved;
};
static_assert(sizeof(D3d11Object) == 0x10, "Direct3D 11 object header layout");

struct D3d11Device;

struct D3d11DeviceChild {
    D3d11Object object;
    D3d11Device* device;
    void* private_data;
};
static_assert(sizeof(D3d11DeviceChild) == 0x20, "Direct3D 11 device child layout");

// The version of the runtime the title was built for, set before the first table is built.
void d3d11_set_version(u32 version);
u32 d3d11_version();

#define D3D11_TABLE_MAX_ENTRIES 288

// Where the title's table has the entry `entry_names` has at `index`.
u32 d3d11_table_place(const char* const* entry_names, u32 count, u32 index);

// Builds a function table in the title's order: `impl`, the common entries of IUnknown and device children,
// and for all others a stub that logs its name and returns E_NOTIMPL. Tables live for the lifetime of the
// process.
void* const* d3d11_build_table(const char* interface_name, const char* const* entry_names, u32 count,
                               const ConsoleEntry* impl, u32 impl_count);
// A zeroed object of `size` bytes (public layout and state) with one reference.
void* d3d11_alloc(usize size, const D3d11Class* klass, void* const* table);
void* d3d11_alloc_child(usize size, const D3d11Class* klass, void* const* table);
HRESULT d3d11_query(void* object, REFIID iid, void** out);
void d3d11_add_ref(void* object);
void d3d11_release(void* object); // nullptr is fine

struct D3d11Device {
    D3d11Object object;
    u32 creation_flags;

    ConsoleDevice* d3d12;
};
extern D3d11Device* g_d3d11_device;

// --- resources (d3d11_resource.cpp) ------------------------------------------------------------------

// The descriptions have two members the desktop's don't: which part of the resource is in ESRAM.
struct D3d11BufferDesc {
    D3D11_BUFFER_DESC desktop;
    u32 esram_offset;
    u32 esram_bytes;
};
static_assert(sizeof(D3d11BufferDesc) == 0x20, "buffer description layout");
struct D3d11Texture2dDesc {
    D3D11_TEXTURE2D_DESC desktop;
    u32 esram_offset;
    u32 esram_bytes;
};
static_assert(sizeof(D3d11Texture2dDesc) == 0x34, "2D texture description layout");
struct D3d11Texture1dDesc {
    D3D11_TEXTURE1D_DESC desktop;
    u32 esram_offset;
    u32 esram_bytes;
};
static_assert(sizeof(D3d11Texture1dDesc) == 0x28, "1D texture description layout");
struct D3d11Texture3dDesc {
    D3D11_TEXTURE3D_DESC desktop;
    u32 esram_offset;
    u32 esram_bytes;
};
static_assert(sizeof(D3d11Texture3dDesc) == 0x2C, "3D texture description layout");

// Memory of a buffer. A dynamic one gets another block whenever the title discards its contents.
struct D3d11Block {
    D3d11Block* next;
    u8* memory;
    u32 size;
    u64 attributes; // what to free the memory with; 0: the block is reused
};

// The block a deferred context discarded a dynamic buffer for, good for the list it did so in.
struct D3d11Rename {
    u64 list; // D3d11Context::list_number
    u8* memory;
};
#define D3D11_CONTEXTS               64 // there can be at once
#define D3D11_SUBMISSION_INDEX_SHIFT 56

struct D3d11Resource {
    D3d11DeviceChild child;
    u64 descriptor[2]; // the hardware's buffer descriptor; title code offsets it and binds the result
    void* memory;      // dynamic resources: where the immediate context has them
    u64 reserved;
    // The console runtime's own state, whose bit 0 of 0x16C title code carries over from a texture to its
    // copy.
    u8 runtime_state[0x130];

    D3D11_RESOURCE_DIMENSION dimension;
    union {
        D3d11BufferDesc buffer;
        D3d11Texture1dDesc texture1d;
        D3d11Texture2dDesc texture2d;
        D3d11Texture3dDesc texture3d;
    };
    ConsoleResource* d3d12;        // textures
    u32 state;                     // textures: the D3D12_RESOURCE_STATES the immediate context left it in
    u32 views;                     // textures: what d3d11_texture_view knows one of its views by, plus one
    u64 writes_seen;               // textures: see d3d11_follow_gpu_writes
    struct X360Source* x360;       // textures over memory in an Xbox 360 layout: what they show
    D3d11Resource* float_10;       // textures with views in 10-bit floats: the twin those are of
    struct D3d11Float10* twin_of;  // such twins
    u32 use_hint;                  // textures: where a deferred context's list last had it among its own
    u64 owned_attributes;          // buffers whose memory the runtime allocated
    u64 submission;                // staging buffers: the last one that uses it, or D3D11_SUBMISSION_UNKNOWN
    D3d11Block* block;             // dynamic resources: that of `memory`
    u64 first_memory;              // dynamic buffers: where the descriptors of their views have them
    D3d11Rename* volatile renames; // dynamic buffers: by D3d11Context::index, null until one is needed
};
static_assert(offsetof(D3d11Resource, runtime_state) == 0x40, "Direct3D 11 resource layout");
#define D3D11_SUBMISSION_UNKNOWN (~0ull) // a deferred context's list uses it

// A view described in the hardware's own formats and swizzles.
struct D3d11HardwareViewDesc {
    u32 flags; // HARDWARE_VIEW_*
    u32 reserved0;
    u64 address;       // or the offset in the resource
    u32 data_format;   // the hardware's
    u32 number_format; // the hardware's, 0xFE.. for typeless
    u32 swizzle[4];
    u32 memory_type;
    u32 dimension;
    struct {
        u32 flags;
        u32 first_element;
        u32 element_count;
    } buffer;
    u32 reserved1[5];
};
static_assert(sizeof(D3d11HardwareViewDesc) == 0x50, "hardware view description layout");
#define HARDWARE_VIEW_SET_ADDRESS         0x1
#define HARDWARE_VIEW_DIMENSION_BUFFER    1
#define HARDWARE_VIEW_DIMENSION_TEXTURE1D 2

struct D3d11View {
    D3d11DeviceChild child;
    D3d11Resource* resource; // referenced
    u32 type;
    u32 reserved0;
    u64 descriptor[4]; // shader resource and unordered access views: the hardware's
    void* memory;
    u64 reserved1;

    D3D12_CPU_DESCRIPTOR_HANDLE target;           // render target and depth views: their console descriptor
    D3D12_CPU_DESCRIPTOR_HANDLE read_only_target; // depth views: one shaders can read the texture beside
    bool depth;
    bool read_only;     // depth views that write neither depth nor stencil
    DXGI_FORMAT format; // shader resource views of textures
    u32 slot;           // views shaders read or write textures through: their desktop view, plus one
};
static_assert(offsetof(D3d11View, target) == 0x60, "Direct3D 11 view layout");

// The descriptors shader resource and unordered access views have here. Title code copies them by value, so
// they name what they view by themselves:
// - buffers: the hardware's address, stride and record count, then the DXGI format of typed views and the
//   number of the view's append counter (0: none);
// - textures: 0, the channels each component is read from where the hardware has them,
// D3D11_TEXTURE_DESCRIPTOR
//   and a number d3d11_texture_view knows the view by. Title code changes the channels. They are good for as
//   long as the texture is there, whether or not the view is;
// - 1D textures in memory: the hardware's, whose address title code sets by itself.
#define D3D11_TEXTURE_DESCRIPTOR       0x5445585455524521ull
#define D3D11_DESCRIPTOR_ADDRESS_MASK  0xFFFFFFFFFFull // the bits above are the memory's type
#define D3D11_DESCRIPTOR_COUNTER_SHIFT 32

struct D3d11TextureView {
    D3d11Resource* resource;
    ID3D12Resource* written; // unordered access views: the desktop texture
    D3D12_CPU_DESCRIPTOR_HANDLE desktop;
};
// The format with the hardware's data and number formats, DXGI_FORMAT_UNKNOWN for those the desktop lacks.
DXGI_FORMAT d3d11_hardware_format(u32 data_format, u32 number_format);
// False for descriptors of anything but a view of a live texture.
bool d3d11_texture_view(const u64 descriptor[4], D3d11TextureView* out);
#define IMAGE_ADDRESS_MASK 0xFFFFFFFFFFull // image descriptors': in units of 256 bytes

// The same for translated programs.
struct D3d11TranslatedView {
    D3D12_CPU_DESCRIPTOR_HANDLE desktop[2]; // the view, and with its numbers read as unsigned normalized ones
    const u32* descriptor;                  // the hardware's
    u32 kind;                               // its shadow record's last dword
};
bool d3d11_translated_view(const u64 descriptor[4], D3d11TranslatedView* out);
// The most detailed mip shaders read through a shader resource view, from its next binding on.
void d3d11_set_view_min_lod(D3d11View* view, f32 min_lod);
// The console descriptor of a render target view of nothing, for gaps between bound targets.
D3D12_CPU_DESCRIPTOR_HANDLE d3d11_null_target();

// What GetDescriptor answers for the title to compose views from; opaque to it.
struct D3d11ResourceDescriptor {
    D3d11Resource* resource;
    u8 reserved[0x278];
};
static_assert(sizeof(D3d11ResourceDescriptor) == 0x280, "resource descriptor layout");

void d3d11_resource_init();
// Where work recorded next on `context` finds a buffer.
u64 d3d11_buffer_address(const struct D3d11Context* context, const D3d11Resource* buffer);
HRESULT WINAPI d3d11_map(struct D3d11Context* self, D3d11Resource* resource, UINT subresource, D3D11_MAP type,
                         UINT flags, D3D11_MAPPED_SUBRESOURCE* out);
void WINAPI d3d11_unmap(struct D3d11Context* self, D3d11Resource* resource, UINT subresource);
// How title code finds a dynamic texture in memory.
struct D3d11MappedLayout {
    u32 row_pitch;
    u32 size;
};
D3d11MappedLayout d3d11_mapped_layout(const D3D11_TEXTURE2D_DESC& desc);
// Gives back blocks the GPU is done with.
void d3d11_give_blocks(D3d11Block* first);
HRESULT WINAPI d3d11_create_buffer(D3d11Device* self, const D3d11BufferDesc* desc,
                                   const D3D11_SUBRESOURCE_DATA* data, D3d11Resource** out);
HRESULT WINAPI d3d11_create_placement_buffer(D3d11Device* self, const D3d11BufferDesc* desc, void* memory,
                                             D3d11Resource** out);
HRESULT WINAPI d3d11_create_texture_2d(D3d11Device* self, const D3d11Texture2dDesc* desc,
                                       const D3D11_SUBRESOURCE_DATA* data, D3d11Resource** out);
HRESULT WINAPI d3d11_create_texture_3d(D3d11Device* self, const D3d11Texture3dDesc* desc,
                                       const D3D11_SUBRESOURCE_DATA* data, D3d11Resource** out);
HRESULT WINAPI d3d11_create_placement_texture_1d(D3d11Device* self, const D3d11Texture1dDesc* desc,
                                                 u32 tile_mode, u32 pitch, void* memory, D3d11Resource** out);
HRESULT WINAPI d3d11_create_placement_texture_2d(D3d11Device* self, const D3d11Texture2dDesc* desc,
                                                 u32 tile_mode, u32 pitch, void* memory, D3d11Resource** out);
HRESULT WINAPI d3d11_create_placement_texture_3d(D3d11Device* self, const D3d11Texture3dDesc* desc,
                                                 u32 tile_mode, u32 pitch, void* memory, D3d11Resource** out);
// `planes`: where a render target's or depth buffer's samples are, then its metadata.
HRESULT WINAPI d3d11_create_placement_renderable_texture_2d(D3d11Device* self, const D3d11Texture2dDesc* desc,
                                                            u32 tile_mode, u32 pitch, void* const planes[4],
                                                            D3d11Resource** out);
HRESULT WINAPI d3d11_create_render_target_view(D3d11Device* self, D3d11Resource* resource,
                                               const D3D11_RENDER_TARGET_VIEW_DESC* desc, D3d11View** out);
HRESULT WINAPI d3d11_create_depth_stencil_view(D3d11Device* self, D3d11Resource* resource,
                                               const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, D3d11View** out);
HRESULT WINAPI d3d11_create_shader_resource_view(D3d11Device* self, D3d11Resource* resource,
                                                 const D3D11_SHADER_RESOURCE_VIEW_DESC* desc,
                                                 D3d11View** out);
HRESULT WINAPI d3d11_create_unordered_access_view(D3d11Device* self, D3d11Resource* resource,
                                                  const D3D11_UNORDERED_ACCESS_VIEW_DESC* desc,
                                                  D3d11View** out);
// Writes the hardware descriptor of a view into the title's memory, which offsets and binds it itself.
void WINAPI d3d11_compose_view(D3d11Device* self, const D3d11ResourceDescriptor* resource,
                               const D3d11HardwareViewDesc* desc, u64 out[4]);

// --- state objects and shaders (d3d11_state.cpp) -----------------------------------------------------

// The desktop's description, then what only this hardware has.
struct D3d11DepthStencilDesc {
    D3D11_DEPTH_STENCIL_DESC desktop;
    BOOL backface_enable;
    BOOL depth_bounds_enable;
    BOOL color_writes_on_depth_fail_enable;
    BOOL color_writes_on_depth_pass_disable;
    u8 stencil_read_mask_back;
    u8 stencil_write_mask_back;
    u8 stencil_test_ref_front;
    u8 stencil_test_ref_back;
    u8 stencil_op_ref_front;
    u8 stencil_op_ref_back;
};
static_assert(sizeof(D3d11DepthStencilDesc) == 0x4C, "depth stencil description layout");

struct D3d11State {
    D3d11DeviceChild child;
    u64 descriptor[2]; // samplers the title described with the hardware's descriptor: that one
    union {
        D3D11_BLEND_DESC1 blend;
        D3D11_RASTERIZER_DESC1 rasterizer;
        D3d11DepthStencilDesc depth_stencil;
        D3D11_SAMPLER_DESC sampler;
    };
    D3d11State* next_bias; // rasterizers: the same with other depth biases (d3d11_rasterizer_with_bias)
    u32 id;                // of all state objects, shaders and input layouts; from 1
};

enum D3d11SlotKind : u8 {
    D3D11_SLOT_CONSTANTS,
    D3D11_SLOT_VIEW,
    D3D11_SLOT_UNORDERED_VIEW,
    D3D11_SLOT_SAMPLER
};

// A register a shader declares.
struct D3d11ShaderSlot {
    D3d11SlotKind kind;
    u8 index;
    u8 dimension; // views: the D3D12_SRV_DIMENSION or D3D12_UAV_DIMENSION; 0 for raw and structured buffers
    bool counter; // structured buffers with an append counter
    bool comparison; // samplers
    u32 size;        // constant buffers: bytes; structured buffers: the stride
};

struct D3d11Shader {
    D3d11DeviceChild child;
    void* code; // its container
    usize size;
    u32 id;
    bool machine_code_only; // its container has no portable bytecode, or some that isn't
    u32 slot_count;
    D3d11ShaderSlot* slots;
    ConsoleContainerShader* machine_code; // opened, once it is translated (d3d11_machine_code)
};

struct D3d11InputLayout {
    D3d11DeviceChild child;
    D3D12_INPUT_ELEMENT_DESC elements[D3D11_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT];
    u32 count;
    u32 buffer_mask; // the vertex buffer slots they name
    u32 id;
};

struct D3d11Query {
    D3d11DeviceChild child;
    D3D11_QUERY_DESC desc;
    u32 index;               // occlusion queries: in the query heap
    volatile u64 submission; // the one that ends it (0: not submitted yet)
};

void d3d11_state_init();
HRESULT WINAPI d3d11_create_blend_state(D3d11Device* self, const D3D11_BLEND_DESC* desc, D3d11State** out);
HRESULT WINAPI d3d11_create_blend_state1(D3d11Device* self, const D3D11_BLEND_DESC1* desc, D3d11State** out);
HRESULT WINAPI d3d11_create_rasterizer_state(D3d11Device* self, const D3D11_RASTERIZER_DESC* desc,
                                             D3d11State** out);
HRESULT WINAPI d3d11_create_depth_stencil_state(D3d11Device* self, const D3d11DepthStencilDesc* desc,
                                                D3d11State** out);
HRESULT WINAPI d3d11_create_depth_stencil_state_x(D3d11Device* self, const D3d11DepthStencilDesc* desc,
                                                  D3d11State** out);
HRESULT WINAPI d3d11_create_sampler_state(D3d11Device* self, const D3D11_SAMPLER_DESC* desc,
                                          D3d11State** out);
HRESULT WINAPI d3d11_create_sampler_state_x(D3d11Device* self, const u64 desc[2], D3d11State** out);
HRESULT WINAPI d3d11_create_shader(D3d11Device* self, const void* code, SIZE_T size, void* linkage,
                                   D3d11Shader** out);
HRESULT WINAPI d3d11_create_input_layout(D3d11Device* self, const D3D11_INPUT_ELEMENT_DESC* elements,
                                         UINT count, const void* code, SIZE_T size, D3d11InputLayout** out);
HRESULT WINAPI d3d11_create_query(D3d11Device* self, const D3D11_QUERY_DESC* desc, D3d11Query** out);

// --- contexts (d3d11_context.cpp) --------------------------------------------------------------------

struct D3d11Context {
    D3d11DeviceChild child;
    u8 reserved2[0x20];
    // Where title code writes hardware commands itself while there is room. There never is: it calls the
    // table. Fast resources that don't ask whether to (see out_of_line) get some (see make_ce_space).
    u32* batch_at;
    u32* batch_end;
    u32* packets_at;
    u32* packets_low; // no room for a small packet from here on
    u32* packets_end;
    u8 reserved3[0x100];
    // Shader state title code sets without a call.
    u32 dirty_flags;
    u32 reserved0;
    u64 topology; // the hardware's number
    void* input_layout;
    void* vertex_shader;
    void* pixel_shader;
    u8 user_data[0x200];
    u8 out_of_line; // D3D11_OUT_OF_LINE_*
    u8 reserved1[0x3F];
    void* functions[ARRAY_COUNT(
        k_d3d11_context_entries)]; // the function table again: title code calls this one

    struct D3d11Batch* batch;         // recorded on
    struct D3d11Allocator* allocator; // the batch's, and maybe the next one's
    ConsoleCommandList* list;         // the batch's
    bool deferred;
    bool fast_semantics;         // bindings are addresses, and stay as they are when a buffer moves
    bool bundles;                // deferred contexts: its lists are draw bundles, and `list` is null
    u32 index;                   // among all contexts; the immediate one's is 0
    u64 list_number;             // deferred contexts: of the list being recorded, unique
    struct D3d11DrawState* draw; // what draws and dispatches use (d3d11_draw.cpp)

    // The immediate context's and DMA contexts' only:
    ConsoleCommandQueue* queue;
    ConsoleFence* fence; // follows submissions
    u64 submitted;       // the last one's number, with `index` above D3D11_SUBMISSION_INDEX_SHIFT
    bool waits;          // the queue waits for another context's work, and no submission follows yet
    UINT lz_error;       // DMA contexts: of the last decompression
};
static_assert(offsetof(D3d11Context, packets_at) == 0x50, "Direct3D 11 context layout");
static_assert(offsetof(D3d11Context, dirty_flags) == 0x168, "Direct3D 11 context layout");
static_assert(offsetof(D3d11Context, out_of_line) == 0x390, "Direct3D 11 context layout");
static_assert(offsetof(D3d11Context, functions) == 0x3D0, "Direct3D 11 context layout");

// Inlined setters call the function table instead of writing hardware commands.
#define D3D11_OUT_OF_LINE_FAST_RESOURCES 0x1
#define D3D11_OUT_OF_LINE_FAST_SEMANTICS 0x2

extern D3d11Context* g_d3d11_context; // the immediate one
HRESULT d3d11_context_init(D3d11Device* device);
HRESULT WINAPI d3d11_create_deferred_context(D3d11Device* self, UINT flags, D3d11Context** out);
HRESULT WINAPI d3d11_create_dma_context(D3d11Device* self, const void* desc, D3d11Context** out);
// Frees the command memory of deferred contexts' lists the GPU is done with.
void WINAPI d3d11_garbage_collect(D3d11Device* self, UINT flags);
// Hands what the immediate context recorded to the GPU. Returns the submission's number:
// d3d11_submission_done tells when the GPU is done with it.
u64 d3d11_submit(D3d11Context* context);
bool d3d11_submission_done(u64 submission);
void d3d11_submission_wait(u64 submission);
// Drops a texture's reference once work recorded so far is done.
void d3d11_retire(ConsoleResource* resource);
// Gives back a block once work recorded so far is done.
void d3d11_retire_block(D3d11Block* block);
// Has the texture in D3D12 state `state` for the work recorded next.
void d3d11_use(D3d11Context* context, D3d11Resource* texture, u32 state);

// Records that all later work waits for all earlier work and sees what it wrote.
void d3d11_full_barrier(D3d11Context* context);

// A block of a shader-visible descriptor heap.
struct D3d11DescriptorBlock {
    D3d11DescriptorBlock* next;
    ID3D12DescriptorHeap* heap;
    u32 first;
    u32 used;
    // Heaps of translated programs: the heap's descriptor shadow (shader/translate.h), and where the GPU has
    // it.
    u8* shadow;
    u64 shadow_address;
};
// The blocks taken for what the context is recording, the newest first.
D3d11DescriptorBlock** d3d11_batch_descriptors(D3d11Context* context);
// `query` ends in what the context is recording, which keeps it until that is submitted.
void d3d11_batch_end_query(D3d11Context* context, D3d11Query* query);
// The blocks to give back when what the context is recording is done.
D3d11Block** d3d11_batch_blocks(D3d11Context* context);

// `state` with other depth biases, which it keeps.
D3d11State* d3d11_rasterizer_with_bias(D3d11State* state, s32 depth_bias, f32 slope);

// --- draws and dispatches (d3d11_draw.cpp) -----------------------------------------------------------

extern const ConsoleEntry k_d3d11_draw_entries[];
extern const u32 k_d3d11_draw_entry_count;
void d3d11_draw_init();
// Puts `data` into a texture's subresource.
void d3d11_update_texture(D3d11Context* context, D3d11Resource* texture, u32 subresource, const void* data,
                          u32 row_pitch, u32 slice_pitch);
struct D3d11Bundle;
D3d11Bundle* d3d11_bundle_start(D3d11Context* context, bool keep);
void d3d11_bundle_run(D3d11Context* context, const D3d11Bundle* bundle);
void d3d11_bundle_free(D3d11Bundle* bundle);
// Shaders of a context write [address, address + bytes) from now on.
void d3d11_note_gpu_write(const D3d11Context* context, u64 address, u64 bytes);
// Work about to be recorded reads a texture: one over memory that shaders wrote since it was last read gets
// what they wrote.
void d3d11_follow_gpu_writes(D3d11Context* context, D3d11Resource* texture);

struct D3d11DrawState* d3d11_draw_state_new();
// Everything bound back to the default (ClearState).
void d3d11_draw_state_clear(D3d11Context* context);
// Moves what is bound of `buffer`, whose memory was at `from`, to where it is now.
void d3d11_buffer_moved(D3d11Context* context, const D3d11Resource* buffer, u64 from);
// Other work was recorded on the context's list: the next draw or dispatch binds everything again.
void d3d11_draw_state_unbound(D3d11Context* context);
// Gives back blocks the GPU is done with.
void d3d11_give_descriptors(D3d11DescriptorBlock* first);
bool d3d11_query_take(u32* index);
void d3d11_query_give(u32 index);
// Titles have the hardware write its running counts of the samples that passed the depth test, one per depth
// unit, and take the difference of two. From the first d3d11_write_sample_counts on, draws are counted.
void d3d11_write_sample_counts(D3d11Context* context, u64 address, u32 stride, u32 units);
// Before work recorded that isn't the title's drawing, and before the list ends or may be split.
void d3d11_pause_sample_count(D3d11Context* context);

// `format` and `swap` are the hardware's numbers.
void d3d11_set_index_buffer(D3d11Context* context, u32 format, u32 swap, u64 address);
// Sets a register of the graphics hardware by its number.
void d3d11_set_register(D3d11Context* context, u32 number, u32 value);
void d3d11_use_window_offset(D3d11Context* c, bool use);
// The desktop has no textures in 10-bit floats (CONSOLE_FORMAT_R10G10B10_7E3_A2_FLOAT). Views of a title's
// texture in them are of a twin with wider floats, which work recorded next has the texture's contents in
// after d3d11_float_10_use. What it writes there gets to the texture with d3d11_float_10_finish, which has to
// come before other work that may find the texture's memory. `replaces`: the work writes all of it.
struct D3d11Float10 {
    D3d11Resource* texture;             // the title's
    D3D12_CPU_DESCRIPTOR_HANDLE target; // render target view of the twin
    D3D12_CPU_DESCRIPTOR_HANDLE packed; // and of the texture, as integers
};
void d3d11_float_10_use(D3d11Context* c, D3d11Resource* twin, bool writes, bool replaces);
void d3d11_float_10_finish(D3d11Context* c);
void d3d11_set_rasterizer(D3d11Context* context, D3d11State* state);

// --- interfaces for the console's own software (d3d11_private.cpp) ------------------------------------

// Of the context, or with null of the device. Fails without logging for all other interfaces.
HRESULT d3d11_query_private(D3d11Context* context, REFIID iid, void** out);

// --- DXGI (d3d11_dxgi.cpp) ---------------------------------------------------------------------------

void d3d11_dxgi_init();
extern void* g_d3d11_dxgi_device;

struct D3d11PresentParameters {
    BOOL disable;
    BOOL use_previous_buffer;
    RECT source;
    POINT destination;
    f32 scale_vertical;
    f32 scale_horizontal;
    void* cookie;
    u32 flags;
};
static_assert(sizeof(D3d11PresentParameters) == 0x38, "present parameters layout");

struct D3d11SwapChain;
HRESULT WINAPI DXGIXPresentArray(UINT interval, UINT immediate_threshold, UINT flags, UINT count,
                                 D3d11SwapChain* const* swap_chains,
                                 const D3d11PresentParameters* parameters);
HRESULT WINAPI DXGIXGetFrameStatistics(UINT count, void* statistics);
HRESULT WINAPI DXGIXSetVLineNotification(UINT counter, UINT line, HANDLE event);
