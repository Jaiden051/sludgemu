// The color converters the console's Media Foundation has for Direct3D 11 titles, which play videos with
// them.

#include "hle/d3d11/d3d11_objects.h"

#include <stdlib.h>

#include "common/log.h"
#include "hle/kernel/overrides.h"

struct DECLSPEC_UUID("3B62E40A-3325-4CB4-86A1-BCA36D462EE6") IXboxColorConverter : IUnknown {
    virtual HRESULT WINAPI Transform(D3d11Context* context, D3d11Resource* source, UINT source_index,
                                     const RECT* source_rect, D3d11Resource* target, UINT target_index,
                                     const RECT* target_rect) = 0;
};

static u8 to_byte(s32 v) {
    v >>= 16;
    return (u8)(v < 0 ? 0 : v > 255 ? 255 : v);
}

// BT.709 as HD video has it, 16 to 235, to full range.
static void convert(const u8* source, u32 pitch, u32 width, u32 height, bool bgr, u8* out) {
    const u8* chroma = source + (usize)pitch * height;
    const u32 red = bgr ? 2 : 0;
    for (u32 y = 0; y < height; y++) {
        const u8* luma = source + (usize)pitch * y;
        const u8* uv = chroma + (usize)pitch * (y / 2);
        for (u32 x = 0; x < width; x++, out += 4) {
            s32 l = (luma[x] - 16) * 76309 + 32768;
            s32 u = uv[x & ~1u] - 128, v = uv[x | 1] - 128;
            out[red] = to_byte(l + v * 117489);
            out[1] = to_byte(l - u * 13975 - v * 34925);
            out[2 - red] = to_byte(l + u * 138438);
            out[3] = 255;
        }
    }
}

// shortcut: converts on the CPU, from what the title wrote to a dynamic texture, all of it to all of the
// target. To do on the GPU once a title converts textures the video hardware decoded to.
struct Nv12Converter final : IXboxColorConverter {
    volatile long refs = 1;
    u8* pixels = nullptr;
    usize capacity = 0;

    HRESULT WINAPI QueryInterface(REFIID iid, void** out) override {
        *out = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IXboxColorConverter))
            return E_NOINTERFACE;
        *out = this;
        AddRef();
        return S_OK;
    }
    ULONG WINAPI AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
    ULONG WINAPI Release() override {
        long left = InterlockedDecrement(&refs);
        if (!left) {
            free(pixels);
            delete this;
        }
        return (ULONG)left;
    }

    HRESULT WINAPI Transform(D3d11Context* context, D3d11Resource* source, UINT, const RECT* source_rect,
                             D3d11Resource* target, UINT target_index, const RECT* target_rect) override {
        if (!context || !source || !target)
            return E_INVALIDARG;
        const D3D11_TEXTURE2D_DESC& s = source->texture2d.desktop;
        const D3D11_TEXTURE2D_DESC& t = target->texture2d.desktop;
        bool bgr = t.Format == DXGI_FORMAT_B8G8R8A8_UNORM || t.Format == DXGI_FORMAT_B8G8R8X8_UNORM;
        if (!source->block || s.Format != DXGI_FORMAT_NV12 || s.Width != t.Width || s.Height != t.Height ||
            (!bgr && t.Format != DXGI_FORMAT_R8G8B8A8_UNORM) || source_rect || target_rect) {
            LOG_W_ONCE("d3d11", "converting video of format %d to format %d this way isn't supported",
                       s.Format, t.Format);
            return E_NOTIMPL;
        }
        usize size = (usize)s.Width * s.Height * 4;
        if (size > capacity) {
            free(pixels);
            pixels = (u8*)malloc(size);
            capacity = pixels ? size : 0;
            if (!pixels)
                return E_OUTOFMEMORY;
        }
        convert((const u8*)source->memory, d3d11_mapped_layout(s).row_pitch, s.Width, s.Height, bgr, pixels);
        d3d11_update_texture(context, target, target_index, pixels, s.Width * 4, 0);
        return S_OK;
    }
};

static HRESULT WINAPI hk_MFCreateNV12ToRGB32ConverterX(D3d11Device*, void*, IXboxColorConverter** out) {
    if (!out)
        return E_POINTER;
    *out = new Nv12Converter;
    return S_OK;
}

const HleExport g_media_overrides[] = {
    HLE_EXPORT_AS(hk_MFCreateNV12ToRGB32ConverterX, "MFCreateNV12ToRGB32ConverterX"),
};
const u32 g_media_override_count = ARRAY_COUNT(g_media_overrides);
