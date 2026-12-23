#pragma once
#include "RenderAPI/D3D12/D3D12Device.h"
#include "RenderAPI/D3D12/Command/D3D12CommandQueue.h"
#include "RenderAPI/D3D12/Command/D3D12CommandList.h"
#include "RenderAPI/D3D12/D3D12Resource.h"

struct MeshGpuData;

/**
 * @brief Builds DXR bottom-level (BLAS) and top-level (TLAS) acceleration structures.
 */
class RayTracingBuilder
{
private:
	ID3D12Device5* mDevice = nullptr;
	ID3D12GraphicsCommandList4* mCmdList = nullptr;
	D3D12CommandQueue* mQueue = nullptr;

	std::vector<D3D12Resource> mTempResources; ///< Scratch buffers kept alive until GPU completes AS builds.

public:
	/**
	 * @brief Initializes the builder with DXR-capable device, command list, and command queue.
	 */
	void Initialize(ID3D12Device5* pDevice, ID3D12GraphicsCommandList4* pCmdList, D3D12CommandQueue* pQueue);

	/**
	 * @brief Builds a single unified BLAS containing all mesh geometries in SBT bucket order.
	 */
	void BuildSingleGlobalBLAS(
		std::vector<MeshGpuData>& opaqueSingle,
		std::vector<MeshGpuData>& opaqueDouble,
		std::vector<MeshGpuData>& maskedSingle,
		std::vector<MeshGpuData>& maskedDouble,
		std::vector<MeshGpuData>& transparentSingle,
		std::vector<MeshGpuData>& transparentDouble,
		D3D12Resource& outBlasResult);

	/**
	 * @brief Builds a single-instance TLAS referencing the unified BLAS.
	 */
	void BuildSingleGlobalTLAS(
		const D3D12Resource& unifiedBlas,
		D3D12Resource& tlasResultBuffer,
		D3D12Resource& tlasScratchBuffer,
		D3D12Resource& instanceDescsBuffer);

	/**
	 * @brief Releases temporary scratch buffers after GPU execution has finished.
	 */
	void ClearScratchResources() { mTempResources.clear(); }
};
