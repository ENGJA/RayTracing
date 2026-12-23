#pragma once
#include "RenderAPI/D3D12/D3D12RootSignature.h"
#include "RenderAPI/HLSL/HLSLShader.h"
#include "RenderAPI/D3D12/D3D12Resource.h"

struct MeshGpuData;

/**
 * @brief Configuration for DXR state object creation (shader export names and pipeline limits).
 */
struct RTPipelineSettings
{
	std::wstring rayGenShader = L"RayGen";
	std::wstring missShader = L"Miss";
	std::wstring shadowMissShader = L"ShadowMiss";
	std::wstring hitGroup = L"HitGroup";
	std::wstring hitGroupTransparentSingle = L"HitGroupTransparentSingle";
	std::wstring hitGroupTransparentDouble = L"HitGroupTransparentDouble";
	std::wstring closestHit = L"ClosestHit";
	std::wstring closestHitTransparent = L"ClosestHitTransparent";
	std::wstring anyHit = L"AnyHit";
	std::wstring anyHitTransparent = L"AnyHitTransparent";
	std::wstring anyHitDecal = L"AnyHitDecal";

	UINT maxPayloadSize = sizeof(float) * 4;
	UINT maxAttributeSize = sizeof(float) * 2; // Triangle barycentrics (float2)
	UINT maxRecursion = Config::cMaxReflectionDepth;
};

/**
 * @brief Manages a DXR ray tracing pipeline state object and its Shader Binding Table (SBT).
 */
class RayTracingPipeline
{
private:
	Microsoft::WRL::ComPtr<ID3D12StateObject> mStateObject;
	RTPipelineSettings mSettings;

	D3D12Resource mSBTStorage; ///< Upload buffer holding RayGen, Miss, and HitGroup SBT records.

	UINT mRayGenSectionSize = 0;
	UINT mMissSectionSize = 0;
	UINT mMissRecordStride = 0;
	UINT mHitGroupSectionSize = 0;
	UINT mHitGroupRecordStride = 0;

public:
	/**
	 * @brief Creates the DXR pipeline state object from a compiled DXIL shader library.
	 */
	void Initialize(
		ID3D12Device5* pDevice,
		D3D12RootSignature* globalSig,
		D3D12RootSignature* localSig,
		IDxcBlob* shaderBlob,
		const RTPipelineSettings& settings);

	/**
	 * @brief Builds the Shader Binding Table mapping each mesh to its hit group, geometry buffers, and material data.
	 * @param meshes Mesh buckets in SBT order (0-3: opaque/masked, 4: transparent single-sided/decals, 5: transparent double-sided).
	 */
	void BuildSBT(ID3D12Device5* pDevice, const std::initializer_list<std::span<const MeshGpuData>>& meshes);

	/**
	 * @brief Binds the ray tracing pipeline and dispatches rays for the given output dimensions.
	 */
	void Dispatch(ID3D12GraphicsCommandList4* pCmd, UINT width, UINT height);
};
