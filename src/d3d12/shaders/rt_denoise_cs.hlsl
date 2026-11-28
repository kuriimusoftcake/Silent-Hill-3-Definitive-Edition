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

Texture2D<float4> gCurDirect : register(t1);
Texture2D<float> gSceneDepth : register(t2);
Texture2D<float2> gMotionVec : register(t3);
Texture2D<float4> gCurRadiance : register(t4);
Texture2D<float4> gPrevDirect : register(t5);
Texture2D<float4> gPrevRadiance : register(t6);

RWTexture2D<float4> gOutDirect : register(u0);
RWTexture2D<float4> gOutRadiance : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint W = gDimsFlags.x;
    uint H = gDimsFlags.y;
    if (tid.x >= W || tid.y >= H) return;

    int2 pix = int2(tid.xy);
    float4 cDir = gCurDirect.Load(int3(pix, 0));
    float4 cRad = gCurRadiance.Load(int3(pix, 0));
    float zC = cDir.w;

    if (zC >= 999.0) {
        gOutDirect[pix] = float4(1.0, 1.0, 0.0, zC);
        gOutRadiance[pix] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float4 sumDir = cDir * 4.0;
    float4 sumRad = cRad * 4.0;
    float wSum = 4.0;
    float4 minDir = cDir;
    float4 maxDir = cDir;
    float4 minRad = cRad;
    float4 maxRad = cRad;

    static const int2 kOffsets[12] = {
        int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1),
        int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1),
        int2(-2, 0), int2(2, 0), int2(0, -2), int2(0, 2)
    };
    static const float kKernel[12] = {
        2.0, 2.0, 2.0, 2.0,
        1.2, 1.2, 1.2, 1.2,
        0.7, 0.7, 0.7, 0.7
    };

    float zScale = max(zC * 0.030, 0.012);
    int2 maxP = int2(int(W) - 1, int(H) - 1);

    for (int i = 0; i < 12; i++) {
        int2 np = clamp(pix + kOffsets[i], int2(0, 0), maxP);
        float4 nDir = gCurDirect.Load(int3(np, 0));
        float4 nRad = gCurRadiance.Load(int3(np, 0));
        float dz = abs(nDir.w - zC) / zScale;
        float w = exp(-dz * dz * 1.4) * kKernel[i];
        sumDir += nDir * w;
        sumRad += nRad * w;
        wSum += w;
        if (i < 8 && w > 0.25) {
            minDir = min(minDir, nDir);
            maxDir = max(maxDir, nDir);
            minRad = min(minRad, nRad);
            maxRad = max(maxRad, nRad);
        }
    }

    float4 spDir = sumDir / wSum;
    float4 spRad = sumRad / wSum;
    spDir.w = zC;

    bool cut = (gDimsFlags.w & 16u) != 0u;
    bool ptOn = (gDimsFlags.w & 8u) != 0u;
    if (cut) {
        gOutDirect[pix] = spDir;
        gOutRadiance[pix] = spRad;
        return;
    }

    float2 uv = (float2(pix) + 0.5) / float2(W, H);
    int2 mvMax = int2(max(int(gMvecDims.x) - 1, 0), max(int(gMvecDims.y) - 1, 0));
    int2 mvPix = clamp(int2(uv * float2(gMvecDims.xy)), int2(0, 0), mvMax);
    float2 mvRaw = gMotionVec.Load(int3(mvPix, 0));
    float2 mvTrace = mvRaw * (float2(W, H) / max(float2(gMvecDims.xy), float2(1.0, 1.0)));
    float2 prevPix = float2(pix) + mvTrace;

    if (prevPix.x < 1.0 || prevPix.y < 1.0 || prevPix.x >= float(W) - 2.0 || prevPix.y >= float(H) - 2.0) {
        gOutDirect[pix] = spDir;
        gOutRadiance[pix] = spRad;
        return;
    }

    int2 p0 = int2(prevPix);
    float2 f = frac(prevPix);
    int2 p1 = min(p0 + int2(1, 0), maxP);
    int2 p2 = min(p0 + int2(0, 1), maxP);
    int2 p3 = min(p0 + int2(1, 1), maxP);

    float4 hD = lerp(
        lerp(gPrevDirect.Load(int3(p0, 0)), gPrevDirect.Load(int3(p1, 0)), f.x),
        lerp(gPrevDirect.Load(int3(p2, 0)), gPrevDirect.Load(int3(p3, 0)), f.x), f.y);
    float4 hR = lerp(
        lerp(gPrevRadiance.Load(int3(p0, 0)), gPrevRadiance.Load(int3(p1, 0)), f.x),
        lerp(gPrevRadiance.Load(int3(p2, 0)), gPrevRadiance.Load(int3(p3, 0)), f.x), f.y);

    float relZ = abs(hD.w - zC) / max(zC, 0.05);
    float blend = ptOn ? 0.12 : 0.18;
    if (relZ > 0.06) blend = 0.90;

    float4 clampD = clamp(hD, minDir - 0.05, maxDir + 0.05);
    float4 clampR = clamp(hR, minRad * 0.78 - 0.015, maxRad * 1.28 + 0.02);

    float4 outD = lerp(clampD, spDir, blend);
    outD.w = zC;
    float4 outR = lerp(clampR, spRad, blend);

    gOutDirect[pix] = outD;
    gOutRadiance[pix] = outR;
}
