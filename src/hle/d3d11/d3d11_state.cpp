// Direct3D 11 state objects, shaders, input layouts and queries: each keeps what it was created from, for the
// immediate context to make pipelines of.

#include "hle/d3d11/d3d11_objects.h"

#include <stdlib.h>
#include <string.h>

#include "common/log.h"

static void* const* g_state_table;
static void* const* g_depth_stencil_table;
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
static const D3d11Class k_rasterizer_class = {"ID3D11RasterizerState", k_rasterizer_iids,
                                              ARRAY_COUNT(k_rasterizer_iids), nullptr};
static const D3d11Class k_depth_stencil_class = {"ID3D11DepthStencilState", k_depth_stencil_iids,
                                                 ARRAY_COUNT(k_depth_stencil_iids), nullptr};
static const D3d11Class k_sampler_class = {"ID3D11SamplerState", k_sampler_iids, ARRAY_COUNT(k_sampler_iids),
                                           nullptr};
static const D3d11Class k_query_class = {"ID3D11Query", k_query_iids, ARRAY_COUNT(k_query_iids), nullptr};

static void shader_destroy(void* object) {
    free(((D3d11Shader*)object)->code);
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
    return (D3d11State*)d3d11_alloc_child(sizeof(D3d11State), klass, table);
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

HRESULT WINAPI d3d11_create_sampler_state_x(D3d11Device*, const u64 desc[2], D3d11State** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11State* s = new_state(&k_sampler_class, g_state_table);
    memcpy(s->descriptor, desc, sizeof(s->descriptor));
    *out = s;
    return S_OK;
}

HRESULT WINAPI d3d11_create_sampler_state(D3d11Device*, const D3D11_SAMPLER_DESC* desc, D3d11State** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11State* s = new_state(&k_sampler_class, g_state_table);
    s->sampler = *desc;
    *out = s;
    return S_OK;
}

// --- shaders, input layouts and queries --------------------------------------------------------------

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
    }
    l->count = count;
    *out = l;
    return S_OK;
}

HRESULT WINAPI d3d11_create_query(D3d11Device*, const D3D11_QUERY_DESC* desc, D3d11Query** out) {
    if (!desc || !out)
        return E_INVALIDARG;
    D3d11Query* q = (D3d11Query*)d3d11_alloc_child(sizeof(D3d11Query), &k_query_class, g_query_table);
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
    g_child_table = d3d11_build_table("ID3D11DeviceChild", k_d3d11_shader_entries,
                                      ARRAY_COUNT(k_d3d11_shader_entries), nullptr, 0);
    g_query_table = d3d11_build_table("ID3D11Query", k_d3d11_query_entries,
                                      ARRAY_COUNT(k_d3d11_query_entries), nullptr, 0);
}
