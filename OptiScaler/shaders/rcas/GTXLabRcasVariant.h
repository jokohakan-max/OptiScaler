#pragma once
// Derived from the repository's rcas.hlsl; preserved sharpening arithmetic.
inline constexpr char GTXLabRcasSource[] = R"GTXRCAS(
// Based on this Reshade shader
// https://github.com/RdenBlaauwen/RCAS-for-ReShade

#ifdef VK_MODE
cbuffer Params : register(b0, space0)
#else
cbuffer Params : register(b0)
#endif
{
    float Sharpness;
    float Contrast;

    // Motion Vector Stuff
    int DynamicSharpenEnabled;
    int DisplaySizeMV;
    int Debug;
    int MotionWidth;
    int MotionHeight;
    
    float MotionSharpness;
    float MvScaleX;
    float MvScaleY;
    float Threshold;
    float ScaleLimit;
    int DisplayWidth;
    int DisplayHeight;
};

#ifdef VK_MODE
[[vk::binding(1, 0)]]
#endif
Texture2D<float3> Source : register(t0);

#ifdef VK_MODE
[[vk::binding(2, 0)]]
#endif
Texture2D<float2> Motion : register(t1);

#ifdef VK_MODE
[[vk::binding(3, 0)]]
#endif
RWTexture2D<float3> Dest : register(u0);

// GTXLab: compile-time shape, optional group remapping and shared halo.
#ifndef GTX_GROUP_X
#define GTX_GROUP_X 16
#define GTX_GROUP_Y 8
#endif
#ifndef GTX_SWIZZLE
#define GTX_SWIZZLE 0
#endif
#ifndef GTX_SHARED
#define GTX_SHARED 0
#endif
#if GTX_SHARED
groupshared float3 tile[GTX_GROUP_Y + 2][GTX_GROUP_X + 2];
#endif

[numthreads(GTX_GROUP_X, GTX_GROUP_Y, 1)]
void CSMain(uint3 group : SV_GroupID, uint3 lane : SV_GroupThreadID, uint tid : SV_GroupIndex)
{
    uint2 logical = group.xy;
#if GTX_SWIZZLE
    uint gx = (uint(DisplayWidth) + GTX_GROUP_X - 1) / GTX_GROUP_X;
    uint gy = (uint(DisplayHeight) + GTX_GROUP_Y - 1) / GTX_GROUP_Y;
    uint linear = group.y * gx + group.x;
    uint stripe = linear / (8 * gy);
    uint stripWidth = min(8u, gx - 8 * stripe);
    uint offset = linear - stripe * 8 * gy;
    logical = uint2(stripe * 8 + offset % stripWidth, offset / stripWidth);
#endif
    uint3 DTid = uint3(logical * uint2(GTX_GROUP_X, GTX_GROUP_Y) + lane.xy, 0);
#if GTX_SHARED
    // All lanes participate, including the partial group at image borders.
    // The original clamped five-tap samples are preserved.
    for (uint i = tid; i < (GTX_GROUP_X + 2) * (GTX_GROUP_Y + 2); i += GTX_GROUP_X * GTX_GROUP_Y)
    {
        uint2 q = uint2(i % (GTX_GROUP_X + 2), i / (GTX_GROUP_X + 2));
        int2 sampleCoord = clamp(int2(logical * uint2(GTX_GROUP_X, GTX_GROUP_Y) + q) - 1,
            int2(0, 0), int2(DisplayWidth - 1, DisplayHeight - 1));
        tile[q.y][q.x] = Source.Load(int3(sampleCoord, 0));
    }
    GroupMemoryBarrierWithGroupSync();
#endif
    // Guard against oversized dispatch
    if ((int) DTid.x >= DisplayWidth || (int) DTid.y >= DisplayHeight)
        return;

    int2 pixel = int2(DTid.xy);
    int2 maxPixel = int2(DisplayWidth - 1, DisplayHeight - 1);

    float setSharpness = Sharpness;

    if (DynamicSharpenEnabled > 0)
    {
        float2 mv = float2(0.0, 0.0);
        float motion = 0.0;
        float add = 0.0;

        int2 mvCoord;
        if (DisplaySizeMV > 0)
        {
            mvCoord = pixel;
        }
        else
        {
            mvCoord = int2(float2(pixel) * (float2(MotionWidth, MotionHeight) / float2(DisplayWidth, DisplayHeight)));
        }

        // Clamp motion texture reads to valid range
        mvCoord.x = clamp(mvCoord.x, 0, maxPixel.x);
        mvCoord.y = clamp(mvCoord.y, 0, maxPixel.y);

        mv = Motion.Load(int3(mvCoord, 0)).rg;

        motion = max(abs(mv.x * MvScaleX), abs(mv.y * MvScaleY));

        if (motion > Threshold && ScaleLimit > Threshold)
        {
            add = ((motion - Threshold) / (ScaleLimit - Threshold)) * MotionSharpness;
        }

        if ((add > MotionSharpness && MotionSharpness > 0.0) ||
            (add < MotionSharpness && MotionSharpness < 0.0))
        {
            add = MotionSharpness;
        }

        setSharpness += add;
        setSharpness = clamp(setSharpness, 0.0, 1.0);
    }

    #if GTX_SHARED
    float3 e = tile[lane.y + 1][lane.x + 1];
#else
    float3 e = Source.Load(int3(pixel, 0)).rgb;
#endif

    // Skip sharpening if set value == 0
    if (setSharpness == 0.0)
    {
        if (Debug > 0 && DynamicSharpenEnabled > 0 && Sharpness > 0.0)
            e.g *= 1.0 + (12.0 * Sharpness);

        Dest[pixel] = e;
        return;
    }

    // Clamp neighbor accesses at image borders
    int2 coordB = int2(pixel.x, max(pixel.y - 1, 0));
    int2 coordD = int2(max(pixel.x - 1, 0), pixel.y);
    int2 coordF = int2(min(pixel.x + 1, maxPixel.x), pixel.y);
    int2 coordH = int2(pixel.x, min(pixel.y + 1, maxPixel.y));

    #if GTX_SHARED
    float3 b = tile[lane.y][lane.x + 1];
    float3 d = tile[lane.y + 1][lane.x];
    float3 f = tile[lane.y + 1][lane.x + 2];
    float3 h = tile[lane.y + 2][lane.x + 1];
#else
    float3 b = Source.Load(int3(coordB, 0)).rgb;
    float3 d = Source.Load(int3(coordD, 0)).rgb;
    float3 f = Source.Load(int3(coordF, 0)).rgb;
    float3 h = Source.Load(int3(coordH, 0)).rgb;
#endif

    // Only normalize HDR neighborhoods down; do not scale dark/LDR pixels up.
    float localScale = max(
        max(e.r, max(e.g, e.b)),
        max(
            max(b.r, max(b.g, b.b)),
            max(
                max(d.r, max(d.g, d.b)),
                max(
                    max(f.r, max(f.g, f.b)),
                    max(h.r, max(h.g, h.b))
                )
            )
        )
    );
    
    localScale = max(localScale, 1.0);

    float3 en = max(e / localScale, 0.0);
    float3 bn = max(b / localScale, 0.0);
    float3 dn = max(d / localScale, 0.0);
    float3 fn = max(f / localScale, 0.0);
    float3 hn = max(h / localScale, 0.0);

    // Min and max of normalized ring
    float3 minRGB = min(min(bn, dn), min(fn, hn));
    float3 maxRGB = max(max(bn, dn), max(fn, hn));    

    float2 peakC = float2(1.0, -4.0);

    // More numerically stable RCAS limiters
    float3 hitMin = minRGB / max(4.0 * maxRGB, 1e-5);
    float3 hitMax = (peakC.xxx - maxRGB) / max(4.0 * minRGB + peakC.yyy, -1e-5);

    float3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-0.1875, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * setSharpness;

    // Apply contrast adaptation only if Contrast != 0
    if (Contrast != 0.0)
    {
        float3 amp = saturate(min(minRGB, 2.0 - maxRGB) / max(maxRGB, 1e-5));
        amp = rsqrt(max(amp, 1e-5));

        float peak = -3.0 * Contrast + 8.0;
        float contrastFactor = 1.0 / max(amp.g * peak, 1.0);

        lobe *= lerp(1.0, contrastFactor, saturate(Contrast));
    }

    float rcpL = rcp(4.0 * lobe + 1.0);
    float3 output = (((bn + dn + fn + hn) * lobe + en) * rcpL) * localScale;

    if (Debug > 0 && DynamicSharpenEnabled > 0)
    {
        if (Sharpness < setSharpness)
            output.r *= 1.0 + (12.0 * (setSharpness - Sharpness));
        else
            output.g *= 1.0 + (12.0 * (Sharpness - setSharpness));
    }

    Dest[pixel] = output;
}
)GTXRCAS";
