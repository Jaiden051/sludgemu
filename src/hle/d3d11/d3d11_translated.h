#pragma once

#include "hle/d3d11/d3d11_objects.h"
#include "shader/console_container.h"

// Shaders whose containers hold the hardware's machine code alone, translated (shader/translate.h). They read
// descriptors from one packed table: here a table of desktop heap slots, whose place is in the stage's user
// data where the hardware's has the address of its own.

// A stage's user data, by the registers the console's runtime has it in.
#define TRANSLATED_BASE_VERTEX    0 // vertex shaders', then the first instance
#define TRANSLATED_FIRST_INSTANCE 1
#define TRANSLATED_VERTEX_TABLE   2
#define TRANSLATED_TABLE          0 // pixel and compute shaders'
#define TRANSLATED_SAMPLERS       4 // past the registers any uses: each sampler's place in the sampler heap
#define TRANSLATED_USER_DWORDS    (TRANSLATED_SAMPLERS + D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT)

// What translated programs count places in the heaps by: the hardware's descriptors' bytes.
#define TRANSLATED_RESOURCE_BYTES 32
#define TRANSLATED_SAMPLER_BYTES  16

// The root signatures translated programs share, for graphics and compute, and their parameters.
enum TranslatedParameter {
    TRANSLATED_USER_DATA, // of vertex or compute shaders
    TRANSLATED_SHADOW,
    TRANSLATED_MISSES,
    TRANSLATED_DIRECTORY,
    TRANSLATED_PIXEL_USER_DATA,
};
ID3D12RootSignature* d3d11_translated_signature(bool compute);

// The machine code of a vertex, pixel or compute shader, nullptr (logged) if it can't be translated. It lives
// as long as the shader.
const ConsoleContainerShader* d3d11_machine_code(D3d11Shader* shader, ShaderStage stage);

// Pipelines of shaders d3d11_machine_code opened, made while the caller waits; nullptr (logged) if they can't
// be. `fixed` needs no vertex elements.
ID3D12PipelineState* d3d11_translated_graphics(const ConsoleContainerShader& vs,
                                               const ConsoleContainerShader* ps,
                                               const D3d11InputLayout* layout, PipelineFixedState* fixed,
                                               const PipelineOutputs& outputs);
ID3D12PipelineState* d3d11_translated_compute(const ConsoleContainerShader& cs);
