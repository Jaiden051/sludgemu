#include "gpu/compiler_prime.h"

#include "common/log.h"
#include "gpu/shader_programs.h"
#include "shader/dxil/dxil_from_ir.h"
#include "shader/dxil_ops.h"
#include "shader/ir.h"

// u0, a root view of the only parameter.
static DxilResource output_buffer() {
    DxilResource r = {};
    r.resource_class = DXIL_CLASS_UAV;
    r.kind = DXIL_KIND_RAW_BUFFER;
    r.count = 1;
    return r;
}

static IrVal output_handle(IrModule* m, const DxilResource& r) {
    u32 bind[4], props[2];
    dxil_resource_bind_fields(r, bind);
    dxil_resource_properties_fields(r, props);
    IrVal create[3] = {ir_const_struct(m, IR_RESBIND, bind, 4), ir_const_i32(m, 0), ir_const_bool(m, false)};
    IrVal annotate[2] = {ir_dxop(m, DXOP_CreateHandleFromBinding, IR_VOID, create, 3),
                         ir_const_struct(m, IR_RESPROPS, props, 2)};
    return ir_dxop(m, DXOP_AnnotateHandle, IR_VOID, annotate, 2);
}

// A compute program storing thread * `odd` + `odd`: another program for every value.
static bool build_program(IrModule* m, DxilLowering* lowering, u32 odd, DxilBytes* out) {
    DxilResource output = output_buffer();
    IrBlock entry = ir_block(m);
    ir_set_block(m, entry);
    ir_seal(m, entry);
    IrVal axis = ir_const_i32(m, 0), undef = ir_undef(m, IR_I32), factor = ir_const_i32(m, odd);
    IrVal thread = ir_dxop(m, DXOP_ThreadId, IR_VOID, &axis, 1);
    IrVal offset = ir_binop(m, IR_SHL, thread, ir_const_i32(m, 2));
    IrVal value = ir_binop(m, IR_ADD, ir_binop(m, IR_MUL, thread, factor), factor);
    IrVal store[9] = {output_handle(m, output), offset, undef, value, undef, undef, undef, ir_const_i32(m, 1),
                      ir_const_i32(m, 4)};
    ir_dxop(m, DXOP_RawBufferStore, IR_I32, store, 9);
    ir_ret(m);
    ir_optimize(m);
    DxilShaderDesc d = {};
    d.kind = DXIL_SHADER_COMPUTE;
    d.sm_minor = 6;
    d.flags = DXIL_FLAG_RAW_STRUCTURED_BUFFERS;
    d.numthreads[0] = d.numthreads[1] = d.numthreads[2] = 1;
    d.resources = &output;
    d.resource_count = 1;
    char error[256] = {};
    if (ir_error(m) ||
        !dxil_from_ir(lowering, m, d, shader_programs_dxil_hash(), out, error, sizeof(error))) {
        LOG_W("gpu", "cannot build the program that readies the driver's compiler: %s", error);
        return false;
    }
    return true;
}

static ID3D12RootSignature* make_signature(ID3D12Device* device) {
    D3D12_ROOT_PARAMETER1 parameter = {};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc = {D3D_ROOT_SIGNATURE_VERSION_1_1};
    desc.Desc_1_1.NumParameters = 1;
    desc.Desc_1_1.pParameters = &parameter;
    ID3DBlob* blob = nullptr;
    ID3D12RootSignature* signature = nullptr;
    if (SUCCEEDED(D3D12SerializeVersionedRootSignature(&desc, &blob, nullptr))) {
        device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                    IID_PPV_ARGS(&signature));
        blob->Release();
    }
    return signature;
}

static DWORD WINAPI prime_main(void* context) {
    ID3D12Device* device = (ID3D12Device*)context;
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    IrModule* m = ir_create();
    DxilLowering* lowering = dxil_lowering_create();
    ID3D12RootSignature* signature = make_signature(device);
    DxilBytes dxil;
    if (m && lowering && signature && build_program(m, lowering, (u32)start.QuadPart | 1u, &dxil)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
        desc.pRootSignature = signature;
        desc.CS = {dxil.data, dxil.size};
        ID3D12PipelineState* pipeline = nullptr;
        HRESULT hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline));
        QueryPerformanceCounter(&end);
        if (SUCCEEDED(hr))
            LOG_I("gpu", "the driver's compiler is ready (its first pipeline took %llu ms)",
                  (unsigned long long)((end.QuadPart - start.QuadPart) * 1000 / frequency.QuadPart));
        else
            LOG_W("gpu", "the driver refused the pipeline that readies its compiler (0x%08lx)",
                  (unsigned long)hr);
        if (pipeline)
            pipeline->Release();
    }
    dxil.release();
    if (signature)
        signature->Release();
    if (lowering)
        dxil_lowering_destroy(lowering);
    if (m)
        ir_destroy(m);
    device->Release();
    return 0;
}

void compiler_prime(ID3D12Device* device) {
    device->AddRef();
    HANDLE thread = CreateThread(nullptr, 1 << 20, prime_main, device, 0, nullptr);
    if (!thread) {
        device->Release();
        return;
    }
    SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(thread, L"sludgemu compiler start");
    CloseHandle(thread);
}
