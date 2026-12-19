// Achievement artwork for the overlay's icon atlas and the launcher's thumbnails. The files are
// the ones openxbl_http.cpp cached, so decoding is local: no network and no title involvement.

#include "hle/xgameruntime/achievement_art.h"

#include <windows.h>
#include <io.h>
#include <objbase.h>
#include <stdio.h>
#include <wincodec.h>
#include <vector>

#include "hle/xgameruntime/openxbl.h"

namespace {
// A corrupt header must not make WIC allocate an arbitrary bitmap. Icons are far smaller.
constexpr u32 kMaxDimension = 4096;

template <typename T>
void release(T*& object) {
    if (object) {
        object->Release();
        object = nullptr;
    }
}

// WIC works in either apartment. A title thread may already have initialized one (STA is common),
// so enter only when the thread has none, and leave only the initialization this call made.
struct Apartment {
    bool owned = false;

    bool enter() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (hr == RPC_E_CHANGED_MODE)
            return true; // Already STA on this thread: WIC is usable as is.
        owned = SUCCEEDED(hr);
        return owned;
    }

    ~Apartment() {
        if (owned)
            CoUninitialize();
    }
};

// The largest centered rectangle of the source with the destination's aspect ratio.
WICRect crop_rect(u32 sw, u32 sh, u32 width, u32 height) {
    u64 cw = sw, ch = sh;
    if ((u64)sw * height > (u64)sh * width) {
        cw = (u64)sh * width / height;
        if (!cw)
            cw = 1;
    } else {
        ch = (u64)sw * height / width;
        if (!ch)
            ch = 1;
    }
    return WICRect{(INT)((sw - cw) / 2), (INT)((sh - ch) / 2), (INT)cw, (INT)ch};
}
} // namespace

bool achievement_pixels(const wchar_t* path, u8* rgba, u32 width, u32 height, u32 stride) {
    if (!path || !*path || !rgba || !width || !height || width > kMaxDimension || height > kMaxDimension)
        return false;
    // CopyPixels takes a 32-bit buffer size, and every row must hold one RGBA pixel per column.
    if ((u64)stride < (u64)width * 4 || (u64)stride * height > 0xFFFFFFFFu)
        return false;

    // Cached icons have an .img name, so the WIC decoder cannot be picked by extension. Sniff the
    // two formats the cache writes (JPEG, PNG) and decode from memory.
    std::vector<u8> bytes;
    FILE* file = _wfopen(path, L"rb");
    if (!file)
        return false;
    auto size = _filelengthi64(_fileno(file));
    bool read = size >= 8 && (u64)size <= openxbl_icon_limit;
    if (read) {
        bytes.resize((usize)size);
        read = fread(bytes.data(), 1, bytes.size(), file) == bytes.size();
    }
    fclose(file);
    if (!read)
        return false;
    bool jpeg = bytes[0] == 0xFF && bytes[1] == 0xD8 && bytes[2] == 0xFF;
    bool png = bytes[0] == 0x89 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G' &&
               bytes[4] == '\r' && bytes[5] == '\n' && bytes[6] == 0x1A && bytes[7] == '\n';
    if (!jpeg && !png)
        return false;

    Apartment apartment;
    if (!apartment.enter())
        return false;

    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    IWICBitmapClipper* clipper = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    bool decoded = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->CreateStream(&stream)) &&
        SUCCEEDED(stream->InitializeFromMemory(bytes.data(), (DWORD)bytes.size())) &&
        SUCCEEDED(factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
        UINT sw = 0, sh = 0;
        if (SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&sw, &sh)) && sw && sh &&
            sw <= kMaxDimension && sh <= kMaxDimension) {
            // The scaler can change pixel format. Request RGBA at the end of the pipeline.
            WICRect crop = crop_rect(sw, sh, width, height);
            if (SUCCEEDED(factory->CreateBitmapClipper(&clipper)) &&
                SUCCEEDED(clipper->Initialize(frame, &crop)) && SUCCEEDED(factory->CreateBitmapScaler(&scaler)) &&
                SUCCEEDED(scaler->Initialize(clipper, width, height, WICBitmapInterpolationModeFant)) &&
                SUCCEEDED(factory->CreateFormatConverter(&converter)) &&
                SUCCEEDED(converter->Initialize(scaler, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                                nullptr, 0, WICBitmapPaletteTypeCustom)))
                decoded = SUCCEEDED(converter->CopyPixels(nullptr, stride, stride * (height - 1) + width * 4, rgba));
        }
    }
    release(scaler);
    release(clipper);
    release(converter);
    release(frame);
    release(decoder);
    release(stream);
    release(factory);
    return decoded;
}
