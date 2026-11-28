cbuffer RtConstants : register(b0) {
    row_major float4x4 gInvViewProj;
    row_major float4x4 gViewProj;
    float4 gCamPosNear;
    float4 gCamUpFar;
    float4 gFlashPosInt;
    float4 gFlashDirCone;
    float4 gFlashColorInner;
    float4 gFogColorMode;
    float4 gFogParams;
    float4 gExtraLightPos[4];
    float4 gExtraLightCol[4];
    uint4 gDimsFlags;
    uint4 gSceneDims;
    uint4 gMvecDims;
    float4 gStrengths;
};

Texture2D<float4> gSceneColor : register(t1);
Texture2D<float> gSceneDepth : register(t2);
Texture2D<float4> gDenoisedDirect : register(t5);
Texture2D<float4> gDenoisedRadiance : register(t6);

RWTexture2D<float4> gOutColor : register(u0);

float linearize_depth_m(float d) {
    float zn = max(gCamPosNear.w, 0.1);
    float zf = max(gCamUpFar.w, zn + 10.0);
    float zmm = (zn * zf) / max(zf - d * (zf - zn), 1e-4);
    return min(zmm * 0.001, 60000.0);
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint SW = gSceneDims.x;
    uint SH = gSceneDims.y;
    if (tid.x >= SW || tid.y >= SH) return;

    int2 pix = int2(tid.xy);
    float4 src = gSceneColor.Load(int3(pix, 0));

    uint TW = gDimsFlags.x;
    uint TH = gDimsFlags.y;
    float2 uv = (float2(pix) + 0.5) / float2(SW, SH);

    int2 dMax = int2(max(int(gSceneDims.z) - 1, 0), max(int(gSceneDims.w) - 1, 0));
    int2 dp = clamp(int2(uv * float2(gSceneDims.zw)), int2(0, 0), dMax);
    float dRaw = gSceneDepth.Load(int3(dp, 0));
    float zMeters = (dRaw >= 0.99992 || dRaw <= 0.00001) ? 1000.0 : linearize_depth_m(dRaw);

    float4 dInfo;
    float4 rInfo;
    if (TW == SW && TH == SH) {
        dInfo = gDenoisedDirect.Load(int3(pix, 0));
        rInfo = gDenoisedRadiance.Load(int3(pix, 0));
    } else {
        float2 tf = uv * float2(TW, TH) - 0.5;
        int2 t0 = int2(floor(tf));
        float2 fr = frac(tf);
        int2 tMax = int2(int(TW) - 1, int(TH) - 1);
        int2 c00 = clamp(t0,               int2(0, 0), tMax);
        int2 c10 = clamp(t0 + int2(1, 0),  int2(0, 0), tMax);
        int2 c01 = clamp(t0 + int2(0, 1),  int2(0, 0), tMax);
        int2 c11 = clamp(t0 + int2(1, 1),  int2(0, 0), tMax);

        float4 d00 = gDenoisedDirect.Load(int3(c00, 0));
        float4 d10 = gDenoisedDirect.Load(int3(c10, 0));
        float4 d01 = gDenoisedDirect.Load(int3(c01, 0));
        float4 d11 = gDenoisedDirect.Load(int3(c11, 0));

        float4 r00 = gDenoisedRadiance.Load(int3(c00, 0));
        float4 r10 = gDenoisedRadiance.Load(int3(c10, 0));
        float4 r01 = gDenoisedRadiance.Load(int3(c01, 0));
        float4 r11 = gDenoisedRadiance.Load(int3(c11, 0));

        float zTol = max(zMeters * 0.045, 0.02);
        float w00 = (1.0 - fr.x) * (1.0 - fr.y) * exp(-abs(d00.w - zMeters) / zTol);
        float w10 = fr.x         * (1.0 - fr.y) * exp(-abs(d10.w - zMeters) / zTol);
        float w01 = (1.0 - fr.x) * fr.y         * exp(-abs(d01.w - zMeters) / zTol);
        float w11 = fr.x         * fr.y         * exp(-abs(d11.w - zMeters) / zTol);

        float wSum = w00 + w10 + w01 + w11;
        if (wSum > 1e-4) {
            float iw = 1.0 / wSum;
            dInfo = (d00 * w00 + d10 * w10 + d01 * w01 + d11 * w11) * iw;
            rInfo = (r00 * w00 + r10 * w10 + r01 * w01 + r11 * w11) * iw;
        } else {
            int2 tc = clamp(int2(uv * float2(TW, TH)), int2(0, 0), tMax);
            dInfo = gDenoisedDirect.Load(int3(tc, 0));
            rInfo = gDenoisedRadiance.Load(int3(tc, 0));
        }
    }

    uint flags = gDimsFlags.w;
    uint dbg = (flags >> 8u) & 7u;
    if (dbg == 1u) {
        gOutColor[pix] = float4(dInfo.xxx, 1.0);
        return;
    }
    if (dbg == 2u) {
        gOutColor[pix] = float4(dInfo.yyy, 1.0);
        return;
    }
    if (dbg == 3u) {
        gOutColor[pix] = float4(saturate(rInfo.rgb * (0.35 + rInfo.a * 1.5)), 1.0);
        return;
    }

    if (zMeters >= 999.0) {
        gOutColor[pix] = src;
        return;
    }

    float3 col = src.rgb;
    bool doShadows = (flags & 1u) != 0u;
    bool doAO      = (flags & 2u) != 0u;
    bool doRefl    = (flags & 4u) != 0u;
    bool doPT      = (flags & 8u) != 0u;

    if (doShadows || doPT) {
        float sVis = saturate(dInfo.x);
        float sMod = lerp(0.32, 1.0, sVis);
        col *= lerp(1.0, sMod, saturate(gStrengths.x));
    }

    if (doAO) {
        float aVis = saturate(dInfo.y);
        float aMod = lerp(0.42, 1.0, aVis);
        col *= lerp(1.0, aMod, saturate(gStrengths.y));
    }

    if (doPT) {
        float3 gi = rInfo.rgb;
        float3 combined = col + gi * 0.38;
        col = combined / (1.0 + combined * 0.16);
    } else if (doRefl) {
        float rw = saturate(rInfo.a * gStrengths.z);
        float3 refl = rInfo.rgb / (1.0 + rInfo.rgb * 0.35);
        col = lerp(col, refl, rw * 0.65) + refl * (rw * 0.12);
    }

    gOutColor[pix] = float4(saturate(col), src.a);
}
