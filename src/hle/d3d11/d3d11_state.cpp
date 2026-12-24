// Direct3D 11 state objects, shaders, input layouts and queries: each keeps what it was created from, for the
// immediate context to make pipelines of.

#include "hle/d3d11/d3d11_objects.h"

#include <stdlib.h>
#include <string.h>

#include "common/log.h"
#include "shader/console_container.h"

static void* const* g_state_table;
static void* const* g_depth_stencil_table;
static void* const* g_sampler_table;
static void* const* g_child_table;
static void* const* g_query_table;

static const GUID* const k_blend_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11BlendState),
                                           &__uuidof(ID3D11BlendState1)};
static const GUID* const k_rasterizer_iids[] = {
    &__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11RasterizerState), &__uuidof(ID3D11RasterizerState1)};
static const GUID* const k_depth_stencil_iids[] = {&__uuidof(ID3D11DeviceChild),
                                                   &__uuidof(ID3D11DepthStencilState)};
static const GUID* const k_sampler_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11SamplerState)};
static const GUID* const k_query_iids[] = {&__uuidof(ID3D11DeviceChild), &__uuidof(ID3D11Asynchronous),
                                           &__uuidof(ID3D11Query), &__uuidof(ID3D11Predicate)};
static const GUID* const k_child_iids[] = {&__uuidof(ID3D11DeviceChild)};
static const D3d11Class k_blend_class = {"ID3D11BlendState", k_blend_iids, ARRAY_COUNT(k_blend_iids),
                                         nullptr};

static void rasterizer_destroy(void* object) {
    d3d11_release(((D3d11State*)object)->next_bias);
}
static const D3d11Class k_rasterizer_class = {"ID3D11RasterizerState", k_rasterizer_iids,
                                              ARRAY_COUNT(k_rasterizer_iids), rasterizer_destroy};
static const D3d11Class k_depth_stencil_class = {"ID3D11DepthStencilState", k_depth_stencil_iids,
                                                 ARRAY_COUNT(k_depth_stencil_iids), nullptr};
static const D3d11Class k_sampler_class = {"ID3D11SamplerState", k_sampler_iids, ARRAY_COUNT(k_sampler_iids),
                                           nullptr};

static bool is_occlusion(const D3D11_QUERY_DESC& d) {
    return d.Query == D3D11_QUERY_OCCLUSION || d.Query == D3D11_QUERY_OCCLUSION_PREDICATE;
}

static void query_destroy(void* object) {
    if (is_occlusion(((D3d11Query*)object)->desc))
        d3d11_query_give(((D3d11Query*)object)->index);
}
static const D3d11Class k_query_class = {"ID3D11Query", k_query_iids, ARRAY_COUNT(k_query_iids),
                                         query_destroy};

static volatile long g_last_id;

static u32 next_id() {
    return (u32)InterlockedIncrement(&g_last_id);
}

static void shader_destroy(void* object) {
    D3d11Shader* s = (D3d11Shader*)object;
    free(s->code);
    free(s->slots);
    if (s->machine_code)
        console_container_close(s->machine_code);
    free(s->machine_code);
}
static const D3d11Class k_shader_class = {"ID3D11Shader", k_child_iids, ARRAY_COUNT(k_child_iids),
                                          shader_destroy};

static void input_layout_destroy(void* object) {
    D3d11InputLayout* l = (D3d11InputLayout*)object;
    for (u32 i = 0; i < l->count; i++)
        free((void*)l->elements[i].SemanticName);
}
static const D3d11Class k_input_layout_class = {"ID3D11InputLayout", k_child_iids, ARRAY_COUNT(k_child_iids),
                                                input_layout_destroy};

// --- state objects -----------------------------------------------------------------------------------

static D3d11State* new_state(const D3d11Class* klass, void* const* table) {
    D3d11State* s = (D3d11State*)d3d11_alloc_child(sizeof(D3d11State), klass, table);
    s->id = next_id();
    return s;
}

HRESULT WINAPI d3d11_create_blend_state1(D3d11Device*, const D3D11_BLEND_DESC1* desc, D3d11State** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11State* s = new_state(&k_blend_class, g_state_table);
    s->blend = *desc;
    *out = s;
    return S_OK;
}

HRESULT WINAPI d3d11_create_blend_state(D3d11Device* self, const D3D11_BLEND_DESC* desc, D3d11State** out) {
    if (!desc)
        return E_INVALIDARG;
    D3D11_BLEND_DESC1 d = {};
    d.AlphaToCoverageEnable = desc->AlphaToCoverageEnable;
    d.IndependentBlendEnable = desc->IndependentBlendEnable;
    for (u32 i = 0; i < ARRAY_COUNT(d.RenderTarget); i++) {
        const D3D11_RENDER_TARGET_BLEND_DESC& t = desc->RenderTarget[i];
        d.RenderTarget[i] = {t.BlendEnable,       FALSE,
                             t.SrcBlend,          t.DestBlend,
                             t.BlendOp,           t.SrcBlendAlpha,
                             t.DestBlendAlpha,    t.BlendOpAlpha,
                             D3D11_LOGIC_OP_NOOP, t.RenderTargetWriteMask};
    }
    return d3d11_create_blend_state1(self, &d, out);
}

HRESULT WINAPI d3d11_create_rasterizer_state(D3d11Device*, const D3D11_RASTERIZER_DESC* desc,
                                             D3d11State** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11State* s = new_state(&k_rasterizer_class, g_state_table);
    memcpy(&s->rasterizer, desc, sizeof(*desc)); // the newer description's first members
    *out = s;
    return S_OK;
}

D3d11State* d3d11_rasterizer_with_bias(D3d11State* state, s32 depth_bias, f32 slope) {
    if (!state)
        return nullptr;
    D3d11State** place = &state;
    for (; *place; place = &(*place)->next_bias) {
        const D3D11_RASTERIZER_DESC1& d = (*place)->rasterizer;
        if (d.DepthBias == depth_bias && d.SlopeScaledDepthBias == slope)
            return *place;
    }
    D3d11State* s = new_state(&k_rasterizer_class, g_state_table);
    s->rasterizer = state->rasterizer;
    s->rasterizer.DepthBias = depth_bias;
    s->rasterizer.SlopeScaledDepthBias = slope;
    *place = s;
    return s;
}

HRESULT WINAPI d3d11_create_depth_stencil_state_x(D3d11Device*, const D3d11DepthStencilDesc* desc,
                                                  D3d11State** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11State* s = new_state(&k_depth_stencil_class, g_depth_stencil_table);
    s->depth_stencil = *desc;
    *out = s;
    return S_OK;
}

// Descriptions of the desktop's kind leave out the back face's own masks: they are the same for both faces.
HRESULT WINAPI d3d11_create_depth_stencil_state(D3d11Device* self, const D3d11DepthStencilDesc* desc,
                                                D3d11State** out) {
    if (!desc)
        return E_INVALIDARG;
    D3d11DepthStencilDesc d = {};
    d.desktop = desc->desktop;
    d.backface_enable = TRUE;
    d.stencil_read_mask_back = desc->desktop.StencilReadMask;
    d.stencil_write_mask_back = desc->desktop.StencilWriteMask;
    return d3d11_create_depth_stencil_state_x(self, &d, out);
}

static void WINAPI depth_stencil_get_desc(D3d11State* self, D3d11DepthStencilDesc* out) {
    *out = self->depth_stencil;
}

static const ConsoleEntry k_depth_stencil_impl[] = {
    CONSOLE_ENTRY(8, depth_stencil_get_desc),
    CONSOLE_ENTRY(9, depth_stencil_get_desc),
};

// In the hardware's format, as CreateSamplerStateX takes it.
static void WINAPI sampler_get_desc_x(D3d11State* self, u64 out[2]) {
    memcpy(out, self->descriptor, sizeof(self->descriptor));
}

static const ConsoleEntry k_sampler_impl[] = {
    CONSOLE_ENTRY(9, sampler_get_desc_x),
};

HRESULT WINAPI d3d11_create_sampler_state_x(D3d11Device*, const u64 desc[2], D3d11State** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11State* s = new_state(&k_sampler_class, g_sampler_table);
    memcpy(s->descriptor, desc, sizeof(s->descriptor));
    *out = s;
    return S_OK;
}

HRESULT WINAPI d3d11_create_sampler_state(D3d11Device*, const D3D11_SAMPLER_DESC* desc, D3d11State** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    // As the hardware's descriptor: titles take it from the object, and bindings hold only that.
    static const u8 k_clamps[] = {0, 0, 1, 2, 6, 3}; // by D3D11_TEXTURE_ADDRESS_MODE
    auto clamp = [](u32 mode) { return (u64)(mode < ARRAY_COUNT(k_clamps) ? k_clamps[mode] : 0); };
    auto lod = [](f32 v) { return (u64)(v <= 0.0f ? 0.0f : v >= 15.99f ? 4095.0f : v * 256.0f); };
    u32 filter = desc->Filter;
    bool anisotropic = (filter & 0x55) == D3D11_FILTER_ANISOTROPIC;
    u64 ratio = 0;
    while (anisotropic && ratio < 4 && 2u << ratio <= desc->MaxAnisotropy)
        ratio++;
    u64 mag = (filter & 0x4 ? 1 : 0) + (anisotropic ? 2 : 0);
    u64 min = (filter & 0x10 ? 1 : 0) + (anisotropic ? 2 : 0);
    u64 border = desc->BorderColor[0] > 0.5f ? 2 : desc->BorderColor[3] > 0.5f ? 1 : 0;
    D3d11State* s = new_state(&k_sampler_class, g_sampler_table);
    s->sampler = *desc;
    s->descriptor[0] = clamp(desc->AddressU) | clamp(desc->AddressV) << 3 | clamp(desc->AddressW) << 6 |
                       ratio << 9 | (u64)((desc->ComparisonFunc - 1) & 7) << 12 |
                       (u64)((filter >> 7) >= 2 ? (filter >> 7) - 1 : 0) << 29 | lod(desc->MinLOD) << 32 |
                       lod(desc->MaxLOD) << 44;
    s->descriptor[1] = ((u32)(s32)(desc->MipLODBias * 256.0f) & 0x3FFF) | mag << 20 | min << 22 |
                       (u64)(filter & 1 ? 2 : 1) << 26 | border << 62;
    *out = s;
    return S_OK;
}

// --- shaders, input layouts and queries --------------------------------------------------------------

// Tokens of the shader bytecode (d3d12TokenizedProgramFormat.hpp).
#define TOKEN_OPCODE(t)           ((t) & 0x7FF)
#define TOKEN_LENGTH(t)           ((t) >> 24 & 0x7F)
#define TOKEN_DIMENSION(t)        ((t) >> 11 & 0x1F)
#define TOKEN_CUSTOM_DATA         53
#define TOKEN_RETURN              62
#define TOKEN_DCL_RESOURCE        88
#define TOKEN_DCL_CONSTANT_BUFFER 89
#define TOKEN_DCL_SAMPLER         90
#define TOKEN_DCL_UAV_TYPED       156
#define TOKEN_DCL_UAV_RAW         157
#define TOKEN_DCL_UAV_STRUCTURED  158
#define TOKEN_DCL_RESOURCE_RAW    161
#define TOKEN_DCL_RESOURCE_STRUCT 162
#define TOKEN_ATOMIC_ALLOC        178
#define TOKEN_ATOMIC_CONSUME      179
#define TOKEN_FIRST_CONSOLE 235 // of the console compiler's own opcodes, which the desktop runtime aborts on
#define TOKEN_SAMPLER_COMPARISON 1

// The registers the shader in container `code` declares.
static void read_slots(D3d11Shader* s) {
    // By the bytecode's resource dimension, from buffers to cube arrays; those the desktop's views have.
    static const u8 k_srv[] = {0, 1, 2, 4, 6, 8, 9, 3, 5, 7, 10};
    static const u8 k_uav[] = {0, 1, 2, 4, 6, 8, 0, 3, 5, 7, 0};
    const u32* file = (const u32*)s->code;
    usize words = s->size / 4;
    if (words < 8 || memcmp(file, "DXBC", 4) != 0)
        return;
    const u32* tokens = nullptr;
    usize count = 0;
    for (u32 i = 0; i < file[7] && 8 + i < words; i++) {
        usize at = file[8 + i] / 4;
        if (at + 4 <= words && (!memcmp(&file[at], "SHEX", 4) || !memcmp(&file[at], "SHDR", 4))) {
            tokens = &file[at + 2];
            count = words - at - 2 < tokens[1] ? words - at - 2 : tokens[1];
        }
    }
    u32 capacity = 0;
    bool returns = false, console_code = false;
    for (usize i = 2; i < count;) {
        u32 t = tokens[i];
        returns |= TOKEN_OPCODE(t) == TOKEN_RETURN;
        console_code |= TOKEN_OPCODE(t) >= TOKEN_FIRST_CONSOLE;
        u32 length = TOKEN_OPCODE(t) != TOKEN_CUSTOM_DATA ? TOKEN_LENGTH(t)
                     : i + 1 < count                      ? tokens[i + 1]
                                                          : 0;
        if (!length || i + length > count)
            break;
        const u32* d = &tokens[i];
        i += length;
        D3d11ShaderSlot slot = {};
        switch (TOKEN_OPCODE(t)) {
        case TOKEN_DCL_CONSTANT_BUFFER:
            slot.kind = D3D11_SLOT_CONSTANTS;
            slot.size = length > 3 ? d[3] * 16 : 0;
            break;
        case TOKEN_DCL_SAMPLER:
            slot.kind = D3D11_SLOT_SAMPLER;
            slot.comparison = (TOKEN_DIMENSION(t) & 0xF) == TOKEN_SAMPLER_COMPARISON;
            break;
        case TOKEN_DCL_RESOURCE:
            slot.kind = D3D11_SLOT_VIEW;
            slot.dimension = TOKEN_DIMENSION(t) < ARRAY_COUNT(k_srv) ? k_srv[TOKEN_DIMENSION(t)] : 0;
            break;
        case TOKEN_DCL_RESOURCE_STRUCT:
            slot.size = length > 3 ? d[3] : 0;
            [[fallthrough]];
        case TOKEN_DCL_RESOURCE_RAW:
            slot.kind = D3D11_SLOT_VIEW;
            break;
        case TOKEN_DCL_UAV_TYPED:
            slot.kind = D3D11_SLOT_UNORDERED_VIEW;
            slot.dimension = TOKEN_DIMENSION(t) < ARRAY_COUNT(k_uav) ? k_uav[TOKEN_DIMENSION(t)] : 0;
            break;
        case TOKEN_DCL_UAV_STRUCTURED:
            slot.size = length > 3 ? d[3] : 0;
            [[fallthrough]];
        case TOKEN_DCL_UAV_RAW:
            slot.kind = D3D11_SLOT_UNORDERED_VIEW;
            break;
        case TOKEN_ATOMIC_ALLOC:
        case TOKEN_ATOMIC_CONSUME:
            // Only these tell that a buffer has a counter: its declaration's flag is about the order of what
            // is appended. The register is the last token.
            for (u32 k = 0; k < s->slot_count; k++)
                if (s->slots[k].kind == D3D11_SLOT_UNORDERED_VIEW && s->slots[k].index == d[length - 1])
                    s->slots[k].counter = true;
            continue;
        default:
            continue;
        }
        if (length < 3)
            continue;
        slot.index = (u8)d[2];
        if (s->slot_count == capacity) {
            capacity = capacity ? capacity * 2 : 16;
            s->slots = (D3d11ShaderSlot*)realloc(s->slots, capacity * sizeof(D3d11ShaderSlot));
            if (!s->slots)
                FATAL("out of memory creating a shader");
        }
        s->slots[s->slot_count++] = slot;
    }
    s->machine_code_only = tokens && (!returns || console_code);
}

HRESULT WINAPI d3d11_create_shader(D3d11Device*, const void* code, SIZE_T size, void*, D3d11Shader** out) {
    if (!code || !size)
        return E_INVALIDARG;
    if (!out) // only validates the shader
        return S_FALSE;
    D3d11Shader* s = (D3d11Shader*)d3d11_alloc_child(sizeof(D3d11Shader), &k_shader_class, g_child_table);
    s->code = malloc(size);
    if (!s->code)
        FATAL("out of memory creating a shader of %zu bytes", size);
    memcpy(s->code, code, size);
    s->size = size;
    s->id = next_id();
    read_slots(s);
    *out = s;
    return S_OK;
}

HRESULT WINAPI d3d11_create_input_layout(D3d11Device*, const D3D11_INPUT_ELEMENT_DESC* elements, UINT count,
                                         const void*, SIZE_T, D3d11InputLayout** out) {
    if ((count && !elements) || count > D3D11_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT || !out)
        return E_INVALIDARG;
    D3d11InputLayout* l =
        (D3d11InputLayout*)d3d11_alloc_child(sizeof(D3d11InputLayout), &k_input_layout_class, g_child_table);
    for (u32 i = 0; i < count; i++) {
        const D3D11_INPUT_ELEMENT_DESC& e = elements[i];
        l->elements[i] = {_strdup(e.SemanticName),
                          e.SemanticIndex,
                          e.Format,
                          e.InputSlot,
                          e.AlignedByteOffset,
                          (D3D12_INPUT_CLASSIFICATION)e.InputSlotClass,
                          e.InstanceDataStepRate};
        l->buffer_mask |= 1u << (e.InputSlot % D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT);
    }
    l->count = count;
    l->id = next_id();
    *out = l;
    return S_OK;
}

HRESULT WINAPI d3d11_create_query(D3d11Device*, const D3D11_QUERY_DESC* desc, D3d11Query** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11Query* q = (D3d11Query*)d3d11_alloc_child(sizeof(D3d11Query), &k_query_class, g_query_table);
    if (is_occlusion(*desc) && !d3d11_query_take(&q->index)) {
        d3d11_release(q);
        return E_OUTOFMEMORY;
    }
    q->desc = *desc;
    *out = q;
    return S_OK;
}

void d3d11_state_init() {
    g_state_table = d3d11_build_table("ID3D11State", k_d3d11_state_entries,
                                      ARRAY_COUNT(k_d3d11_state_entries), nullptr, 0);
    g_depth_stencil_table = d3d11_build_table("ID3D11DepthStencilState", k_d3d11_state_entries,
                                              ARRAY_COUNT(k_d3d11_state_entries), k_depth_stencil_impl,
                                              ARRAY_COUNT(k_depth_stencil_impl));
    g_sampler_table =
        d3d11_build_table("ID3D11SamplerState", k_d3d11_state_entries, ARRAY_COUNT(k_d3d11_state_entries),
                          k_sampler_impl, ARRAY_COUNT(k_sampler_impl));
    g_child_table = d3d11_build_table("ID3D11DeviceChild", k_d3d11_shader_entries,
                                      ARRAY_COUNT(k_d3d11_shader_entries), nullptr, 0);
    g_query_table = d3d11_build_table("ID3D11Query", k_d3d11_query_entries,
                                      ARRAY_COUNT(k_d3d11_query_entries), nullptr, 0);
}
