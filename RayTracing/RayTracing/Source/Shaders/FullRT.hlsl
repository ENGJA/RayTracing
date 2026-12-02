#include "PBR.hlsli"

static const float kConst = 1.0f;      // Prevents singularity at d=0
static const float kLinear = 0.0f;     // No artificial dampening
static const float kQuadratic = 1.0f;  // Physical Inverse Square Law
static const uint  kVertexStride = 56; // Pos(12) + Norm(12) + UV(8) + Tan(16) + Mat(8)

// ===============================================================================================
// --- GLOBAL RESOURCES (Space 0) ---
// ===============================================================================================

// Group A: Outputs
RWTexture2D<float4> gOutColor          : register(u0); // Final Color
RWTexture2D<float4> gOutAlbedo         : register(u1); // Base Color
RWTexture2D<float4> gOutAlbedoSpecular : register(u2); // F0

// Group B: G-Buffer Data
RWTexture2D<float4> gOutNormal   : register(u3);
RWTexture2D<float4> gOutEmissive : register(u4);
RWTexture2D<float2> gOutMaterial : register(u5);
RWTexture2D<float>  gOutDepth    : register(u6);

RaytracingAccelerationStructure gScene  : register(t5);
StructuredBuffer<Light>         gLights : register(t6);

cbuffer FrameCB : register(b0)
{
    float4x4 vpMatrix;
    float4x4 invViewProj;

    float3 viewPos;
    int    numLights;

    int numPointLights;
    int frameCount;
    int shadowsEnabled;
    int reflectionsEnabled;

    int maxReflectionDepth;
    int maxTransparentDepth;
    int risCandidates;
    int shadowRays;

    float  nearZ;
    float  farZ;
    float2 _pad0;
};

// ===============================================================================================
// --- LOCAL RESOURCES (Space 1 - From SBT) ---
// ===============================================================================================

ByteAddressBuffer gIndices  : register(t0, space1);
ByteAddressBuffer gVertices : register(t1, space1);

cbuffer MaterialCB : register(b0, space1)
{
    float4 gBaseColorFactor;
    float  gMetalnessFactor;
    float  gRoughnessFactor;
    float  gAlphaCutoff;
    float  gTransmissionFactor;

    float4 gEmissiveFactor;

    float  gIOR;
    float  gAttenuationDistance;
    float2 _Pad1;
    float4 gAttenuationColor;
};

Texture2D gAlbedoMap    : register(t2, space1);
Texture2D gMetalnessMap : register(t3, space1);
Texture2D gRoughnessMap : register(t4, space1);
Texture2D gNormalMap    : register(t5, space1);
Texture2D gEmissiveMap  : register(t6, space1);

SamplerState gSampler : register(s0);

// ===============================================================================================
// --- PAYLOADS & STRUCTURES ---
// ===============================================================================================

struct RayPayload
{
    float3 color;
    uint   reflectionDepth;
    uint   transparentDepth;
    float  hitT; // -1.0 if miss

    float3 dDdx; // Change in ray direction per pixel X
    float3 dDdy; // Change in ray direction per pixel Y

    float4 blendAlbedo;
    float3 blendDiffuse;
    float3 blendF0;
    float2 blendMaterial;

    float minDecalT;
};

struct ShadowPayload
{
    bool isVisible;
};

struct VertexAttributes
{
    float3 normal;
    float4 tangent;
    float2 uv;
};

struct SurfaceData
{
    float3 albedo;
    float  alpha;
    float  metalness;
    float  roughness;
    float3 emissive;
    float3 normal;
    float3 F0;
    float  transmission;
};

RayPayload CreateRayPayload(uint reflectionDepth, uint transparentDepth, float3 dDdx, float3 dDdy)
{
    RayPayload payload;
    payload.color = float3(0, 0, 0);
    payload.reflectionDepth = reflectionDepth;
    payload.transparentDepth = transparentDepth;
    payload.hitT = 0.0f;
    payload.dDdx = dDdx;
    payload.dDdy = dDdy;
    payload.blendAlbedo = float4(0, 0, 0, 0);
    payload.blendDiffuse = float3(0, 0, 0);
    payload.blendF0 = float3(0, 0, 0);
    payload.blendMaterial = float2(0, 0);
    payload.minDecalT = 1e20f;
    return payload;
}

// ===============================================================================================
// --- RANDOM NUMBER GENERATION & SAMPLING ---
// ===============================================================================================

uint initRand(uint val0, uint val1, uint backoff = 16)
{
    uint v0 = val0, v1 = val1, s0 = 0;
    for (uint n = 0; n < backoff; n++)
    {
        s0 += 0x9e3779b9;
        v0 += ((v1 << 4) + 0xa341316c) ^ (v1 + s0) ^ ((v1 >> 5) + 0xc8013ea4);
        v1 += ((v0 << 4) + 0xad90777d) ^ (v0 + s0) ^ ((v0 >> 5) + 0x7e95761e);
    }
    return v0;
}

float nextRand(inout uint s)
{
    s = (1664525u * s + 1013904223u);
    return float(s & 0x00FFFFFF) / float(0x01000000);
}

float3 GetConeSample(inout uint seed, float3 L, float spreadAngle)
{
    float r1 = nextRand(seed);
    float r2 = nextRand(seed);

    float z = 1.0f - r2 * (1.0f - cos(spreadAngle));
    float phi = 6.2831853f * r1;
    float sinTheta = sqrt(1.0f - z * z);
    float3 d = float3(cos(phi) * sinTheta, sin(phi) * sinTheta, z);

    // Orthonormal basis around L
    float3 up = abs(L.z) < 0.999f ? float3(0, 0, 1) : float3(1, 0, 0);
    float3 tangent = normalize(cross(up, L));
    float3 bitangent = cross(L, tangent);

    return d.x * tangent + d.y * bitangent + d.z * L;
}

// ===============================================================================================
// --- GEOMETRY, VERTEX FETCHING & RAY DIFFERENTIALS ---
// ===============================================================================================

float3 GetBarycentrics(float2 attrBary)
{
    return float3(1.0f - attrBary.x - attrBary.y, attrBary.x, attrBary.y);
}

float3 ComputeCameraRayDir(float2 uv)
{
    float2 ndc = uv * 2.0f - 1.0f;
    ndc.y = -ndc.y;
    float4 target = mul(invViewProj, float4(ndc, 1.0f, 1.0f));
    return normalize(target.xyz / target.w - viewPos);
}

float2 GetHitUV(uint triangleIndex, float3 bary)
{
    uint3 idx = gIndices.Load3(triangleIndex * 3 * 4);

    float2 uv0 = asfloat(gVertices.Load2(idx.x * kVertexStride + 24));
    float2 uv1 = asfloat(gVertices.Load2(idx.y * kVertexStride + 24));
    float2 uv2 = asfloat(gVertices.Load2(idx.z * kVertexStride + 24));

    return uv0 * bary.x + uv1 * bary.y + uv2 * bary.z;
}

VertexAttributes GetHitSurface(uint triangleIndex, float3 bary)
{
    uint3 idx = gIndices.Load3(triangleIndex * 3 * 4);

    // Normals (Offset 12)
    float3 n0 = asfloat(gVertices.Load3(idx.x * kVertexStride + 12));
    float3 n1 = asfloat(gVertices.Load3(idx.y * kVertexStride + 12));
    float3 n2 = asfloat(gVertices.Load3(idx.z * kVertexStride + 12));

    // UVs (Offset 24)
    float2 uv0 = asfloat(gVertices.Load2(idx.x * kVertexStride + 24));
    float2 uv1 = asfloat(gVertices.Load2(idx.y * kVertexStride + 24));
    float2 uv2 = asfloat(gVertices.Load2(idx.z * kVertexStride + 24));

    // Tangents (Offset 32)
    float4 t0 = asfloat(gVertices.Load4(idx.x * kVertexStride + 32));
    float4 t1 = asfloat(gVertices.Load4(idx.y * kVertexStride + 32));
    float4 t2 = asfloat(gVertices.Load4(idx.z * kVertexStride + 32));

    VertexAttributes attr;
    attr.normal = normalize(n0 * bary.x + n1 * bary.y + n2 * bary.z);
    attr.uv = uv0 * bary.x + uv1 * bary.y + uv2 * bary.z;
    attr.tangent = t0 * bary.x + t1 * bary.y + t2 * bary.z;
    return attr;
}

float3 CalculateNormal(float3 N, float4 tangent, float3 normalSample)
{
    if (dot(tangent.xyz, tangent.xyz) < 0.001f)
    {
        return N;
    }

    float3 tangentNormal = normalSample * 2.0f - 1.0f;
    float3 T = normalize(tangent.xyz - dot(tangent.xyz, N) * N);
    float3 B = cross(N, T) * tangent.w;
    float3x3 TBN = float3x3(T, B, N);

    return normalize(mul(tangentNormal, TBN));
}

void ComputeGradients(
    uint triangleIndex,
    float3 dDdx, float3 dDdy,
    float3 D, float t,
    out float2 dUVdx, out float2 dUVdy)
{
    uint3 idx = gIndices.Load3(triangleIndex * 3 * 4);

    float3 p0 = asfloat(gVertices.Load3(idx.x * kVertexStride));
    float3 p1 = asfloat(gVertices.Load3(idx.y * kVertexStride));
    float3 p2 = asfloat(gVertices.Load3(idx.z * kVertexStride));

    float2 uv0 = asfloat(gVertices.Load2(idx.x * kVertexStride + 24));
    float2 uv1 = asfloat(gVertices.Load2(idx.y * kVertexStride + 24));
    float2 uv2 = asfloat(gVertices.Load2(idx.z * kVertexStride + 24));

    // Surface edges
    float3 dp1 = p1 - p0;
    float3 dp2 = p2 - p0;
    float2 du1 = uv1 - uv0;
    float2 du2 = uv2 - uv0;

    float3 faceNormal = normalize(cross(dp1, dp2));

    // Project ray differentials onto surface plane: dP = t * dD - D * (dot(N, t*dD) / dot(N, D))
    float NdotD = dot(faceNormal, D);
    if (abs(NdotD) < 1e-6f)
    {
        NdotD = (NdotD >= 0 ? 1e-6f : -1e-6f);
    }

    float3 dPdx = t * dDdx - D * (dot(faceNormal, t * dDdx) / NdotD);
    float3 dPdy = t * dDdy - D * (dot(faceNormal, t * dDdy) / NdotD);

    // Solve least squares for dP = k1 * dp1 + k2 * dp2 -> dUV = k1 * du1 + k2 * du2
    float dot11 = dot(dp1, dp1);
    float dot12 = dot(dp1, dp2);
    float dot22 = dot(dp2, dp2);
    float det = dot11 * dot22 - dot12 * dot12;
    float invDet = (abs(det) < 1e-20f) ? 0.0f : 1.0f / det;

    float dot1Pdx = dot(dp1, dPdx);
    float dot2Pdx = dot(dp2, dPdx);
    float k1x = (dot22 * dot1Pdx - dot12 * dot2Pdx) * invDet;
    float k2x = (dot11 * dot2Pdx - dot12 * dot1Pdx) * invDet;
    dUVdx = k1x * du1 + k2x * du2;

    float dot1Pdy = dot(dp1, dPdy);
    float dot2Pdy = dot(dp2, dPdy);
    float k1y = (dot22 * dot1Pdy - dot12 * dot2Pdy) * invDet;
    float k2y = (dot11 * dot2Pdy - dot12 * dot1Pdy) * invDet;
    dUVdy = k1y * du1 + k2y * du2;
}

// ===============================================================================================
// --- MATERIAL SAMPLING & VOLUME ATTENUATION ---
// ===============================================================================================

float3 ApplyVolumeAttenuation(float3 currentThroughput, float hitDistance, float3 attColor, float attDist)
{
    if (attDist >= 10000.0f)
    {
        return currentThroughput;
    }

    // Beer's Law: transmittance = exp(-sigma * distance), sigma = -log(attColor) / attDist
    float3 sigma = -log(max(attColor, 0.0001f)) / max(attDist, 0.0001f);
    return currentThroughput * exp(-sigma * hitDistance);
}

SurfaceData SampleSurfaceMaterial(
    VertexAttributes vert,
    float2 dUVdx, float2 dUVdy,
    RayPayload payload,
    float hitT)
{
    float4 albedoSample   = gAlbedoMap.SampleGrad(gSampler, vert.uv, dUVdx, dUVdy);
    float4 mrSample       = gMetalnessMap.SampleGrad(gSampler, vert.uv, dUVdx, dUVdy);
    float4 emissiveSample = gEmissiveMap.SampleGrad(gSampler, vert.uv, dUVdx, dUVdy);
    float4 normalSample   = gNormalMap.SampleGrad(gSampler, vert.uv, dUVdx, dUVdy);

    SurfaceData surface;
    surface.albedo    = albedoSample.rgb * gBaseColorFactor.rgb;
    surface.alpha     = albedoSample.a * gBaseColorFactor.a;
    surface.metalness = mrSample.b * gMetalnessFactor;
    surface.roughness = max(mrSample.g * gRoughnessFactor, 0.001f);
    surface.emissive  = emissiveSample.rgb * gEmissiveFactor.rgb;
    surface.normal    = CalculateNormal(normalize(vert.normal), vert.tangent, normalSample.rgb);

    float F0_Dielectric = pow((gIOR - 1.0f) / (gIOR + 1.0f), 2.0f);
    surface.F0 = lerp(float3(F0_Dielectric, F0_Dielectric, F0_Dielectric), surface.albedo, surface.metalness);

    // Blend accumulated decals that lie in front of this surface
    if (payload.minDecalT <= hitT)
    {
        float visibility = 1.0f - payload.blendAlbedo.a;
        surface.albedo    = surface.albedo * visibility + payload.blendAlbedo.rgb;
        surface.metalness = surface.metalness * visibility + payload.blendMaterial.y;
        surface.roughness = surface.roughness * visibility + payload.blendMaterial.x;
        surface.F0        = surface.F0 * visibility + payload.blendF0;
    }

    surface.transmission = gTransmissionFactor * (1.0f - surface.metalness);
    return surface;
}

// ===============================================================================================
// --- DIRECT LIGHTING & SHADOWS ---
// ===============================================================================================

float ComputePointAttenuation(float dist)
{
    return 1.0f / (kConst + kLinear * dist + kQuadratic * dist * dist);
}

float EvaluateLightImportance(Light light, float3 worldPos, float3 normal)
{
    float3 toLight = light.position.xyz - worldPos;
    float distSq = dot(toLight, toLight);
    float dist = sqrt(distSq);
    float3 L = toLight / dist;

    float NdotL = max(dot(normal, L), 0.0f);
    float att = ComputePointAttenuation(dist);
    float luminance = dot(light.diffuseColor.rgb, float3(0.2126f, 0.7152f, 0.0722f));

    return luminance * att * NdotL;
}

bool TraceShadowRay(float3 worldPos, float3 normal, float bias, float3 direction, float maxDist)
{
    RayDesc shadowRay;
    shadowRay.Origin = worldPos + normal * bias;
    shadowRay.Direction = direction;
    shadowRay.TMin = 0.01f;
    shadowRay.TMax = maxDist - 0.05f;

    ShadowPayload shadowPayload;
    shadowPayload.isVisible = false;

    TraceRay(
        gScene,
        RAY_FLAG_CULL_BACK_FACING_TRIANGLES | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH,
        0xFF, 0, 1, 1,
        shadowRay, shadowPayload);

    return shadowPayload.isVisible;
}

void EvaluateDirectPBR(
    float3 N, float3 V, float3 L,
    SurfaceData surface,
    float3 lightDiffuse, float3 lightSpecular,
    float scale,
    inout float3 outDiffuseIrradiance, inout float3 outSpecular)
{
    float NdotL = max(dot(N, L), 0.0f);
    float NdotV = max(dot(N, V), 0.0f);

    float3 H = normalize(V + L);
    float3 F = FresnelSchlick(max(dot(H, V), 0.0f), surface.F0);
    float NDF = DistributionGGX(N, H, surface.roughness);
    float G = GeometrySmith(N, V, L, surface.roughness, false);

    float3 kD = (1.0f - F) * (1.0f - surface.metalness);
    float3 diffuseFactor = kD / PI;
    float3 specularFactor = (NDF * G * F) / (4.0f * NdotV * NdotL + 0.001f);

    float factor = NdotL * scale;
    outDiffuseIrradiance += diffuseFactor * lightDiffuse * factor;
    outSpecular += specularFactor * lightSpecular * factor;
}

void EvaluateDirectLightingWithShadows(
    float3 worldPos, float3 V, float bias,
    SurfaceData surface,
    inout uint seed,
    out float3 directDiffuseIrradiance, out float3 directSpecular)
{
    directDiffuseIrradiance = float3(0, 0, 0);
    directSpecular = float3(0, 0, 0);

    // 1. Directional lights
    for (int i = numPointLights; i < numLights; ++i)
    {
        Light light = gLights[i];
        float3 L = normalize(-light.dirType.xyz);

        if (dot(surface.normal, L) > 0.0f)
        {
            if (TraceShadowRay(worldPos, surface.normal, bias, L, 10000.0f))
            {
                EvaluateDirectPBR(
                    surface.normal, V, L, surface,
                    light.diffuseColor.rgb, light.specularColor.rgb, 1.0f,
                    directDiffuseIrradiance, directSpecular);
            }
        }
    }

    // 2. Point lights (RIS Sampling)
    if (numPointLights <= 0)
    {
        return;
    }

    float3 accumDiffuse = float3(0, 0, 0);
    float3 accumSpecular = float3(0, 0, 0);

    for (int lightPass = 0; lightPass < shadowRays; ++lightPass)
    {
        int selectedLightIndex = -1;
        float totalWeight = 0.0f;
        float selectedTargetPdf = 0.0f;

        [loop]
        for (int c = 0; c < risCandidates; ++c)
        {
            int candidateIndex = min(int(nextRand(seed) * float(numPointLights)), numPointLights - 1);
            float weight = EvaluateLightImportance(gLights[candidateIndex], worldPos, surface.normal);

            totalWeight += weight;
            if (nextRand(seed) * totalWeight < weight)
            {
                selectedLightIndex = candidateIndex;
                selectedTargetPdf = weight;
            }
        }

        if (selectedLightIndex != -1 && totalWeight > 0.0f)
        {
            Light light = gLights[selectedLightIndex];

            // Standard RIS Weight formula:
            // W = (1 / TargetPDF_y) * (1/M) * Sum(TargetPDF_xi / SourcePDF_xi)
            // Since SourcePDF is constant (1/N) for all candidates:
            // W = (1 / TargetPDF_y) * (1/M) * (TotalWeight / (1/N))
            // W = (TotalWeight * N) / (M * TargetPDF_y)
            float risWeight = (totalWeight * float(numPointLights)) / (float(risCandidates) * selectedTargetPdf);

            float3 toLight = light.position.xyz - worldPos;
            float dist = length(toLight);
            float3 L_central = toLight / dist;
            float3 L_shadow = GetConeSample(seed, L_central, radians(5.0f));
            float attenuation = ComputePointAttenuation(dist);

            if (dot(surface.normal, L_central) > 0.0f && attenuation > 0.001f)
            {
                if (TraceShadowRay(worldPos, surface.normal, bias, L_shadow, dist))
                {
                    EvaluateDirectPBR(
                        surface.normal, V, L_central, surface,
                        light.diffuseColor.rgb, light.specularColor.rgb, attenuation * risWeight,
                        accumDiffuse, accumSpecular);
                }
            }
        }
    }

    directDiffuseIrradiance += accumDiffuse / float(shadowRays);
    directSpecular += accumSpecular / float(shadowRays);
}

void EvaluateDirectLightingNoShadows(
    float3 worldPos, float3 V,
    SurfaceData surface,
    out float3 directDiffuseIrradiance, out float3 directSpecular)
{
    directDiffuseIrradiance = float3(0, 0, 0);
    directSpecular = float3(0, 0, 0);

    // 1. Point lights
    for (int i = 0; i < numPointLights; ++i)
    {
        Light light = gLights[i];
        float3 toLight = light.position.xyz - worldPos;
        float dist = length(toLight);
        float3 L = toLight / dist;
        float attenuation = ComputePointAttenuation(dist);

        if (dot(surface.normal, L) > 0.0f && attenuation > 0.001f)
        {
            EvaluateDirectPBR(
                surface.normal, V, L, surface,
                light.diffuseColor.rgb, light.specularColor.rgb, attenuation,
                directDiffuseIrradiance, directSpecular);
        }
    }

    // 2. Directional lights
    for (int d = numPointLights; d < numLights; ++d)
    {
        Light light = gLights[d];
        float3 L = normalize(-light.dirType.xyz);

        if (dot(surface.normal, L) > 0.0f)
        {
            EvaluateDirectPBR(
                surface.normal, V, L, surface,
                light.diffuseColor.rgb, light.specularColor.rgb, 1.0f,
                directDiffuseIrradiance, directSpecular);
        }
    }
}

void EvaluateDirectLighting(
    float3 worldPos, float3 V, float bias,
    SurfaceData surface,
    inout uint seed,
    out float3 directDiffuseIrradiance, out float3 directSpecular)
{
    [branch]
    if (shadowsEnabled)
    {
        EvaluateDirectLightingWithShadows(
            worldPos, V, bias, surface, seed,
            directDiffuseIrradiance, directSpecular);
    }
    else
    {
        EvaluateDirectLightingNoShadows(
            worldPos, V, surface,
            directDiffuseIrradiance, directSpecular);
    }
}

// ===============================================================================================
// --- INDIRECT LIGHTING (REFLECTION, TRANSMISSION & ALPHA TRANSPARENCY) ---
// ===============================================================================================

float3 EvaluateReflection(
    float3 worldPos, float3 V, float bias,
    SurfaceData surface,
    RayPayload payload,
    inout uint seed)
{
    [branch]
    if (!reflectionsEnabled || payload.reflectionDepth >= maxReflectionDepth)
    {
        return float3(0, 0, 0);
    }

    float2 Xi = float2(nextRand(seed), nextRand(seed));
    float3 H = ImportanceSampleGGX(Xi, surface.normal, surface.roughness);
    float3 R = normalize(reflect(-V, H));

    if (dot(surface.normal, R) <= 0.0f)
    {
        return float3(0, 0, 0);
    }

    RayDesc ray;
    ray.Origin = worldPos + surface.normal * bias;
    ray.Direction = R;
    ray.TMin = 0.01f;
    ray.TMax = 1000.0f;

    RayPayload reflPayload = CreateRayPayload(
        payload.reflectionDepth + 1,
        payload.transparentDepth,
        reflect(payload.dDdx, surface.normal),
        reflect(payload.dDdy, surface.normal));

    TraceRay(gScene, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0xFF, 0, 1, 0, ray, reflPayload);

    float NdotV = saturate(dot(surface.normal, V));
    float NdotH = saturate(dot(surface.normal, H));
    float VdotH = saturate(dot(V, H));

    float3 F = FresnelSchlick(VdotH, surface.F0);
    float G = GeometrySmith(surface.normal, V, R, surface.roughness, true);

    // Weight = F * G * VdotH / (NdotV * NdotH)
    float3 weight = F * G * VdotH / (NdotV * NdotH + 0.00001f);
    return reflPayload.color * weight;
}

float3 EvaluateTransmission(
    float3 worldPos, float3 V, float bias,
    bool isBackFace,
    SurfaceData surface,
    RayPayload payload,
    inout uint seed)
{
    if (surface.transmission <= 0.0f || payload.transparentDepth >= maxTransparentDepth)
    {
        return float3(0, 0, 0);
    }

    // Air -> Glass on front face, Glass -> Air on back face
    float eta = isBackFace ? gIOR : (1.0f / gIOR);
    float3 N_refract = surface.normal;

    float pdf;
    float2 Xi = float2(nextRand(seed), nextRand(seed));
    float3 H = ImportanceSampleGGX_Transmission(Xi, N_refract, surface.roughness, gIOR, pdf);

    float3 refDir = refract(-V, H, eta);

    if (dot(refDir, refDir) > 0.0f)
    {
        // Standard Refraction
        RayDesc transRay;
        transRay.Origin = worldPos - N_refract * bias; // Bias inwards
        transRay.Direction = normalize(refDir);
        transRay.TMin = 0.001f;
        transRay.TMax = 1000.0f;

        RayPayload transPayload = CreateRayPayload(
            payload.reflectionDepth,
            payload.transparentDepth + 1,
            payload.dDdx,
            payload.dDdy);

        TraceRay(gScene, RAY_FLAG_NONE, 0xFF, 0, 1, 0, transRay, transPayload);

        float3 incomingLight = transPayload.color;

        // Entering medium (front face): apply Beer's Law over distance traveled inside
        if (!isBackFace && transPayload.hitT >= 0.0f)
        {
            incomingLight = ApplyVolumeAttenuation(
                incomingLight, transPayload.hitT, gAttenuationColor.rgb, gAttenuationDistance);
        }

        return incomingLight;
    }

    // Total Internal Reflection (TIR)
    float3 tirDir = reflect(-V, H);

    RayDesc tirRay;
    tirRay.Origin = worldPos + N_refract * bias; // Push along inward normal to stay inside volume
    tirRay.Direction = normalize(tirDir);
    tirRay.TMin = 0.001f;
    tirRay.TMax = 1000.0f;

    RayPayload tirPayload = CreateRayPayload(
        payload.reflectionDepth + 1,
        payload.transparentDepth + 1,
        payload.dDdx,
        payload.dDdy);

    TraceRay(gScene, RAY_FLAG_NONE, 0xFF, 0, 1, 0, tirRay, tirPayload);

    float3 tirColor = tirPayload.color;
    if (isBackFace && tirPayload.hitT >= 0.0f)
    {
        tirColor = ApplyVolumeAttenuation(
            tirColor, tirPayload.hitT, gAttenuationColor.rgb, gAttenuationDistance);
    }

    return tirColor;
}

void BlendAlphaTransparency(
    float3 worldPos,
    float alpha,
    RayPayload payload,
    inout float3 myFinalColor,
    inout float4 myAlbedo,
    inout float3 myDiffuse,
    inout float3 myF0,
    inout float2 myMaterial)
{
    RayDesc transRay;
    transRay.Origin = worldPos + WorldRayDirection() * 0.001f;
    transRay.Direction = WorldRayDirection();
    transRay.TMin = 0.001f;
    transRay.TMax = 1000.0f;

    RayPayload transPayload = CreateRayPayload(
        payload.reflectionDepth,
        payload.transparentDepth + 1,
        payload.dDdx,
        payload.dDdy);

    TraceRay(gScene, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0xFF, 0, 1, 0, transRay, transPayload);

    myFinalColor = lerp(transPayload.color, myFinalColor, alpha);
    myAlbedo     = lerp(transPayload.blendAlbedo, myAlbedo, alpha);
    myDiffuse    = lerp(transPayload.blendDiffuse, myDiffuse, alpha);
    myF0         = lerp(transPayload.blendF0, myF0, alpha);
    myMaterial   = lerp(transPayload.blendMaterial, myMaterial, alpha);
}

void WritePrimaryGBuffer(
    uint2 pixel,
    float4 albedo,
    float3 F0,
    float3 normal,
    float3 emissive,
    float2 material)
{
    gOutAlbedo[pixel]         = albedo;
    gOutAlbedoSpecular[pixel] = float4(F0, 1.0f);
    gOutNormal[pixel]         = float4(normal, 0.0f);
    gOutEmissive[pixel]       = float4(emissive, 1.0f);
    gOutMaterial[pixel]       = material; // Matches DeferredRT.hlsl packing: x=Roughness, y=Metalness
}

// ===============================================================================================
// --- SHADER ENTRY POINTS ---
// ===============================================================================================

// 1. RAY GENERATION
[shader("raygeneration")]
void RayGen()
{
    uint2 pixel = DispatchRaysIndex().xy;
    uint2 dim = DispatchRaysDimensions().xy;

    float2 uv = (pixel + 0.5f) / float2(dim);
    float3 rayDir      = ComputeCameraRayDir(uv);
    float3 rayDirRight = ComputeCameraRayDir(uv + float2(1.0f / dim.x, 0.0f));
    float3 rayDirDown  = ComputeCameraRayDir(uv + float2(0.0f, 1.0f / dim.y));

    RayDesc ray;
    ray.Origin = viewPos;
    ray.Direction = rayDir;
    ray.TMin = nearZ;
    ray.TMax = farZ;

    RayPayload payload = CreateRayPayload(0, 0, rayDirRight - rayDir, rayDirDown - rayDir);

    TraceRay(gScene, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, 0xFF, 0, 1, 0, ray, payload);

    gOutColor[pixel] = float4(payload.color, 1.0f);

    float depth = 1.0f;
    if (payload.hitT >= 0.0f)
    {
        float3 hitWorldPos = ray.Origin + ray.Direction * payload.hitT;
        float4 clipPos = mul(vpMatrix, float4(hitWorldPos, 1.0f));
        depth = clipPos.z / clipPos.w;
    }
    else
    {
        WritePrimaryGBuffer(pixel, float4(0, 0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float3(0, 0, 0), float2(0, 0));
    }

    gOutDepth[pixel] = depth;
}

// 2. MISS SHADERS
[shader("miss")]
void Miss(inout RayPayload payload)
{
    // Simple gradient sky
    float3 rayDir = WorldRayDirection();
    float t = 0.5f * (rayDir.y + 1.0f);
    float3 sky = lerp(float3(0.3f, 0.3f, 0.3f), float3(0.5f, 0.7f, 1.0f), t);

    payload.color = sky;
    payload.hitT = -1.0f;
    payload.blendAlbedo = float4(sky, 1.0f);
    payload.blendDiffuse = float3(0, 0, 0);
    payload.blendF0 = float3(0, 0, 0);
    payload.blendMaterial = float2(0, 0);
}

[shader("miss")]
void ShadowMiss(inout ShadowPayload payload)
{
    payload.isVisible = true;
}

// 3. CLOSEST HIT SHADERS
void DoShading(inout RayPayload payload, in BuiltInTriangleIntersectionAttributes attr, bool isTransparent)
{
    uint2 pixel = DispatchRaysIndex().xy;
    uint triangleIndex = PrimitiveIndex();
    float3 bary = GetBarycentrics(attr.barycentrics);
    bool isBackFace = (HitKind() == HIT_KIND_TRIANGLE_BACK_FACE);

    VertexAttributes vert = GetHitSurface(triangleIndex, bary);
    if (isBackFace)
    {
        vert.normal = -vert.normal;
        vert.tangent.w = -vert.tangent.w;
    }

    float hitT = RayTCurrent();
    float2 dUVdx = 0;
    float2 dUVdy = 0;
    ComputeGradients(triangleIndex, payload.dDdx, payload.dDdy, WorldRayDirection(), hitT, dUVdx, dUVdy);

    SurfaceData surface = SampleSurfaceMaterial(vert, dUVdx, dUVdy, payload, hitT);

    float3 worldPos = WorldRayOrigin() + WorldRayDirection() * hitT;
    float3 V = -WorldRayDirection();
    float NdotV = max(dot(surface.normal, V), 0.0f);

    float distToCamera = length(viewPos - worldPos);
    float bias = 0.001f + distToCamera * 0.002f;
    uint seed = initRand(pixel.x + frameCount * 17, pixel.y + frameCount * 31);

    // Direct & Indirect Lighting
    float3 directDiffuseIrradiance;
    float3 directSpecular;
    EvaluateDirectLighting(worldPos, V, bias, surface, seed, directDiffuseIrradiance, directSpecular);

    float3 reflectedColor   = EvaluateReflection(worldPos, V, bias, surface, payload, seed);
    float3 transmittedColor = EvaluateTransmission(worldPos, V, bias, isBackFace, surface, payload, seed);

    // Combine lobes
    float3 F = FresnelSchlick(NdotV, surface.F0);
    float3 finalDiffuse      = (directDiffuseIrradiance * surface.albedo) * (1.0f - surface.transmission);
    float3 finalTransmission = transmittedColor * surface.albedo * (1.0f - F) * surface.transmission;
    float3 finalSpecular     = directSpecular + reflectedColor;
    float3 myFinalColor      = finalDiffuse + finalTransmission + finalSpecular + surface.emissive;

    float4 myAlbedo   = float4(surface.albedo, surface.alpha);
    float3 myDiffuse  = directDiffuseIrradiance;
    float3 myF0       = surface.F0;
    float2 myMaterial = float2(surface.roughness, surface.metalness);

    // Recursive Alpha Transparency
    if (isTransparent && payload.transparentDepth < maxTransparentDepth && surface.alpha < 1.0f)
    {
        BlendAlphaTransparency(worldPos, surface.alpha, payload, myFinalColor, myAlbedo, myDiffuse, myF0, myMaterial);
    }
    else if (!isTransparent)
    {
        myAlbedo.a = 1.0f;
    }

    // Pass results up the ray stack
    payload.color         = myFinalColor;
    payload.hitT          = hitT;
    payload.blendAlbedo   = myAlbedo;
    payload.blendF0       = myF0;
    payload.blendDiffuse  = myDiffuse;
    payload.blendMaterial = myMaterial;

    // Write G-Buffer for primary rays
    if (payload.reflectionDepth == 0 && payload.transparentDepth == 0)
    {
        WritePrimaryGBuffer(pixel, myAlbedo, myF0, surface.normal, surface.emissive, myMaterial);
    }
}

[shader("closesthit")]
void ClosestHit(inout RayPayload payload, in BuiltInTriangleIntersectionAttributes attr)
{
    DoShading(payload, attr, false);
}

[shader("closesthit")]
void ClosestHitTransparent(inout RayPayload payload, in BuiltInTriangleIntersectionAttributes attr)
{
    DoShading(payload, attr, true);
}

// 4. ANY HIT SHADERS
[shader("anyhit")]
void AnyHit(inout RayPayload payload, in BuiltInTriangleIntersectionAttributes attr)
{
    float2 uv = GetHitUV(PrimitiveIndex(), GetBarycentrics(attr.barycentrics));
    float alpha = gAlbedoMap.SampleLevel(gSampler, uv, 0).a * gBaseColorFactor.a;

    if (alpha < gAlphaCutoff)
    {
        IgnoreHit();
    }
}

[shader("anyhit")]
void AnyHitTransparent(inout RayPayload payload, in BuiltInTriangleIntersectionAttributes attr)
{
    // Shadow rays: stochastic alpha test so light partially passes through transparent surfaces
    if (RayFlags() & RAY_FLAG_SKIP_CLOSEST_HIT_SHADER)
    {
        float2 uv = GetHitUV(PrimitiveIndex(), GetBarycentrics(attr.barycentrics));
        float alpha = gAlbedoMap.SampleLevel(gSampler, uv, 0).a * gBaseColorFactor.a;

        uint2 pixel = DispatchRaysIndex().xy;
        uint seed = initRand(pixel.x + frameCount * 17, pixel.y + frameCount * 31);

        if (nextRand(seed) > alpha)
        {
            IgnoreHit();
        }
    }
}

[shader("anyhit")]
void AnyHitDecal(inout RayPayload payload, in BuiltInTriangleIntersectionAttributes attr)
{
    if ((RayFlags() & RAY_FLAG_SKIP_CLOSEST_HIT_SHADER) || payload.blendAlbedo.a >= 1.0f)
    {
        IgnoreHit();
        return;
    }

    payload.minDecalT = min(payload.minDecalT, RayTCurrent());

    float2 uv = GetHitUV(PrimitiveIndex(), GetBarycentrics(attr.barycentrics));

    float4 decalAlbedo = gAlbedoMap.SampleLevel(gSampler, uv, 0) * gBaseColorFactor;
    float4 decalMR     = gMetalnessMap.SampleLevel(gSampler, uv, 0);
    float decalMetal   = decalMR.b * gMetalnessFactor;
    float decalRough   = decalMR.g * gRoughnessFactor;
    float3 decalF0     = lerp(float3(0.04f, 0.04f, 0.04f), decalAlbedo.rgb, decalMetal);

    float visibilityLeft = 1.0f - payload.blendAlbedo.a;
    float weight = decalAlbedo.a * visibilityLeft;

    payload.blendAlbedo.rgb += decalAlbedo.rgb * weight;
    payload.blendAlbedo.a   += weight;
    payload.blendF0         += decalF0 * weight;
    payload.blendMaterial.x += decalRough * weight;
    payload.blendMaterial.y += decalMetal * weight;

    IgnoreHit();
}