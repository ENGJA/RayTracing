#include "pch.h"
#include "RayTracingBuilder.h"
#include "RenderAPI/Renderer.h"

namespace
{
	constexpr UINT kMaskShadowCaster = 0xFF;

	D3D12_RAYTRACING_GEOMETRY_DESC CreateGeometryDesc(const MeshGpuData& mesh, D3D12_RAYTRACING_GEOMETRY_FLAGS flags)
	{
		D3D12_RAYTRACING_GEOMETRY_DESC geom = {};
		geom.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
		geom.Flags = flags;

		geom.Triangles.VertexBuffer.StartAddress = mesh.vb.Get()->GetGPUVirtualAddress();
		geom.Triangles.VertexBuffer.StrideInBytes = mesh.vbv.StrideInBytes;
		geom.Triangles.VertexCount = mesh.vbv.SizeInBytes / mesh.vbv.StrideInBytes;
		geom.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;

		geom.Triangles.IndexBuffer = mesh.ib.Get()->GetGPUVirtualAddress();
		geom.Triangles.IndexCount = mesh.ibv.SizeInBytes / (mesh.ibv.Format == DXGI_FORMAT_R16_UINT ? 2 : 4);
		geom.Triangles.IndexFormat = mesh.ibv.Format;
		geom.Triangles.Transform3x4 = 0;

		return geom;
	}
}

void RayTracingBuilder::Initialize(ID3D12Device5* pDevice, ID3D12GraphicsCommandList4* pCmdList, D3D12CommandQueue* pQueue)
{
	mDevice = pDevice;
	mCmdList = pCmdList;
	mQueue = pQueue;
}

void RayTracingBuilder::BuildSingleGlobalBLAS(
	std::vector<MeshGpuData>& opaqueSingle,
	std::vector<MeshGpuData>& opaqueDouble,
	std::vector<MeshGpuData>& maskedSingle,
	std::vector<MeshGpuData>& maskedDouble,
	std::vector<MeshGpuData>& transparentSingle,
	std::vector<MeshGpuData>& transparentDouble,
	D3D12Resource& outBlasResult)
{
	std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> allGeoms;
	allGeoms.reserve(
		opaqueSingle.size() + opaqueDouble.size() +
		maskedSingle.size() + maskedDouble.size() +
		transparentSingle.size() + transparentDouble.size());

	auto appendBucket = [&](const std::vector<MeshGpuData>& meshes, D3D12_RAYTRACING_GEOMETRY_FLAGS flags)
	{
		for (const auto& mesh : meshes)
		{
			allGeoms.push_back(CreateGeometryDesc(mesh, flags));
		}
	};

	// Geometry order must match SBT hit group bucket order
	appendBucket(opaqueSingle, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE);
	appendBucket(opaqueDouble, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE);
	appendBucket(maskedSingle, D3D12_RAYTRACING_GEOMETRY_FLAG_NONE);
	appendBucket(maskedDouble, D3D12_RAYTRACING_GEOMETRY_FLAG_NONE);
	// Decals accumulate state in AnyHitDecal and ignore hits, so duplicate invocations would double-blend them
	appendBucket(transparentSingle, D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION);
	appendBucket(transparentDouble, D3D12_RAYTRACING_GEOMETRY_FLAG_NONE);

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
	inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	inputs.NumDescs = static_cast<UINT>(allGeoms.size());
	inputs.pGeometryDescs = allGeoms.data();
	inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
	mDevice->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);

	auto resultDesc = CD3DX12_RESOURCE_DESC::Buffer(
		info.ResultDataMaxSizeInBytes,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	outBlasResult.Initialize(
		mDevice,
		resultDesc,
		D3D12_HEAP_TYPE_DEFAULT,
		D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);

	D3D12Resource scratch;
	auto scratchDesc = CD3DX12_RESOURCE_DESC::Buffer(
		info.ScratchDataSizeInBytes,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	scratch.Initialize(
		mDevice,
		scratchDesc,
		D3D12_HEAP_TYPE_DEFAULT,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc = {};
	buildDesc.Inputs = inputs;
	buildDesc.DestAccelerationStructureData = outBlasResult.Get()->GetGPUVirtualAddress();
	buildDesc.ScratchAccelerationStructureData = scratch.Get()->GetGPUVirtualAddress();

	mCmdList->BuildRaytracingAccelerationStructure(&buildDesc, 0, nullptr);

	D3D12_RESOURCE_BARRIER uavBarrier = CD3DX12_RESOURCE_BARRIER::UAV(outBlasResult.Get());
	mCmdList->ResourceBarrier(1, &uavBarrier);

	// Retain scratch buffer until GPU finishes building the acceleration structure
	mTempResources.push_back(std::move(scratch));
}

void RayTracingBuilder::BuildSingleGlobalTLAS(
	const D3D12Resource& unifiedBlas,
	D3D12Resource& tlasResultBuffer,
	D3D12Resource& tlasScratchBuffer,
	D3D12Resource& instanceDescsBuffer)
{
	D3D12_RAYTRACING_INSTANCE_DESC desc = {};
	desc.Transform[0][0] = desc.Transform[1][1] = desc.Transform[2][2] = 1.0f;
	desc.InstanceID = 0;
	desc.InstanceMask = kMaskShadowCaster;
	desc.InstanceContributionToHitGroupIndex = 0;
	desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
	desc.AccelerationStructure = unifiedBlas.Get()->GetGPUVirtualAddress();

	void* pData = nullptr;
	instanceDescsBuffer.Get()->Map(0, nullptr, &pData);
	memcpy(pData, &desc, sizeof(desc));
	instanceDescsBuffer.Get()->Unmap(0, nullptr);

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
	inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	inputs.NumDescs = 1;
	inputs.InstanceDescs = instanceDescsBuffer.Get()->GetGPUVirtualAddress();

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
	mDevice->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);

	D3D12_RESOURCE_DESC resDesc = CD3DX12_RESOURCE_DESC::Buffer(
		info.ResultDataMaxSizeInBytes,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	tlasResultBuffer.Initialize(
		mDevice,
		resDesc,
		D3D12_HEAP_TYPE_DEFAULT,
		D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);

	D3D12_RESOURCE_DESC scratchDesc = CD3DX12_RESOURCE_DESC::Buffer(
		info.ScratchDataSizeInBytes,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	tlasScratchBuffer.Initialize(
		mDevice,
		scratchDesc,
		D3D12_HEAP_TYPE_DEFAULT,
		D3D12_RESOURCE_STATE_COMMON);

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc = {};
	buildDesc.Inputs = inputs;
	buildDesc.DestAccelerationStructureData = tlasResultBuffer.Get()->GetGPUVirtualAddress();
	buildDesc.ScratchAccelerationStructureData = tlasScratchBuffer.Get()->GetGPUVirtualAddress();

	mCmdList->BuildRaytracingAccelerationStructure(&buildDesc, 0, nullptr);

	D3D12_RESOURCE_BARRIER uavBarrier = CD3DX12_RESOURCE_BARRIER::UAV(tlasResultBuffer.Get());
	mCmdList->ResourceBarrier(1, &uavBarrier);
}
