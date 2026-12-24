// Takes a render target between the console's 10-bit floats (7 bits of mantissa, 3 of exponent, no sign), as
// the integers a desktop view of them has, and the wider floats that stand in for them. Drawn with mip.hlsl's
// vs_main, a pixel or sample for each of the source's.

#define ROOT_SIGNATURE "DescriptorTable(SRV(t0), visibility=SHADER_VISIBILITY_PIXEL)"

#ifdef PACK
typedef float4 Source;
typedef uint4 Result;
#else
typedef uint4 Source;
typedef float4 Result;
#endif

#ifdef SAMPLES
Texture2DMS<Source> source : register(t0);
#else
Texture2D<Source> source : register(t0);
#endif

uint pack(float v) {
    v = v > 0.0 ? min(v, 31.875) : 0.0; // not-a-number too
    if (v < 0.25)
        return (uint)round(v * 512.0);
    uint bits = asuint(v) - 0x3E000000;
    return (bits + 0x7FFF + ((bits >> 16) & 1)) >> 16;
}

float unpack(uint v) {
    return v < 0x80 ? v / 512.0 : asfloat((v << 16) + 0x3E000000);
}

[RootSignature(ROOT_SIGNATURE)]
Result ps_main(float4 position : SV_Position
#ifdef SAMPLES
               , uint sample : SV_SampleIndex
#endif
               ) : SV_Target {
#ifdef SAMPLES
    Source v = source.Load((int2)position.xy, sample);
#else
    Source v = source.Load(int3(position.xy, 0));
#endif
#ifdef PACK
    return uint4(pack(v.r), pack(v.g), pack(v.b), (uint)round(saturate(v.a) * 3.0));
#else
    return float4(unpack(v.r), unpack(v.g), unpack(v.b), v.a / 3.0);
#endif
}
