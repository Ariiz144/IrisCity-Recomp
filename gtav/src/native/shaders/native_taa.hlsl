// gtav - native renderer: Phase E pure Temporal Anti-Aliasing (TAA).
// Based on MJP's 9-tap Catmull-Rom history reconstruction (TheRealMJP/MSAAFilter) and Brian Karis's
// HDR-weighted YCoCg variance-intersection clipping (SIGGRAPH 2014).
//
// Strictly NEVER runs FXAA or RCAS inside the history feedback loop:
//   - FXAA (if selected) is a separate standalone single-pass shader (PSFxaa in native_blit.hlsl).
//   - AMD FidelityFX CAS sharpening runs ONCE on the final swapchain blit (BlitTo).

struct TaaPushConstants {
    uint CurrIndex;
    uint HistIndex;
    uint DepthIndex;
    uint SamplerIndex;
    float Feedback;      // base history weight [0.0..0.90]
    float Sharpness;     // unused (CAS runs strictly once in BlitTo)
    uint Flags;          // bit 0: history valid, bit 1: depth reprojection valid
    uint Pad;
    row_major float4x4 CurrToPrevVP;  // inv(currVP) * prevVP
};

[[vk::push_constant]] ConstantBuffer<TaaPushConstants> g_Taa;
Texture2D<float4> g_Textures[] : register(t0, space0);
SamplerState g_Samplers[] : register(s0, space3);

float3 RgbToYCoCg(float3 c) {
    return float3(
         0.25 * c.r + 0.50 * c.g + 0.25 * c.b,
         0.50 * c.r              - 0.50 * c.b,
        -0.25 * c.r + 0.50 * c.g - 0.25 * c.b
    );
}

float3 YCoCgToRgb(float3 ycc) {
    float t = ycc.x - ycc.z;
    return max(float3(t + ycc.y, ycc.x + ycc.z, t - ycc.y), 0.0);
}

float TaaLuma(float3 c) {
    return max(0.25 * c.r + 0.50 * c.g + 0.25 * c.b, 0.0);
}

float3 KarisCompress(float3 c) {
    return c / (1.0 + TaaLuma(c));
}

float3 KarisExpand(float3 c) {
    return c / max(1.0 - TaaLuma(c), 1e-4);
}

// MJP's exact 9-tap Catmull-Rom bicubic history sampling (sharp, avoids 5-tap bias/blur).
float3 SampleHistoryCatmullRom9(Texture2D<float4> tex, SamplerState samp, float2 uv, float2 texSize) {
    float2 samplePos = uv * texSize;
    float2 texPos1 = floor(samplePos - 0.5) + 0.5;
    float2 f = samplePos - texPos1;

    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);

    float2 w12 = w1 + w2;
    float2 offset12 = w2 / max(w12, 1e-5);

    float2 rcp = 1.0 / texSize;
    float2 uv0 = (texPos1 - 1.0) * rcp;
    float2 uv3 = (texPos1 + 2.0) * rcp;
    float2 uv12 = (texPos1 + offset12) * rcp;

    float3 result = 0.0;
    result += tex.SampleLevel(samp, float2(uv0.x,  uv0.y),  0.0).rgb * (w0.x  * w0.y);
    result += tex.SampleLevel(samp, float2(uv12.x, uv0.y),  0.0).rgb * (w12.x * w0.y);
    result += tex.SampleLevel(samp, float2(uv3.x,  uv0.y),  0.0).rgb * (w3.x  * w0.y);

    result += tex.SampleLevel(samp, float2(uv0.x,  uv12.y), 0.0).rgb * (w0.x  * w12.y);
    result += tex.SampleLevel(samp, float2(uv12.x, uv12.y), 0.0).rgb * (w12.x * w12.y);
    result += tex.SampleLevel(samp, float2(uv3.x,  uv12.y), 0.0).rgb * (w3.x  * w12.y);

    result += tex.SampleLevel(samp, float2(uv0.x,  uv3.y),  0.0).rgb * (w0.x  * w3.y);
    result += tex.SampleLevel(samp, float2(uv12.x, uv3.y),  0.0).rgb * (w12.x * w3.y);
    result += tex.SampleLevel(samp, float2(uv3.x,  uv3.y),  0.0).rgb * (w3.x  * w3.y);
    return max(result, 0.0);
}

// Clip point p toward box center along ray segment so p stays inside [aabbMin, aabbMax].
float3 ClipToAabb(float3 aabbMin, float3 aabbMax, float3 p) {
    float3 center = 0.5 * (aabbMax + aabbMin);
    float3 extents = max(0.5 * (aabbMax - aabbMin), 1e-5);
    float3 vClip = p - center;
    float3 vUnit = vClip / extents;
    float3 aUnit = abs(vUnit);
    float ma = max(aUnit.x, max(aUnit.y, aUnit.z));
    if (ma > 1.0) return center + vClip / ma;
    return p;
}

float4 PSTaa(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    Texture2D<float4> currTex = g_Textures[g_Taa.CurrIndex];
    SamplerState samp = g_Samplers[g_Taa.SamplerIndex];

    uint tw, th;
    currTex.GetDimensions(tw, th);
    float2 texSize = max(float2(tw, th), float2(1.0, 1.0));
    float2 rcp = 1.0 / texSize;

    float3 currCenter = currTex.SampleLevel(samp, uv, 0).rgb;
    currCenter = float3(isfinite(currCenter.r) ? currCenter.r : 0.0,
                        isfinite(currCenter.g) ? currCenter.g : 0.0,
                        isfinite(currCenter.b) ? currCenter.b : 0.0);

    // Seed history directly with current unblurred frame.
    if ((g_Taa.Flags & 1u) == 0u) {
        return float4(max(currCenter, 0.0), 1.0);
    }

    // Gather 3x3 current neighborhood in Karis-tonemapped YCoCg space (strict min/max + variance).
    float3 currK = KarisCompress(currCenter);
    float3 currYcc = RgbToYCoCg(currK);
    float3 m1 = 0.0;
    float3 m2 = 0.0;
    float3 boxMin = currYcc;
    float3 boxMax = currYcc;
    [unroll]
    for (int dy = -1; dy <= 1; dy++) {
        [unroll]
        for (int dx = -1; dx <= 1; dx++) {
            float3 s = currTex.SampleLevel(samp, uv + float2(dx, dy) * rcp, 0).rgb;
            s = float3(isfinite(s.r) ? s.r : currCenter.r,
                       isfinite(s.g) ? s.g : currCenter.g,
                       isfinite(s.b) ? s.b : currCenter.b);
            float3 ycc = RgbToYCoCg(KarisCompress(s));
            boxMin = min(boxMin, ycc);
            boxMax = max(boxMax, ycc);
            m1 += ycc;
            m2 += ycc * ycc;
        }
    }
    m1 /= 9.0;
    float3 sigma = sqrt(max(m2 / 9.0 - m1 * m1, 0.0));

    // Camera-reprojected velocity using 3x3 closest-depth dilation (reversed-Z: 1=near, 0=far).
    float2 prevUv = uv;
    float motionPx = 0.0;
    bool offscreen = false;
    if ((g_Taa.Flags & 2u) != 0u && g_Taa.DepthIndex != 0u) {
        Texture2D<float4> depthTex = g_Textures[g_Taa.DepthIndex];
        float bestDepth = 0.0;
        float2 bestOffset = 0.0;
        [unroll]
        for (int dy = -1; dy <= 1; dy++) {
            [unroll]
            for (int dx = -1; dx <= 1; dx++) {
                float d = depthTex.SampleLevel(samp, uv + float2(dx, dy) * rcp, 0).r;
                if (isfinite(d) && d > bestDepth) {
                    bestDepth = d;
                    bestOffset = float2(dx, dy);
                }
            }
        }
        float2 dUv = uv + bestOffset * rcp;
        float4 clip = float4(dUv.x * 2.0 - 1.0, 1.0 - dUv.y * 2.0, bestDepth, 1.0);
        float4 prevClip = mul(clip, g_Taa.CurrToPrevVP);
        if (prevClip.w > 1e-5) {
            float2 ndc = prevClip.xy / prevClip.w;
            prevUv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
            float2 vel = uv - prevUv;
            motionPx = length(vel * texSize);
            offscreen = any(prevUv < 0.0) || any(prevUv > 1.0);
        } else {
            offscreen = true;
        }
    }

    float3 result = currCenter;
    if (!offscreen) {
        Texture2D<float4> histTex = g_Textures[g_Taa.HistIndex];
        float3 hist = SampleHistoryCatmullRom9(histTex, samp, prevUv, texSize);
        float3 histYcc = RgbToYCoCg(KarisCompress(hist));

        // Variance-intersection clamp: tighter of [mu - gamma*sigma, mu + gamma*sigma] and 3x3 min/max.
        // Prevents BOTH spline ringing/smearing and variance-collapse flicker.
        float motionT = saturate(motionPx * 0.15);
        float gamma = lerp(1.00, 0.75, motionT);
        float3 aabbMin = max(boxMin, m1 - gamma * sigma);
        float3 aabbMax = min(boxMax, m1 + gamma * sigma);
        float3 histClippedK = YCoCgToRgb(ClipToAabb(aabbMin, aabbMax, histYcc));

        // Exponential motion drop-off: crisp & ghost-free during fast pans/driving without smearing,
        // while keeping stationary sub-pixel shimmer suppressed.
        float motionWeight = exp(-motionPx * 0.40);
        float lumaCurr = TaaLuma(currK);
        float lumaHist = TaaLuma(histClippedK);
        float lumaDiff = abs(lumaCurr - lumaHist) / max(max(lumaCurr, lumaHist), 0.15);
        float alpha = saturate(g_Taa.Feedback * motionWeight * saturate(1.0 - lumaDiff * 1.25));

        result = KarisExpand(lerp(currK, histClippedK, alpha));
    }

    return float4(max(result, 0.0), 1.0);
}
