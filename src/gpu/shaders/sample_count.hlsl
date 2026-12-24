// Adds the samples a query counted to all those counted before it (see d3d11_count_samples). One thread.

#define ROOT_SIGNATURE "SRV(t0), UAV(u0)"

ByteAddressBuffer counted : register(t0);  // the query's result
RWByteAddressBuffer total : register(u0); // 64 bits, of which titles see the last set once it is written

#define VALID 0x80000000u

[RootSignature(ROOT_SIGNATURE)]
[numthreads(1, 1, 1)]
void cs_main() {
    uint2 sum = total.Load2(0), add = counted.Load2(0);
    sum.x += add.x;
    sum.y += add.y + (sum.x < add.x);
    total.Store2(0, uint2(sum.x, sum.y | VALID));
    total.Store2(8, uint2(0, VALID)); // what the other depth units counted
}
