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
 * @brief Tracks asynchronous CPU decoding and GPU upload state for a single texture file.
 */
struct GPUTextureLoadState
{
	std::future<DecodedImage> decodeFuture; ///< Background decode task for non-DDS images.
	DecodedImage decodedImage;              ///< Decoded RGBA8 pixel data (cleared after GPU upload).
	GPUTexture gpuTexture;                  ///< Uploaded GPU texture resource and metadata.
};

/**
 * @brief GPU buffers, material descriptors, and sorting metadata for a single mesh.
 */
struct MeshGpuData
{
	D3D12Resource vb;                  ///< Default-heap vertex buffer.
	D3D12_VERTEX_BUFFER_VIEW vbv{};    ///< Input Assembler vertex buffer view.
	D3D12Resource ib;                  ///< Default-heap 32-bit index buffer.
	D3D12_INDEX_BUFFER_VIEW ibv{};     ///< Input Assembler index buffer view.
	DescriptorHandle materialTable;    ///< Contiguous SRV descriptor table for material textures (Albedo, Metallic, Roughness, Normal, Emissive).
	MeshMaterialData materialData{};   ///< Material factors and volume/transmission constants.

	DirectX::XMFLOAT3 center{};        ///< Mesh bounding center in world/model space (used for transparency sorting).
	float distanceToCameraSquared = 0.0f; ///< Cached squared distance from camera for back-to-front sorting.
};

/**
 * @brief Fallback 1x1 textures bound when a mesh material omits a texture slot.
 */
struct DefaultTextures
{
	GPUTexture white;  ///< Solid opaque white (1, 1, 1, 1) fallback for albedo/metallic/roughness/emissive.
	GPUTexture normal; ///< Flat tangent-space normal (0.5, 0.5, 1.0) fallback for normal maps.
};

/**
 * @brief Manages loaded CPU models, categorized GPU mesh buckets, texture cache, scene lights/sun, and DXR acceleration structures.
 */
class GpuScene
{
private:
	// Non-owning references to renderer-managed D3D12 core objects
	ID3D12Device5* mDevice = nullptr;          ///< DXR-capable D3D12 device.
	DescriptorHeap* mSrvHeap = nullptr;        ///< Global shader-visible SRV heap for material descriptor tables.
	D3D12CommandList* mCommandList = nullptr;  ///< Command list used for resource uploads and AS builds.
	D3D12CommandQueue* mCommandQueue = nullptr;///< Command queue used to execute and synchronize uploads/AS builds.
	UploadHeap* mUploadHeap = nullptr;         ///< Linear staging upload heap shared across mesh/texture uploads.

	TextureLoader mTextureLoader;			///< Handles texture uploads, DDS loading, and compute mipmap generation.
	RayTracingBuilder mRayTracingBuilder;	///< Builds unified BLAS and TLAS acceleration structures.
	DefaultTextures mDefaultTextures;		///< Fallback 1x1 white and flat-normal textures.

	UINT mSceneSrvHeapWatermark = 0; ///< SRV heap offset saved before scene loading so Unload() can reclaim per-scene descriptors.

	std::unordered_map<std::string, GPUTextureLoadState> mTextureCache; ///< Deduplicated texture cache keyed by full file path.
	std::vector<std::unique_ptr<Model>> mModels;                        ///< Loaded CPU models currently active in the scene.

	// Categorized mesh buckets (order matches SBT hit group layout)
	std::vector<MeshGpuData> mOpaqueSingleSidedMeshes;      ///< Bucket 0: opaque single-sided meshes.
	std::vector<MeshGpuData> mOpaqueDoubleSidedMeshes;      ///< Bucket 1: opaque double-sided meshes.
	std::vector<MeshGpuData> mMaskedSingleSidedMeshes;      ///< Bucket 2: alpha-tested single-sided meshes.
	std::vector<MeshGpuData> mMaskedDoubleSidedMeshes;      ///< Bucket 3: alpha-tested double-sided meshes.
	std::vector<MeshGpuData> mTransparentSingleSidedMeshes; ///< Bucket 4: alpha-blended single-sided meshes (decals in DXR).
	std::vector<MeshGpuData> mTransparentDoubleSidedMeshes; ///< Bucket 5: alpha-blended / transmissive double-sided meshes (glass).

	// Scene lighting & directional sun state
	std::vector<LightData> mStaticLights; ///< All active lights: point lights in [0, mNumPointLights), directional lights after.
	D3D12Resource mGlobalLightBuffer;     ///< Upload-heap StructuredBuffer<Light> read by DXR shaders (dynamically resized).
	size_t mLightBufferCapacity = 0;      ///< Current element capacity of @ref mGlobalLightBuffer.
	int mNumPointLights = 0;              ///< Count of point lights at the front of @ref mStaticLights.

	DirectX::XMFLOAT3 mSunDirection = { 0.19245009f, -0.96225045f, 0.19245009f }; ///< Normalized directional sun vector.
	DirectX::XMFLOAT3 mSunColor = { 1.0f, 1.0f, 0.9f };                           ///< RGB color of the directional sun light.
	bool mSunEnabled = true;                                                      ///< Whether the directional sun emits light.
	int mSunIndex = -1;                                                           ///< Index of the sun entry in @ref mStaticLights (-1 if none).

	// DXR acceleration structures
	D3D12Resource mUnifiedBLAS;        ///< Single global bottom-level acceleration structure containing all scene geometries.
	D3D12Resource mTLAS;               ///< Top-level acceleration structure referencing @ref mUnifiedBLAS.
	D3D12Resource mTLAS_Scratch;       ///< Scratch buffer used during TLAS construction.
	D3D12Resource mInstanceDescBuffer; ///< Upload buffer storing the TLAS instance descriptor.

	bool mSceneLoaded = false;		   ///< True when at least one mesh is uploaded and ready for rendering.
	bool mRayTracingSupported = false; ///< True if DXR acceleration structures and SBTs should be built.

	/**
	 * @brief Creates and uploads the 1x1 fallback white and flat-normal textures.
	 */
	void InitializeDummyTextures();

	/**
	 * @brief Ensures @ref mGlobalLightBuffer can hold at least @p requiredLightCount lights, reallocating if needed.
	 * @param requiredLightCount Minimum number of LightData elements required.
	 */
	void EnsureLightBufferCapacity(size_t requiredLightCount);

	/**
	 * @brief Creates a 2D texture SRV at the specified descriptor handle.
	 * @param resource Texture resource to create the view for.
	 * @param format DXGI format of the view (e.g. sRGB or linear).
	 * @param handle Destination CPU descriptor handle.
	 * @param mipLevels Number of mip levels exposed by the SRV.
	 */
	void CreateTextureView(ID3D12Resource* resource, DXGI_FORMAT format, D3D12_CPU_DESCRIPTOR_HANDLE handle, UINT mipLevels);

	/**
	 * @brief Spawns async CPU image decoding tasks for non-DDS textures referenced by models starting at @p startModelIndex.
	 * @param startModelIndex Index in @ref mModels from which to scan for new textures.
	 */
	void DispatchTextureDecoding(size_t startModelIndex);

	/**
	 * @brief Uploads vertex/index buffers and materials for all meshes in models starting at @p startModelIndex.
	 * @param startModelIndex Index in @ref mModels to begin uploading from.
	 * @param executeBatch Callback that flushes the command list and resets the staging upload heap when full.
	 * @param ddsBatch DirectXTK resource upload batch used for DDS textures.
	 */
	void UploadMeshes(size_t startModelIndex, const std::function<void()>& executeBatch, DirectX::ResourceUploadBatch& ddsBatch);

	/**
	 * @brief Uploads a single mesh's VB/IB and creates its material table, appending the result to the matching render bucket.
	 * @param mesh Source CPU mesh data.
	 * @param directory Base directory of the owning model for resolving relative texture paths.
	 * @param executeBatch Callback to flush GPU commands when the upload heap runs out of space.
	 * @param ddsBatch DirectXTK upload batch for DDS textures.
	 */
	void UploadSingleMesh(const Mesh& mesh, const std::string& directory, const std::function<void()>& executeBatch, DirectX::ResourceUploadBatch& ddsBatch);

	/**
	 * @brief Allocates a material SRV table for @p gpuData and populates each slot from @ref mTextureCache or @ref mDefaultTextures.
	 * @param mesh Source CPU mesh containing texture bindings.
	 * @param directory Base directory of the owning model.
	 * @param gpuData Destination GPU mesh receiving the allocated material descriptor table.
	 * @param executeBatch Callback to flush GPU commands during texture upload/mipmapping.
	 * @param ddsBatch DirectXTK upload batch for DDS textures.
	 */
	void CreateMaterial(const Mesh& mesh, const std::string& directory, MeshGpuData& gpuData, const std::function<void()>& executeBatch, DirectX::ResourceUploadBatch& ddsBatch);

	/**
	 * @brief Runs the full upload pipeline (async decode, mesh/texture upload, DDS batch commit) for models from @p startModelIndex.
	 * @param startModelIndex Index in @ref mModels to start building GPU data from (0 for full scene, previous count for extensions).
	 */
	void BuildMeshGpuData(size_t startModelIndex);

	/**
	 * @brief Gathers lights from all loaded models (point lights first, directional lights after), appends the sun, and uploads to GPU.
	 */
	void CollectStaticLights();

	/**
	 * @brief Uploads @ref mStaticLights into @ref mGlobalLightBuffer (growing the buffer if necessary).
	 */
	void UploadLightsToGPU();

public:
	/**
	 * @brief Initializes internal texture loader, ray tracing builder, initial light buffer, and fallback dummy textures.
	 * @param device DXR-capable D3D12 device.
	 * @param srvHeap Global shader-visible CBV/SRV/UAV descriptor heap.
	 * @param cmdList Command list used for upload and AS build commands.
	 * @param cmdQueue Command queue used to submit and synchronize upload/AS work.
	 * @param uploadHeap Shared linear upload heap for staging geometry and textures.
	 * @param shaderCompiler Compiler used to build the mipmap generation compute shader.
	 * @param rayTracingSupported Whether DXR is supported on the active device (skips AS/SBT builds when false).
	 */
	void Initialize(
		ID3D12Device5* device,
		DescriptorHeap& srvHeap,
		D3D12CommandList& cmdList,
		D3D12CommandQueue& cmdQueue,
		UploadHeap& uploadHeap,
		const HLSLCompiler& shaderCompiler,
		bool rayTracingSupported);

	/**
	 * @brief Records the current SRV heap allocation offset so Unload() can reclaim all per-scene material descriptors.
	 */
	void CaptureSrvHeapWatermark() { mSceneSrvHeapWatermark = mSrvHeap->GetAllocatedCount(); }

	/**
	 * @brief Replaces any currently loaded scene with @p models, uploads GPU resources, builds BLAS/TLAS/SBTs, and collects lights.
	 * @param models CPU models loaded on a background thread.
	 * @param reflectionsPipeline Hybrid RT pipeline whose SBT will be built.
	 * @param fullRtPipeline Full RT pipeline whose SBT will be built.
	 * @return true if at least one mesh was uploaded successfully; false otherwise.
	 */
	bool LoadMultipleScenes(
		std::vector<std::unique_ptr<Model>> models,
		RayTracingPipeline& reflectionsPipeline,
		RayTracingPipeline& fullRtPipeline);

	/**
	 * @brief Appends additional extension @p models to the active scene without re-uploading existing meshes, then rebuilds BLAS/TLAS/SBTs.
	 * @param models Extension CPU models to append.
	 * @param reflectionsPipeline Hybrid RT pipeline whose SBT will be rebuilt.
	 * @param fullRtPipeline Full RT pipeline whose SBT will be rebuilt.
	 * @return true if extension models were uploaded successfully; false if rolled back on error.
	 */
	bool AddExtensionScenes(
		std::vector<std::unique_ptr<Model>> models,
		RayTracingPipeline& reflectionsPipeline,
		RayTracingPipeline& fullRtPipeline);

	/**
	 * @brief Flushes the GPU, releases all scene meshes/textures/AS buffers, and rewinds the SRV heap to @ref mSceneSrvHeapWatermark.
	 */
	void Unload();

	/**
	 * @brief Builds the unified BLAS, single-instance TLAS, and Shader Binding Tables for both RT pipelines.
	 * @param reflectionsPipeline Hybrid RT pipeline whose SBT will be built.
	 * @param fullRtPipeline Full RT pipeline whose SBT will be built.
	 */
	void BuildAccelerationStructuresAndSBTs(
		RayTracingPipeline& reflectionsPipeline,
		RayTracingPipeline& fullRtPipeline);

	/**
	 * @brief Rebuilds SBTs for both RT pipelines using the currently loaded mesh buckets (e.g. after shader hot-reload).
	 * @param reflectionsPipeline Hybrid RT pipeline.
	 * @param fullRtPipeline Full RT pipeline.
	 */
	void RebuildPipelineSBTs(
		RayTracingPipeline& reflectionsPipeline,
		RayTracingPipeline& fullRtPipeline) const;

	/**
	 * @brief Sorts both single-sided and double-sided transparent mesh buckets back-to-front relative to @p cameraPos.
	 * @param cameraPos World-space camera position.
	 */
	void SortTransparentMeshes(const DirectX::XMFLOAT3& cameraPos);

	/**
	 * @brief Copies light counts and up to @ref cMaxLights lights into the per-frame constant buffer struct.
	 * @param cbData Destination CPU-side constant buffer structure.
	 */
	void SyncLightConstants(ConstantBufferData& cbData) const;

	/**
	 * @brief Updates the directional sun light RGB color and re-uploads the light buffer.
	 * @param r Red channel intensity.
	 * @param g Green channel intensity.
	 * @param b Blue channel intensity.
	 */
	void SetSunColor(float r, float g, float b);

	/** @brief Returns the configured directional sun RGB color. */
	DirectX::XMFLOAT3 GetSunColor() const { return mSunColor; }

	/**
	 * @brief Enables or disables the directional sun light and re-uploads the light buffer.
	 * @param enabled True to emit sun color, false to zero out sun contribution.
	 */
	void SetSunEnabled(bool enabled);

	/** @brief Returns whether the directional sun light is currently enabled. */
	bool GetSunEnabled() const { return mSunEnabled; }

	/**
	 * @brief Sets and normalizes the directional sun ray vector and re-uploads the light buffer.
	 * @param x Direction X component.
	 * @param y Direction Y component.
	 * @param z Direction Z component.
	 */
	void SetSunDirection(float x, float y, float z);

	/** @brief Returns the normalized directional sun ray vector. */
	DirectX::XMFLOAT3 GetSunDirection() const { return mSunDirection; }

	/** @brief Returns true if a scene is uploaded and ready for rendering. */
	bool IsLoaded() const { return mSceneLoaded; }

	/** @brief Returns true if at least one CPU model is currently held. */
	bool HasModels() const { return !mModels.empty(); }

	/** @brief Returns the number of currently loaded models. */
	size_t GetLoadedModelsCount() const { return mModels.size(); }

	/** @brief Returns the total number of GPU meshes across all 6 render buckets. */
	size_t GetTotalMeshCount() const;

	/** @brief Returns the number of point lights in the active scene. */
	UINT GetNumPointLights() const { return static_cast<UINT>(mNumPointLights); }

	/** @brief Returns the GPU virtual address of the top-level acceleration structure. */
	D3D12_GPU_VIRTUAL_ADDRESS GetTLASAddress() const { return mTLAS.Get()->GetGPUVirtualAddress(); }

	/** @brief Returns the GPU virtual address of the global StructuredBuffer<Light>. */
	D3D12_GPU_VIRTUAL_ADDRESS GetLightBufferAddress() const { return mGlobalLightBuffer.Get()->GetGPUVirtualAddress(); }

	/** @brief Returns bucket 0 (opaque single-sided meshes). */
	const std::vector<MeshGpuData>& GetOpaqueSingleSided() const { return mOpaqueSingleSidedMeshes; }

	/** @brief Returns bucket 1 (opaque double-sided meshes). */
	const std::vector<MeshGpuData>& GetOpaqueDoubleSided() const { return mOpaqueDoubleSidedMeshes; }

	/** @brief Returns bucket 2 (alpha-masked single-sided meshes). */
	const std::vector<MeshGpuData>& GetMaskedSingleSided() const { return mMaskedSingleSidedMeshes; }

	/** @brief Returns bucket 3 (alpha-masked double-sided meshes). */
	const std::vector<MeshGpuData>& GetMaskedDoubleSided() const { return mMaskedDoubleSidedMeshes; }

	/** @brief Returns bucket 4 (transparent single-sided meshes / decals). */
	const std::vector<MeshGpuData>& GetTransparentSingleSided() const { return mTransparentSingleSidedMeshes; }

	/** @brief Returns bucket 5 (transparent double-sided / transmissive meshes). */
	const std::vector<MeshGpuData>& GetTransparentDoubleSided() const { return mTransparentDoubleSidedMeshes; }
};
