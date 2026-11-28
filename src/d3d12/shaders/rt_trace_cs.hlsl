struct RtTriMeta {
    float4 normalFlags;
    float4 albedoEmissive;
};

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

RaytracingAccelerationStructure gScene : register(t0);
Texture2D<float4> gSceneColor : register(t1);
Texture2D<float> gSceneDepth : register(t2);
Texture2D<float2> gMotionVec : register(t3);
StructuredBuffer<RtTriMeta> gTriMeta : register(t4);
Texture2D<float4> gPrevDirect : register(t5);
Texture2D<float4> gPrevRadiance : register(t6);

RWTexture2D<float4> gOutDirect : register(u0);
RWTexture2D<float4> gOutRadiance : register(u1);

uint pcg_hash(uint v) {
    uint state = v * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float rand01(inout uint seed) {
    seed = pcg_hash(seed);
    return float(seed & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

float hash21(float2 p) {
    p = frac(p * float2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return frac(p.x * p.y);
}

float value_noise(float2 p) {
    float2 i = floor(p);
    float2 f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = hash21(i);
    float b = hash21(i + float2(1.0, 0.0));
    float c = hash21(i + float2(0.0, 1.0));
    float d = hash21(i + float2(1.0, 1.0));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}

float fbm2(float2 p) {
    float v = 0.0;
    float a = 0.5;
    for (int i = 0; i < 3; i++) {
        v += a * value_noise(p);
        p = p * 2.07 + float2(13.7, 9.2);
        a *= 0.5;
    }
    return v;
}

void build_basis(float3 n, out float3 t, out float3 b) {
    float3 up = (abs(n.y) < 0.95) ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0);
    t = normalize(cross(up, n));
    b = cross(n, t);
}

float3 sample_cosine_hemi(float3 n, float u1, float u2) {
    float r = sqrt(saturate(u1));
    float phi = 6.2831853 * u2;
    float x = r * cos(phi);
    float y = r * sin(phi);
    float z = sqrt(saturate(1.0 - u1));
    float3 t, b;
    build_basis(n, t, b);
    return normalize(t * x + b * y + n * z);
}

float3 offset_ray(float3 p, float3 n) {
    const float origin_thresh = 1.0 / 32.0;
    const float float_scale = 1.0 / 65536.0;
    const float int_scale = 256.0;
    int3 of_i = int3(int_scale * n);
    float3 p_i = float3(
        asfloat(asint(p.x) + ((p.x < 0.0) ? -of_i.x : of_i.x)),
        asfloat(asint(p.y) + ((p.y < 0.0) ? -of_i.y : of_i.y)),
        asfloat(asint(p.z) + ((p.z < 0.0) ? -of_i.z : of_i.z)));
    return float3(
        abs(p.x) < origin_thresh ? p.x + float_scale * n.x : p_i.x,
        abs(p.y) < origin_thresh ? p.y + float_scale * n.y : p_i.y,
        abs(p.z) < origin_thresh ? p.z + float_scale * n.z : p_i.z);
}

float linearize_depth(float d) {
    float zn = max(gCamPosNear.w, 0.1);
    float zf = max(gCamUpFar.w, zn + 10.0);
    return (zn * zf) / max(zf - d * (zf - zn), 1e-4);
}

float load_depth_uv(float2 uv) {
    int2 dMax = int2(max(int(gSceneDims.z) - 1, 0), max(int(gSceneDims.w) - 1, 0));
    int2 dp = clamp(int2(uv * float2(gSceneDims.zw)), int2(0, 0), dMax);
    return gSceneDepth.Load(int3(dp, 0));
}

float3 load_color_uv(float2 uv) {
    int2 sMax = int2(max(int(gSceneDims.x) - 1, 0), max(int(gSceneDims.y) - 1, 0));
    int2 sp = clamp(int2(uv * float2(gSceneDims.xy)), int2(0, 0), sMax);
    return gSceneColor.Load(int3(sp, 0)).rgb;
}

float3 reconstruct_world(float2 uv, float depth) {
    float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
    float4 wh = mul(clip, gInvViewProj);
    float w = (abs(wh.w) > 1e-5) ? wh.w : (wh.w < 0.0 ? -1e-5 : 1e-5);
    return wh.xyz / w;
}

float compute_fog_vis(float dist) {
    float mode = gFogColorMode.w;
    if (mode < 0.5) {
        return saturate(1.0 - smoothstep(4500.0, 18000.0, dist));
    }
    if (mode > 2.5) {
        float f = (gFogParams.y - dist) / max(gFogParams.y - gFogParams.x, 1.0);
        return saturate(f);
    }
    if (mode > 1.5) {
        float x = gFogParams.z * dist;
        return saturate(exp(-(x * x)));
    }
    return saturate(exp(-gFogParams.z * dist));
}

bool trace_shadow_occluded(float3 origin, float3 dir, float tmin, float tmax, uint mask) {
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = tmin;
    ray.TMax = tmax;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(gScene, RAY_FLAG_NONE, mask, ray);
    q.Proceed();
    return (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT);
}

bool trace_ao_dist(float3 origin, float3 dir, float tmin, float tmax, uint mask, out float hitT) {
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = tmin;
    ray.TMax = tmax;
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(gScene, RAY_FLAG_NONE, mask, ray);
    q.Proceed();
    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
        hitT = q.CommittedRayT();
        return true;
    }
    hitT = tmax;
    return false;
}

bool trace_closest(float3 origin, float3 dir, float tmin, float tmax, uint mask, out float hitT, out uint metaIdx) {
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = tmin;
    ray.TMax = tmax;
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(gScene, RAY_FLAG_NONE, mask, ray);
    q.Proceed();
    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
        hitT = q.CommittedRayT();
        metaIdx = q.CommittedInstanceID() + q.CommittedPrimitiveIndex();
        return true;
    }
    hitT = tmax;
    metaIdx = 0u;
    return false;
}

float3 shade_hit_point(float3 hitPos, float3 hitN, float3 albedo, float emissive, bool castShadow, uint solidMask) {
    float3 rad = albedo * (0.018 + emissive * 1.15);
    float3 toF = gFlashPosInt.xyz - hitPos;
    float dF = length(toF);
    if (gFlashPosInt.w > 0.02 && dF > 30.0 && dF < 14000.0) {
        float3 lF = toF / dF;
        float ndl = saturate(dot(hitN, lF));
        float cosA = dot(-lF, gFlashDirCone.xyz);
        float cone = smoothstep(gFlashDirCone.w, gFlashColorInner.w, cosA);
        if (ndl > 0.005 && cone > 0.005) {
            float att = 1.0 / (1.0 + (dF * 0.00062) * (dF * 0.00062));
            float vis = 1.0;
            if (castShadow && dF > 220.0) {
                float3 sOrg = offset_ray(hitPos, hitN) + hitN * 8.0;
                vis = trace_shadow_occluded(sOrg, lF, 6.0, max(12.0, dF - 180.0), solidMask) ? 0.15 : 1.0;
            }
            rad += albedo * gFlashColorInner.rgb * (ndl * cone * att * gFlashPosInt.w * 1.15 * vis);
        }
    }
    for (int i = 0; i < 4; i++) {
        if (gExtraLightCol[i].w < 0.5) continue;
        float3 toL = gExtraLightPos[i].xyz - hitPos;
        float dL = length(toL);
        float rng = max(gExtraLightPos[i].w, 500.0);
        if (dL < rng && dL > 10.0) {
            float3 lL = toL / dL;
            float ndl = saturate(dot(hitN, lL));
            float att = saturate(1.0 - dL / rng);
            rad += albedo * gExtraLightCol[i].rgb * (ndl * att * att * 0.65);
        }
    }
    return rad;
}

float3 sample_hit_radiance(float3 hPos, float3 hN, float3 albedo, float emissive, bool castShadow, uint solidMask) {
    float4 hc = mul(float4(hPos, 1.0), gViewProj);
    if (hc.w > 1.0) {
        float2 hNdc = hc.xy / hc.w;
        float hZ = hc.z / hc.w;
        float2 hUV = float2(hNdc.x * 0.5 + 0.5, 0.5 - hNdc.y * 0.5);
        if (hUV.x > 0.005 && hUV.x < 0.995 && hUV.y > 0.005 && hUV.y < 0.995 && hZ > 0.0001 && hZ < 0.9999) {
            float sd = load_depth_uv(hUV);
            float linHit = linearize_depth(hZ);
            float linBuf = linearize_depth(sd);
            float relDiff = abs(linHit - linBuf) / max(linHit, 1.0);
            if (relDiff < 0.12) {
                float edgeFade = saturate(min(min(hUV.x, 1.0 - hUV.x), min(hUV.y, 1.0 - hUV.y)) * 14.0);
                float3 screenCol = load_color_uv(hUV);
                if (edgeFade > 0.98) return screenCol;
                float3 fbCol = shade_hit_point(hPos, hN, albedo, emissive, castShadow, solidMask);
                return lerp(fbCol, screenCol, edgeFade);
            }
        }
    }
    return shade_hit_point(hPos, hN, albedo, emissive, castShadow, solidMask);
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint W = gDimsFlags.x;
    uint H = gDimsFlags.y;
    if (tid.x >= W || tid.y >= H) return;

    int2 pix = int2(tid.xy);
    float2 invDims = float2(1.0 / float(W), 1.0 / float(H));
    float2 uvC = (float2(pix) + 0.5) * invDims;
    float dC = load_depth_uv(uvC);
    uint totalTris = gMvecDims.w;
    if (dC >= 0.99992 || dC <= 0.00001 || totalTris == 0u) {
        gOutDirect[pix] = float4(1.0, 1.0, 0.0, 1000.0);
        gOutRadiance[pix] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    float zC = linearize_depth(dC);
    float zCMeters = min(zC * 0.001, 60000.0);
    float3 wC = reconstruct_world(uvC, dC);
    float3 toCam = gCamPosNear.xyz - wC;
    float camDist = length(toCam);
    float3 V = toCam / max(camDist, 1e-4);

    float2 uvL = float2(max(uvC.x - invDims.x, 0.5 * invDims.x), uvC.y);
    float2 uvR = float2(min(uvC.x + invDims.x, 1.0 - 0.5 * invDims.x), uvC.y);
    float2 uvU = float2(uvC.x, max(uvC.y - invDims.y, 0.5 * invDims.y));
    float2 uvD = float2(uvC.x, min(uvC.y + invDims.y, 1.0 - 0.5 * invDims.y));

    float dL = load_depth_uv(uvL);
    float dR = load_depth_uv(uvR);
    float dU = load_depth_uv(uvU);
    float dD = load_depth_uv(uvD);

    float zL = linearize_depth(dL);
    float zR = linearize_depth(dR);
    float zU = linearize_depth(dU);
    float zD = linearize_depth(dD);

    float errR = abs(zR - zC);
    float errL = abs(zC - zL);
    float errD = abs(zD - zC);
    float errU = abs(zC - zU);

    float3 dX = (errR < errL) ? (reconstruct_world(uvR, dR) - wC) : (wC - reconstruct_world(uvL, dL));
    float3 dY = (errD < errU) ? (reconstruct_world(uvD, dD) - wC) : (wC - reconstruct_world(uvU, dU));

    float3 N = cross(dX, dY);
    float nLen = length(N);
    N = (nLen > 1e-6) ? (N / nLen) : V;
    if (dot(N, V) < 0.0) N = -N;

    float minErrX = min(errL, errR) / max(zC, 1.0);
    float minErrY = min(errU, errD) / max(zC, 1.0);
    float edgeDisc = max(minErrX, minErrY);
    float validN = (nLen > 1e-5) ? saturate(1.0 - (edgeDisc - 0.032) / 0.045) : 0.0;

    float fogVis = compute_fog_vis(camDist);
    float worldBias = clamp(zC * 0.0022, 4.0, 22.0);
    float3 rayOrg = offset_ray(wC, N) + N * worldBias;

    uint seed = pcg_hash(tid.x * 1973u + tid.y * 9277u + gDimsFlags.z * 26699u + 1337u);
    uint flags = gDimsFlags.w;
    bool doShadows = (flags & 1u) != 0u;
    bool doAO      = (flags & 2u) != 0u;
    bool doRefl    = (flags & 4u) != 0u;
    bool doPT      = (flags & 8u) != 0u;
    uint solidMask = (gMvecDims.z > 0u) ? 0x01u : 0x03u;

    float shadowVis = 1.0;
    if ((doShadows || doPT) && gFlashPosInt.w > 0.02 && fogVis > 0.02 && validN > 0.05) {
        float3 flashTarget = gFlashPosInt.xyz + gFlashDirCone.xyz * 65.0;
        float3 toF = flashTarget - wC;
        float distF = length(toF);
        float3 dirF = toF / max(distF, 1.0);
        float ndl = saturate(dot(N, dirF));
        float cosA = dot(-dirF, gFlashDirCone.xyz);
        float cone = smoothstep(gFlashDirCone.w - 0.06, gFlashColorInner.w, cosA);
        if (cone > 0.01 && ndl > 0.03 && distF > 200.0 && distF < 15000.0) {
            float3 lt, lb;
            build_basis(dirF, lt, lb);
            float diskR = 26.0;
            float baseAng = rand01(seed) * 6.2831853;
            float unocc = 0.0;
            const int kShadowSamples = 2;
            for (int s = 0; s < kShadowSamples; s++) {
                float rad = sqrt((float(s) + 0.5) / float(kShadowSamples)) * diskR;
                float ang = baseAng + float(s) * 2.3999632;
                float3 target = flashTarget + (lt * cos(ang) + lb * sin(ang)) * rad;
                float3 svec = target - rayOrg;
                float sdist = length(svec);
                float3 sdir = svec / max(sdist, 1.0);
                float tmax = max(12.0, sdist - 165.0);
                if (!trace_shadow_occluded(rayOrg, sdir, 5.0, tmax, solidMask)) {
                    unocc += 1.0;
                }
            }
            float rawVis = unocc / float(kShadowSamples);
            shadowVis = lerp(1.0, rawVis, cone * fogVis * validN);
        }
    }

    float aoVis = 1.0;
    if (doAO && fogVis > 0.02 && validN > 0.05) {
        float aoRad = 420.0;
        float minHit = max(5.0, worldBias * 0.55);
        float occ = 0.0;
        const int kAoSamples = 2;
        for (int s = 0; s < kAoSamples; s++) {
            float u1 = (float(s) + rand01(seed)) / float(kAoSamples);
            float u2 = rand01(seed);
            float3 dir = sample_cosine_hemi(N, u1, u2);
            float ht;
            if (trace_ao_dist(rayOrg, dir, minHit, aoRad, solidMask, ht)) {
                float w = saturate(1.0 - ht / aoRad);
                occ += pow(w, 1.6);
            }
        }
        aoVis = lerp(1.0, saturate(1.0 - (occ / float(kAoSamples)) * 0.95), fogVis * validN);
    }

    float3 radOut = float3(0.0, 0.0, 0.0);
    float radWeight = 0.0;
    float3 worldUp = normalize(gCamUpFar.xyz);
    float floorMask = smoothstep(0.80, 0.94, dot(N, worldUp)) * fogVis * validN;

    if (doRefl && floorMask > 0.02) {
        float wetNoise = fbm2(wC.xz * 0.00115);
        float wetness = smoothstep(0.36, 0.74, wetNoise);
        float rough = lerp(0.18, 0.035, wetness);
        float3 R = reflect(-V, N);
        float3 rt, rb;
        build_basis(R, rt, rb);
        float jr = sqrt(rand01(seed)) * rough;
        float ja = 6.2831853 * rand01(seed);
        float3 rDir = normalize(R + (rt * cos(ja) + rb * sin(ja)) * jr);
        if (dot(rDir, N) > 0.02) {
            float ht;
            uint mid;
            if (trace_closest(rayOrg, rDir, max(8.0, worldBias * 0.8), 11000.0, 0x03u, ht, mid)) {
                uint clampedIdx = min(mid, totalTris - 1u);
                RtTriMeta m = gTriMeta[clampedIdx];
                float3 hPos = rayOrg + rDir * ht;
                float3 hN = normalize(m.normalFlags.xyz);
                if (dot(hN, -rDir) < 0.0) hN = -hN;
                float3 hitRad = sample_hit_radiance(hPos, hN, m.albedoEmissive.rgb, m.albedoEmissive.a, false, solidMask);
                float hitFog = compute_fog_vis(camDist + ht);
                hitRad = lerp(gFogColorMode.rgb * 0.12, hitRad, hitFog);
                float ndv = saturate(dot(N, V));
                float fresnel = lerp(0.035, 0.72, pow(1.0 - ndv, 5.0));
                float distFade = saturate(1.0 - ht / 10000.0);
                radOut = hitRad;
                radWeight = saturate(fresnel * floorMask * (0.22 + 0.78 * wetness) * distFade);
            }
        }
    }

    if (doPT && fogVis > 0.02 && validN > 0.05) {
        float3 giAccum = float3(0.0, 0.0, 0.0);
        const int kPtPaths = 1;
        for (int p = 0; p < kPtPaths; p++) {
            float3 curOrg = rayOrg;
            float3 curN = N;
            float3 throughput = float3(1.0, 1.0, 1.0);
            for (int b = 0; b < 2; b++) {
                float3 bDir = sample_cosine_hemi(curN, rand01(seed), rand01(seed));
                float ht;
                uint mid;
                if (!trace_closest(curOrg, bDir, 10.0, 8500.0, 0x03u, ht, mid)) break;
                uint clampedIdx = min(mid, totalTris - 1u);
                RtTriMeta m = gTriMeta[clampedIdx];
                float3 hPos = curOrg + bDir * ht;
                float3 hN = normalize(m.normalFlags.xyz);
                if (dot(hN, -bDir) < 0.0) hN = -hN;
                float3 directHit = sample_hit_radiance(hPos, hN, m.albedoEmissive.rgb, m.albedoEmissive.a, (b == 0), solidMask);
                float bFog = compute_fog_vis(ht);
                giAccum += throughput * directHit * bFog;
                throughput *= saturate(m.albedoEmissive.rgb) * 0.62;
                curOrg = offset_ray(hPos, hN) + hN * 10.0;
                curN = hN;
            }
        }
        float3 ptGi = (giAccum / float(kPtPaths)) * fogVis * validN;
        radOut = radOut * radWeight + ptGi;
        radWeight = max(radWeight, 0.01);
    }

    gOutDirect[pix] = float4(shadowVis, aoVis, floorMask, zCMeters);
    gOutRadiance[pix] = float4(radOut, radWeight);
}
