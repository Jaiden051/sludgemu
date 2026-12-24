#include "gpu/x360_texture.h"

#include "common/log.h"
#include "shaders/untile_x360_cs.h"

#define TILE_ELEMENTS 32
#define SURFACE_ALIGN 4096
#define LINEAR_ALIGN  256 // bytes of a row

static u32 min(u32 a, u32 b) {
    return a < b ? a : b;
}

static u32 max(u32 a, u32 b) {
    return a > b ? a : b;
}

static u32 log2_ceil_of(u32 v) {
    u32 n = 0;
    while (1u << n < v)
        n++;
    return n;
}

X360Mip x360_mip(const X360Texture& t, u32 mip) {
    u32 log2_width = log2_ceil_of(t.width), log2_height = log2_ceil_of(t.height);
    u32 log2_size = min(log2_width, log2_height);
    u32 first_packed = !t.packed_mips ? ~0u : log2_size > 4 ? log2_size - 4 : 0;
    X360Mip m = {};
    m.address = t.memory;
    // Mips past the first are those of the next larger power of two, one after another, each with its slices.
    for (u32 i = mip ? 1 : 0;; i++) {
        u32 width = i ? max(1u << log2_width >> i, 1u) : max(t.pitch, t.width);
        u32 height = i ? max(1u << log2_height >> i, 1u) : t.height;
        if (i == 1)
            m.address = t.mip_memory;
        u32 pitch_align =
            t.tiled ? TILE_ELEMENTS : max((u32)LINEAR_ALIGN >> t.element_shift, (u32)TILE_ELEMENTS);
        m.pitch = ALIGN_UP((width + t.block - 1) / t.block, pitch_align);
        u32 rows = ALIGN_UP((height + t.block - 1) / t.block, TILE_ELEMENTS);
        m.slice_bytes = ALIGN_UP(m.pitch * rows << t.element_shift, SURFACE_ALIGN);
        if (i == mip || i >= first_packed)
            break;
        m.address += (u64)m.slice_bytes * t.slices;
    }
    if (mip >= first_packed) {
        // Next to each other from 16 texels on along the shorter side, the last ones along the longer.
        u32 n = mip - first_packed;
        bool wide = log2_width > log2_height;
        u32 at = n < 3 ? 16u >> n : 1u << ((wide ? log2_width : log2_height) - first_packed) >> (n - 2);
        ((n < 3) == wide ? m.y : m.x) = at / t.block;
    }
    m.width = (max(t.width >> mip, 1u) + t.block - 1) / t.block;
    m.height = (max(t.height >> mip, 1u) + t.block - 1) / t.block;
    return m;
}

// Params in the shader.
struct UntileX360Params {
    u32 row_pitch;
    u32 units; // dwords a row has
    u32 height;
    u32 element_shift;
    u32 pitch;
    u32 x, y;
    u32 swap;
    u32 tiled;
};

static ID3D12RootSignature* g_signature;

static ID3D12PipelineState* make_pipeline() {
    ID3D12Device13* device = gpu_device();
    ID3D12PipelineState* pipeline = nullptr;
    HRESULT hr = device->CreateRootSignature(0, k_untile_x360_cs, sizeof(k_untile_x360_cs),
                                             IID_PPV_ARGS(&g_signature));
    if (SUCCEEDED(hr)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = g_signature;
        d.CS = {k_untile_x360_cs, sizeof(k_untile_x360_cs)};
        hr = device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pipeline));
    }
    if (FAILED(hr) && !gpu_device_lost(hr))
        LOG_E("gpu", "cannot make the Xbox 360 texture pipeline (0x%08lx); such textures get no contents",
              (unsigned long)hr);
    return pipeline;
}

bool gpu_untile_x360(ID3D12GraphicsCommandList* list, u64 source, const X360Texture& t, const X360Mip& m,
                     u64 destination, u32 row_pitch) {
    static ID3D12PipelineState* s_pipeline = make_pipeline();
    if (!s_pipeline)
        return false;
    UntileX360Params p = {row_pitch, ((m.width << t.element_shift) + 3) / 4,
                          m.height,  t.element_shift,
                          m.pitch,   m.x,
                          m.y,       t.swap,
                          t.tiled};
    list->SetComputeRootSignature(g_signature);
    list->SetPipelineState(s_pipeline);
    list->SetComputeRoot32BitConstants(0, sizeof(p) / 4, &p, 0);
    list->SetComputeRootShaderResourceView(1, source);
    list->SetComputeRootUnorderedAccessView(2, destination);
    list->Dispatch((p.units + 7) / 8, (p.height + 7) / 8, 1);
    return true;
}
