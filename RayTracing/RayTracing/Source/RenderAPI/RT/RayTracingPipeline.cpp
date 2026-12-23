#include "pch.h"
#include "helpers.h"
#include "RenderAPI/Renderer.h"
#include "RayTracingPipeline.h"

namespace
{
	template<typename T>
	constexpr T AlignUp(T size, T alignment)
	{
		return (size + (alignment - 1)) & ~(alignment - 1);
	}

	constexpr UINT kMissShaderCount = 2; // Primary Miss + ShadowMiss
	constexpr int kDecalBucketIndex = 4;
	constexpr int kTransparentDoubleBucketIndex = 5;
}

void RayTracingPipeline::Initialize(
	ID3D12Device5* pDevice,
	D3D12RootSignature* globalSig,
	D3D12RootSignature* localSig,
	IDxcBlob* shaderBlob,
	const RTPipelineSettings& settings)
{
	mSettings = settings;

	CD3DX12_STATE_OBJECT_DESC pipelineDesc(D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);

	// Shader library and entry point exports
	auto* lib = pipelineDesc.CreateSubobject<CD3DX12_DXIL_LIBRARY_SUBOBJECT>();
	CD3DX12_SHADER_BYTECODE shaderBytecode(shaderBlob->GetBufferPointer(), shaderBlob->GetBufferSize());
	lib->SetDXILLibrary(&shaderBytecode);

	lib->DefineExport(mSettings.rayGenShader.c_str());
	lib->DefineExport(mSettings.missShader.c_str());
	lib->DefineExport(mSettings.shadowMissShader.c_str());
	lib->DefineExport(mSettings.closestHit.c_str());
	lib->DefineExport(mSettings.closestHitTransparent.c_str());
	lib->DefineExport(mSettings.anyHit.c_str());
	lib->DefineExport(mSettings.anyHitTransparent.c_str());
	lib->DefineExport(mSettings.anyHitDecal.c_str());

	// Opaque / masked hit group
	auto* hitGroup = pipelineDesc.CreateSubobject<CD3DX12_HIT_GROUP_SUBOBJECT>();
	hitGroup->SetClosestHitShaderImport(mSettings.closestHit.c_str());
	hitGroup->SetAnyHitShaderImport(mSettings.anyHit.c_str());
	hitGroup->SetHitGroupExport(mSettings.hitGroup.c_str());
	hitGroup->SetHitGroupType(D3D12_HIT_GROUP_TYPE_TRIANGLES);

	// Double-sided transparent (glass/transmission) hit group
	auto* hitGroupTransparentDouble = pipelineDesc.CreateSubobject<CD3DX12_HIT_GROUP_SUBOBJECT>();
	hitGroupTransparentDouble->SetClosestHitShaderImport(mSettings.closestHitTransparent.c_str());
	hitGroupTransparentDouble->SetAnyHitShaderImport(mSettings.anyHitTransparent.c_str());
	hitGroupTransparentDouble->SetHitGroupExport(mSettings.hitGroupTransparentDouble.c_str());
	hitGroupTransparentDouble->SetHitGroupType(D3D12_HIT_GROUP_TYPE_TRIANGLES);

	// Single-sided transparent (decals) hit group - accumulates in AnyHit and ignores closest hit
	auto* hitGroupTransparentSingle = pipelineDesc.CreateSubobject<CD3DX12_HIT_GROUP_SUBOBJECT>();
	hitGroupTransparentSingle->SetAnyHitShaderImport(mSettings.anyHitDecal.c_str());
	hitGroupTransparentSingle->SetHitGroupExport(mSettings.hitGroupTransparentSingle.c_str());
	hitGroupTransparentSingle->SetHitGroupType(D3D12_HIT_GROUP_TYPE_TRIANGLES);

	// Global root signature (outputs, TLAS, lights, frame CB)
	auto* globalRoot = pipelineDesc.CreateSubobject<CD3DX12_GLOBAL_ROOT_SIGNATURE_SUBOBJECT>();
	globalRoot->SetRootSignature(globalSig->Get());

	// Local root signature (per-mesh geometry buffers, material textures, material CB)
	auto* localRoot = pipelineDesc.CreateSubobject<CD3DX12_LOCAL_ROOT_SIGNATURE_SUBOBJECT>();
	localRoot->SetRootSignature(localSig->Get());

	auto* rootAssoc = pipelineDesc.CreateSubobject<CD3DX12_SUBOBJECT_TO_EXPORTS_ASSOCIATION_SUBOBJECT>();
	rootAssoc->SetSubobjectToAssociate(*localRoot);
	rootAssoc->AddExport(mSettings.hitGroup.c_str());
	rootAssoc->AddExport(mSettings.hitGroupTransparentDouble.c_str());
	rootAssoc->AddExport(mSettings.hitGroupTransparentSingle.c_str());

	// Shader payload/attribute limits and pipeline recursion depth
	auto* shaderConfig = pipelineDesc.CreateSubobject<CD3DX12_RAYTRACING_SHADER_CONFIG_SUBOBJECT>();
	shaderConfig->Config(mSettings.maxPayloadSize, mSettings.maxAttributeSize);

	// Add 2 to account for primary ray + shadow ray on top of recursive bounces
	UINT maxRecursion = mSettings.maxRecursion + 2;
	auto* pipelineConfig = pipelineDesc.CreateSubobject<CD3DX12_RAYTRACING_PIPELINE_CONFIG1_SUBOBJECT>();
	pipelineConfig->Config(maxRecursion, D3D12_RAYTRACING_PIPELINE_FLAG_SKIP_PROCEDURAL_PRIMITIVES);

	HRESULT hr = pDevice->CreateStateObject(pipelineDesc, IID_PPV_ARGS(&mStateObject));
	ASSERT_HR(hr, "Failed to create DXR Pipeline");
}

void RayTracingPipeline::BuildSBT(ID3D12Device5* pDevice, const std::initializer_list<std::span<const MeshGpuData>>& meshes)
{
	size_t totalMeshes = 0;
	for (const auto& meshSpan : meshes)
		totalMeshes += meshSpan.size();

	// Hit group record layout: [Shader ID] + [IB GPU VA] + [VB GPU VA] + [Material Descriptor Table] + [MeshMaterialData]
	constexpr UINT shaderIDSize = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
	constexpr UINT rawRecordSize =
		shaderIDSize +
		sizeof(D3D12_GPU_VIRTUAL_ADDRESS) * 2 +
		sizeof(D3D12_GPU_DESCRIPTOR_HANDLE) +
		sizeof(MeshMaterialData);

	mHitGroupRecordStride = AlignUp(rawRecordSize, static_cast<UINT>(D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT));
	mMissRecordStride = mHitGroupRecordStride;

	// Each SBT table start address must be aligned to D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT (64 bytes)
	constexpr UINT tableAlignment = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;
	mRayGenSectionSize = AlignUp(mHitGroupRecordStride, tableAlignment);
	mMissSectionSize = AlignUp(mMissRecordStride * kMissShaderCount, tableAlignment);
	mHitGroupSectionSize = AlignUp(mHitGroupRecordStride * static_cast<UINT>(totalMeshes), tableAlignment);

	const UINT sbtSize = mRayGenSectionSize + mMissSectionSize + mHitGroupSectionSize;

	auto heapProps = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_UPLOAD);
	auto bufferDesc = CD3DX12_RESOURCE_DESC::Buffer(sbtSize);
	mSBTStorage.Initialize(pDevice, bufferDesc, heapProps);

	uint8_t* pData = nullptr;
	HRESULT hr = mSBTStorage.Get()->Map(0, nullptr, reinterpret_cast<void**>(&pData));
	ASSERT_HR(hr, "Failed to map SBT storage buffer");

	Microsoft::WRL::ComPtr<ID3D12StateObjectProperties> props;
	mStateObject.As(&props);

	// RayGen section
	memcpy(pData, props->GetShaderIdentifier(mSettings.rayGenShader.c_str()), shaderIDSize);
	pData += mRayGenSectionSize;

	// Miss section (index 0: primary miss, index 1: shadow miss)
	uint8_t* pMissStart = pData;
	memcpy(pMissStart, props->GetShaderIdentifier(mSettings.missShader.c_str()), shaderIDSize);
	memcpy(pMissStart + mMissRecordStride, props->GetShaderIdentifier(mSettings.shadowMissShader.c_str()), shaderIDSize);
	pData = pMissStart + mMissSectionSize;

	// HitGroup section (contiguous across all mesh buckets)
	void* opaqueHG = props->GetShaderIdentifier(mSettings.hitGroup.c_str());
	void* transSingleHG = props->GetShaderIdentifier(mSettings.hitGroupTransparentSingle.c_str());
	void* transDoubleHG = props->GetShaderIdentifier(mSettings.hitGroupTransparentDouble.c_str());

	int bucketIndex = 0;
	for (const auto& meshSpan : meshes)
	{
		void* currentHitGroupID = opaqueHG;
		if (bucketIndex == kDecalBucketIndex)
			currentHitGroupID = transSingleHG;
		else if (bucketIndex == kTransparentDoubleBucketIndex)
			currentHitGroupID = transDoubleHG;

		for (const auto& mesh : meshSpan)
		{
			uint8_t* pRecord = pData;

			memcpy(pRecord, currentHitGroupID, shaderIDSize);
			pRecord += shaderIDSize;

			D3D12_GPU_VIRTUAL_ADDRESS ibAddr = mesh.ib.Get()->GetGPUVirtualAddress();
			D3D12_GPU_VIRTUAL_ADDRESS vbAddr = mesh.vb.Get()->GetGPUVirtualAddress();
			memcpy(pRecord, &ibAddr, sizeof(ibAddr));
			pRecord += sizeof(ibAddr);
			memcpy(pRecord, &vbAddr, sizeof(vbAddr));
			pRecord += sizeof(vbAddr);

			D3D12_GPU_DESCRIPTOR_HANDLE textureHandle = mesh.materialTable.gpuHandle;
			memcpy(pRecord, &textureHandle, sizeof(textureHandle));
			pRecord += sizeof(textureHandle);

			memcpy(pRecord, &mesh.materialData, sizeof(MeshMaterialData));

			pData += mHitGroupRecordStride;
		}
		bucketIndex++;
	}

	mSBTStorage.Get()->Unmap(0, nullptr);
}

void RayTracingPipeline::Dispatch(ID3D12GraphicsCommandList4* pCmd, UINT width, UINT height)
{
	pCmd->SetPipelineState1(mStateObject.Get());

	D3D12_DISPATCH_RAYS_DESC dispatchDesc = {};
	D3D12_GPU_VIRTUAL_ADDRESS sbtAddress = mSBTStorage.Get()->GetGPUVirtualAddress();

	dispatchDesc.RayGenerationShaderRecord.StartAddress = sbtAddress;
	dispatchDesc.RayGenerationShaderRecord.SizeInBytes = mRayGenSectionSize;

	dispatchDesc.MissShaderTable.StartAddress = sbtAddress + mRayGenSectionSize;
	dispatchDesc.MissShaderTable.SizeInBytes = mMissSectionSize;
	dispatchDesc.MissShaderTable.StrideInBytes = mMissRecordStride;

	dispatchDesc.HitGroupTable.StartAddress = sbtAddress + mRayGenSectionSize + mMissSectionSize;
	dispatchDesc.HitGroupTable.SizeInBytes = mHitGroupSectionSize;
	dispatchDesc.HitGroupTable.StrideInBytes = mHitGroupRecordStride;

	dispatchDesc.Width = width;
	dispatchDesc.Height = height;
	dispatchDesc.Depth = 1;

	pCmd->DispatchRays(&dispatchDesc);
}
