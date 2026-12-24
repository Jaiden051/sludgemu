// Draws a mip of a texture from the one before it: one triangle covering the target, each pixel the average of
// the four texels it covers.

#define ROOT_SIGNATURE                                                                                       \
    "DescriptorTable(SRV(t0), visibility=SHADER_VISIBILITY_PIXEL), "                                         \
    "StaticSampler(s0, filter=FILTER_MIN_MAG_LINEAR_MIP_POINT, addressU=TEXTURE_ADDRESS_CLAMP, "             \
    "addressV=TEXTURE_ADDRESS_CLAMP, visibility=SHADER_VISIBILITY_PIXEL)"

Texture2DArray<float4> g_source : register(t0);
SamplerState g_linear : register(s0);

[RootSignature(ROOT_SIGNATURE)]
float4 vs_main(uint i : SV_VertexID, out float2 uv : TEXCOORD) : SV_Position {
    uv = float2(i & 1, i >> 1) * 2.0;
    return float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
}

[RootSignature(ROOT_SIGNATURE)]
float4 ps_main(float4 position : SV_Position, float2 uv : TEXCOORD) : SV_Target {
    return g_source.SampleLevel(g_linear, float3(uv, 0.0), 0.0);
}
