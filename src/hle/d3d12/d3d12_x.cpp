// d3d12_x.dll: the D3D12 runtime Xbox One titles import. Root signatures are the same on both generations.

#include <windows.h>
#include <d3d12.h>

#include <stddef.h>
#include <string.h>

#include "hle/d3d12/device.h"
#include "hle/d3d12/root_signature.h"
#include "hle/hle.h"

// Xbox One's creation parameters end before the ray tracing ones.
static HRESULT WINAPI D3D12XboxCreateDevice(void* adapter, const void* params, REFIID iid, void** device) {
    ConsoleDeviceParams p = {};
    if (params)
        memcpy(&p, params, offsetof(ConsoleDeviceParams, disable_raytracing));
    return console_create_device(adapter, params ? &p : nullptr, iid, device);
}

// The console driver's checks: desktop validation (--gpu-debug) reports to the log instead.
static HRESULT WINAPI D3D12XboxSetProcessDebugFlags(UINT) {
    return S_OK;
}

static const HleExport k_exports[] = {
    HLE_EXPORT(D3D12XboxCreateDevice),
    HLE_EXPORT(D3D12XboxSetProcessDebugFlags),
    HLE_EXPORT_AS(console_serialize_versioned_root_signature, "D3D12SerializeVersionedRootSignature"),
    HLE_EXPORT_AS(console_serialize_root_signature, "D3D12SerializeRootSignature"),
    HLE_EXPORT_AS(console_create_root_deserializer, "D3D12CreateRootSignatureDeserializer"),
    HLE_EXPORT_AS(console_create_versioned_root_deserializer, "D3D12CreateVersionedRootSignatureDeserializer"),
    HLE_EXPORT_AS(__uuidof(ID3D12Device), "IID_ID3D12Device"),
};

extern const HleModule g_hle_module_d3d12_x = {"d3d12_x.dll", k_exports, ARRAY_COUNT(k_exports)};
