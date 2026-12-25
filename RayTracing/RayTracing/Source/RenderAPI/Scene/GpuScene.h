#pragma once
#include "RenderAPI/D3D12/Command/D3D12CommandList.h"
#include "RenderAPI/D3D12/Command/D3D12CommandQueue.h"
#include "RenderAPI/D3D12/D3D12Resource.h"
#include "RenderAPI/DataTypes.h"
#include "RenderAPI/Descriptors/DescriptorHeap.h"
#include "RenderAPI/HLSL/HLSLCompiler.h"
#include "RenderAPI/RT/RayTracingBuilder.h"
#include "RenderAPI/RT/RayTracingPipeline.h"
#include "ResourceLoading/Model.h"
#include "ResourceLoading/TextureLoader.h"
#include "ResourceLoading/UploadHeap.h"
#include <unordered_map>

/**
 * @brief State of a GPU texture load operation, including async decode future.
 */
struct GPUTextureLoadState
{
	std::future<DecodedImage> decodeFuture;
	DecodedImage decodedImage;
	GPUTexture gpuTexture;
};

/**
 * @brief GPU resources for a single mesh (vertex/index buffers + material descriptor table).
 */
struct MeshGpuData
{
	D3D12Resource vb;
	D3D12_VERTEX_BUFFER_VIEW vbv{};
	D3D12Resource ib;
	D3D12_INDEX_BUFFER_VIEW ibv{};
	DescriptorHandle materialTable; ///< Contiguous SRV descriptors for material textures (t0 - t4).
	MeshMaterialData materialData{};

	DirectX::XMFLOAT3 center{};
	float distanceToCameraSquared = 0.0f;
};

struct DefaultTextures
{
	GPUTexture white;
	GPUTexture normal;
};

/**
 * @brief Manages loaded models, GPU mesh buckets, texture cache, scene lights/sun, and DXR acceleration structures.
 */
class GpuScene
{
private:
	ID3D12Device5* mDevice = nullptr;
	DescriptorHeap* mSrvHeap = nullptr;
	D3D12CommandList* mCommandList = nullptr;
	D3D12CommandQueue* mCommandQueue = nullptr;
	UploadHeap* mUploadHeap = nullptr;

	TextureLoader mTextureLoader;
	RayTracingBuilder mRayTracingBuilder;
	DefaultTextures mDefaultTextures;

	UINT mSceneSrvHeapWatermark = 0; ///< Descriptor heap offset preserved for non-scene persistent resources.

	std::unordered_map<std::string, GPUTextureLoadState> mTextureCache;
	std::vector<std::unique_ptr<Model>> mModels;

	std::vector<MeshGpuData> mOpaqueSingleSidedMeshes;
	std::vector<MeshGpuData> mOpaqueDoubleSidedMeshes;
	std::vector<MeshGpuData> mMaskedSingleSidedMeshes;
	std::vector<MeshGpuData> mMaskedDoubleSidedMeshes;
	std::vector<MeshGpuData> mTransparentSingleSidedMeshes;
	std::vector<MeshGpuData> mTransparentDoubleSidedMeshes;

	std::vector<LightData> mStaticLights;
	D3D12Resource mGlobalLightBuffer;
	size_t mLightBufferCapacity = 0;
	int mNumPointLights = 0;

	DirectX::XMFLOAT3 mSunDirection = { 0.19245009f, -0.96225045f, 0.19245009f }; // Normalized (0.2, -1.0, 0.2)
	DirectX::XMFLOAT3 mSunColor = { 1.0f, 1.0f, 0.9f };
	bool mSunEnabled = true;
	int mSunIndex = -1;

	D3D12Resource mUnifiedBLAS;
	D3D12Resource mTLAS;
	D3D12Resource mTLAS_Scratch;
	D3D12Resource mInstanceDescBuffer;

	bool mSceneLoaded = false;

	void InitializeDummyTextures();
	void EnsureLightBufferCapacity(size_t requiredLightCount);
	void CreateTextureView(ID3D12Resource* resource, DXGI_FORMAT format, D3D12_CPU_DESCRIPTOR_HANDLE handle, UINT mipLevels);

	void DispatchTextureDecoding(size_t startModelIndex);
	void UploadMeshes(size_t startModelIndex, const std::function<void()>& executeBatch, DirectX::ResourceUploadBatch& ddsBatch);
	void UploadSingleMesh(const Mesh& mesh, const std::string& directory, const std::function<void()>& executeBatch, DirectX::ResourceUploadBatch& ddsBatch);
	void CreateMaterial(const Mesh& mesh, const std::string& directory, MeshGpuData& gpuData, const std::function<void()>& executeBatch, DirectX::ResourceUploadBatch& ddsBatch);
	void BuildMeshGpuData(size_t startModelIndex);

	void CollectStaticLights();
	void UploadLightsToGPU();

public:
	void Initialize(
		ID3D12Device5* device,
		DescriptorHeap& srvHeap,
		D3D12CommandList& cmdList,
		D3D12CommandQueue& cmdQueue,
		UploadHeap& uploadHeap,
		const HLSLCompiler& shaderCompiler);

	/**
	 * @brief Marks the current SRV heap allocation offset so Unload() can reclaim all per-scene descriptors.
	 */
	void CaptureSrvHeapWatermark() { mSceneSrvHeapWatermark = mSrvHeap->GetAllocatedCount(); }

	bool LoadMultipleScenes(
		std::vector<std::unique_ptr<Model>> models,
		RayTracingPipeline& reflectionsPipeline,
		RayTracingPipeline& fullRtPipeline);

	bool AddExtensionScenes(
		std::vector<std::unique_ptr<Model>> models,
		RayTracingPipeline& reflectionsPipeline,
		RayTracingPipeline& fullRtPipeline);

	void Unload();

	void BuildAccelerationStructuresAndSBTs(
		RayTracingPipeline& reflectionsPipeline,
		RayTracingPipeline& fullRtPipeline);

	void RebuildPipelineSBTs(
		RayTracingPipeline& reflectionsPipeline,
		RayTracingPipeline& fullRtPipeline) const;

	void SortTransparentMeshes(const DirectX::XMFLOAT3& cameraPos);
	void SyncLightConstants(ConstantBufferData& cbData) const;

	// Sun controls
	void SetSunColor(float r, float g, float b);
	DirectX::XMFLOAT3 GetSunColor() const { return mSunColor; }

	void SetSunEnabled(bool enabled);
	bool GetSunEnabled() const { return mSunEnabled; }

	void SetSunDirection(float x, float y, float z);
	DirectX::XMFLOAT3 GetSunDirection() const { return mSunDirection; }

	// Queries & Resource Accessors
	bool IsLoaded() const { return mSceneLoaded; }
	bool HasModels() const { return !mModels.empty(); }
	size_t GetLoadedModelsCount() const { return mModels.size(); }
	size_t GetTotalMeshCount() const;
	UINT GetNumPointLights() const { return static_cast<UINT>(mNumPointLights); }

	D3D12_GPU_VIRTUAL_ADDRESS GetTLASAddress() const { return mTLAS.Get()->GetGPUVirtualAddress(); }
	D3D12_GPU_VIRTUAL_ADDRESS GetLightBufferAddress() const { return mGlobalLightBuffer.Get()->GetGPUVirtualAddress(); }

	const std::vector<MeshGpuData>& GetOpaqueSingleSided() const { return mOpaqueSingleSidedMeshes; }
	const std::vector<MeshGpuData>& GetOpaqueDoubleSided() const { return mOpaqueDoubleSidedMeshes; }
	const std::vector<MeshGpuData>& GetMaskedSingleSided() const { return mMaskedSingleSidedMeshes; }
	const std::vector<MeshGpuData>& GetMaskedDoubleSided() const { return mMaskedDoubleSidedMeshes; }
	const std::vector<MeshGpuData>& GetTransparentSingleSided() const { return mTransparentSingleSidedMeshes; }
	const std::vector<MeshGpuData>& GetTransparentDoubleSided() const { return mTransparentDoubleSidedMeshes; }
};
