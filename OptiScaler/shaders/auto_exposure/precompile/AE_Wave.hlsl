// Auto exposure from the log average luminance of the renderSize part of color, same as FSR2.
// FSR3 clamps the log luma instead of the luma, which makes every pixel darker than 1 count as 1
// and caps the exposure way too low for typical pre-exposed input.

cbuffer Params : register(b0)
{
    uint2 RenderSize;
    uint GroupCountX;
    uint GroupCount;
    float DeltaTime; // seconds
    uint Reset;
    uint PassIndex;
    float PreExposure;
};

Texture2D<float4> Color : register(t0);
// [0] smoothed log luma carried between frames, [1..] per group log luma sums
RWStructuredBuffer<float> Data : register(u0);
RWTexture2D<float> Exposure : register(u1);
RWTexture2D<float4> ClampedColor : register(u2);

#define THREADS 256
#define TILE 32

static const float Epsilon = 6.10e-05f;
static const float Fp16Max = 65504.0f;

groupshared float WaveSums[64];
groupshared uint WaveCount;

float NonnegativeExposureLuma(float3 color)
{
    const float3 rgb = color / PreExposure;
    const float luma = min(dot(rgb, float3(0.2126f, 0.7152f, 0.0722f)), Fp16Max);
    return max(Epsilon, luma);
}

// GTXLab V1.5. Only finite unsigned R11G11B10 pixels with a unit
// pre-exposure reach this path. A weighted average of [0,65024] inputs
// stays below 65504, including FP32 rounding. Keep the dark-pixel floor.
float UnitPackedLuma(float3 color)
{
    return max(Epsilon, dot(color, float3(0.2126f, 0.7152f, 0.0722f)));
}

// GTXLab 1.6. Share the three scaled luma coefficients across four
// finite, unsigned RGB samples. Keep the exposure cap and black floor.
// This changes FP32 rounding in the meter only, never the stored RGB.
float ScaledPackedLuma(float3 color, float3 weights)
{
    return max(Epsilon, min(dot(color, weights), Fp16Max));
}

float BoundedLuma(uint2 pos, float4 color)
{
    if (PassIndex >= 2)
    {
        // The fused path only accepts unsigned R11G11B10. Every finite texel
        // fits both RGB destinations exactly. Execute the sanitization and
        // packed range clamps only when at least one channel is Inf or NaN.
        // Compare integer bit patterns so DXC fast math cannot elide the test.
        float3 stored = color.rgb;
        const uint3 bits = asuint(color.rgb);
        [branch]
        if (max(bits.r, max(bits.g, bits.b)) >= 0x7F800000u)
        {
            [unroll]
            for (uint i = 0; i < 3; ++i)
                color[i] = bits[i] > 0x7F800000u ? 0.0f : min(color[i], Fp16Max);

            // Preserve the FP16-clamped value for exposure even in packed mode.
            const float3 rgbMax = float3(65024.0f, 65024.0f, 64512.0f);
            stored = (PassIndex == 3 || PassIndex == 5) ? min(color.rgb, rgbMax) : color.rgb;
        }
        ClampedColor[pos] = float4(stored, 1.0f);
    }
    // Exposure is applied after FSR removes pre-exposure, so it has to be measured without it too
    return NonnegativeExposureLuma(max(0.0f, color.rgb));
}

float TileLogSum(uint2 pos, bool wide)
{
    // The fused R11G11B10 path already replaces NaN and clamps infinity.
    // For four bounded samples the product is in [1.38e-17, 1.85e19],
    // safely in the normal FP32 range. Keep all four colour writes and
    // use log(a*b*c*d) to compute the log sum with one transcendental.
    [branch]
    if (PassIndex >= 2 && (wide || all(pos + uint2(16, 16) < RenderSize)))
    {
        // Queue the independent texture reads together, before the first
        // conditional sanitization or UAV write. Input and output are distinct.
        const uint2 pb = pos + (wide ? uint2(0, 8) : uint2(16, 0));
        const uint2 pc = pos + uint2(0, 16);
        const uint2 pd = pos + (wide ? uint2(0, 24) : uint2(16, 16));
        const float4 ca = Color.Load(int3(pos, 0));
        const float4 cb = Color.Load(int3(pb, 0));
        const float4 cc = Color.Load(int3(pc, 0));
        const float4 cd = Color.Load(int3(pd, 0));
        // Four unsigned R11G11B10 pixels share one exceptional-value branch.
        // Store every channel and use the same log product and luma order.
        const uint3 peak = max(max(asuint(ca.rgb), asuint(cb.rgb)), max(asuint(cc.rgb), asuint(cd.rgb)));
        [branch]
        if (max(peak.x, max(peak.y, peak.z)) < 0x7F800000u)
        {
            ClampedColor[pos] = float4(ca.rgb, 1.0f);
            ClampedColor[pb] = float4(cb.rgb, 1.0f);
            ClampedColor[pc] = float4(cc.rgb, 1.0f);
            ClampedColor[pd] = float4(cd.rgb, 1.0f);
            // Uniform per dispatch. The bit test is exact; keep the
            // unit path separate from scaled-weight metering.
            [branch]
            if (asuint(PreExposure) == 0x3F800000u)
            {
                return log((UnitPackedLuma(ca.rgb) * UnitPackedLuma(cb.rgb)) *
                           (UnitPackedLuma(cc.rgb) * UnitPackedLuma(cd.rgb)));
            }
            // Limit reassociation to ordinary positive scales. For this
            // interval even the smallest nonzero packed input times the
            // smallest weight stays normal, and the largest dot is finite.
            [branch]
            if (PreExposure >= 1.52587890625e-5f && PreExposure <= 65536.0f)
            {
                const float3 weights = float3(0.2126f, 0.7152f, 0.0722f) / PreExposure;
                return log((ScaledPackedLuma(ca.rgb, weights) * ScaledPackedLuma(cb.rgb, weights)) *
                           (ScaledPackedLuma(cc.rgb, weights) * ScaledPackedLuma(cd.rgb, weights)));
            }
            // GTXLab 1.4: all 12 unsigned bit patterns passed the finite
            // threshold above. Negative values have the sign bit set, so
            // max(0, c) is the identity here. Keep it in the fallback.
            return log((NonnegativeExposureLuma(ca.rgb) * NonnegativeExposureLuma(cb.rgb)) *
                       (NonnegativeExposureLuma(cc.rgb) * NonnegativeExposureLuma(cd.rgb)));
        }
        const float a = BoundedLuma(pos, ca);
        const float b = BoundedLuma(pb, cb);
        const float c = BoundedLuma(pc, cc);
        const float d = BoundedLuma(pd, cd);
        return log((a * b) * (c * d));
    }

    // Partial tiles and the non-fused path retain the original per-sample math.
    float sum = 0.0f;
    [unroll]
    for (uint y = 0; y < TILE; y += 16)
    {
        [unroll]
        for (uint x = 0; x < TILE; x += 16)
        {
            const uint2 p = pos + uint2(x, y);
            if (all(p < RenderSize))
                sum += log(BoundedLuma(p, Color.Load(int3(p, 0))));
        }
    }
    return sum;
}

float GroupSum(float value, uint tid)
{
    // The first lane of each hardware wave publishes one partial sum.
    // Use a group-local atomic slot rather than assuming wave lane layout.
    // A 256-thread group with at least 4 lanes per wave needs <=64 slots.
    if (tid == 0)
        WaveCount = 0;
    GroupMemoryBarrierWithGroupSync();

    const float partial = WaveActiveSum(value);
    if (WaveIsFirstLane())
    {
        uint slot;
        InterlockedAdd(WaveCount, 1, slot);
        WaveSums[slot] = partial;
    }

    GroupMemoryBarrierWithGroupSync();
    // Only group thread zero consumes GroupSum in both passes.
    float total = 0.0f;
    if (tid == 0)
    {
        for (uint i = 0; i < WaveCount; ++i)
            total += WaveSums[i];
    }
    return total;
}

float ComputeAutoExposureFromLavg(float Lavg)
{
    Lavg = exp(Lavg);

    const float S = 100.0f; // ISO arithmetic speed
    const float K = 12.5f;
    const float ExposureISO100 = log2((Lavg * S) / K);

    const float q = 0.65f;
    const float Lmax = (78.0f / (q * S)) * pow(2.0f, ExposureISO100);

    return 1.0f / Lmax;
}

[numthreads(16, 16, 1)]
void CSMain(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint tid : SV_GroupIndex)
{
    if (PassIndex == 0 || PassIndex >= 2)
    {
        // Only complete 32x32 tiles use contiguous 32-pixel rows.
        // Partial tiles retain the original mapping and bounds checks.
        const bool wide = PassIndex >= 4 && all(gid.xy * TILE + uint2(31, 31) < RenderSize);
        const uint2 local = wide ? uint2(tid % 32, tid / 32) : gtid.xy;
        const float sum = TileLogSum(gid.xy * TILE + local, wide);
        const float total = GroupSum(sum, tid);

        if (tid == 0)
            Data[1 + gid.y * GroupCountX + gid.x] = total;
    }
    else
    {
        float sum = 0.0f;

        for (uint i = tid; i < GroupCount; i += THREADS)
            sum += Data[1 + i];

        const float total = GroupSum(sum, tid);

        if (tid == 0)
        {
            float logLuma = total / (float(RenderSize.x) * float(RenderSize.y));

            if (Reset == 0)
            {
                const float prevLogLuma = Data[0];
                logLuma = prevLogLuma + (logLuma - prevLogLuma) * (1.0f - exp(-DeltaTime));
            }

            Data[0] = logLuma;
            Exposure[uint2(0, 0)] = ComputeAutoExposureFromLavg(logLuma);
        }
    }
}

