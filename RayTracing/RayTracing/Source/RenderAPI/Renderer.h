#pragma once

#include "Camera/Camera.h"
#include "D3D12/Command/D3D12CommandList.h"
#include "D3D12/Command/D3D12CommandQueue.h"
#include "D3D12/D3D12Device.h"
#include "D3D12/D3D12PipelineState.h"
#include "D3D12/D3D12Resource.h"
#include "D3D12/D3D12RootSignature.h"
#include "DataTypes.h"
#include "Descriptors/DescriptorHeap.h"
#include "DXGI/DXGISwapChain.h"
#include "HLSL/HLSLCompiler.h"
#include "RT/RayTracingPipeline.h"

#include "DLSS/StreamlineDLSS.h"
#include "ImGui/ImGuiLayer.h"
#include "Scene/GpuScene.h"
#include "Targets/RenderTargets.h"

/**
 * @brief Active rendering pipeline mode.
 */
enum class RenderMode
{
	ForwardPhong, ///< Classic forward rasterization with Blinn-Phong shading.
	RayTraced,    ///< Full DXR ray tracing (primary rays, RIS shadows, reflections, transmission, decals).
	Hybrid,       ///< Deferred G-Buffer rasterization followed by DXR lighting and reflections.
};

/**
 * @brief High-level DirectX 12 frame orchestrator coordinating render passes, GPU scene, render targets, DLSS-RR, and ImGui.
 */
class Renderer
{
private:
	// Core D3D12 objects (declared first so they are destroyed last)
	D3D12Device mDevice;							///< Logical DXR-capable D3D12 device.
	GpuCapabilities mCapabilities{};				///< Hardware and driver feature support flags.
	Microsoft::WRL::ComPtr<IDXGIAdapter3> mAdapter; ///< Selected DXGI adapter (also exposed for VRAM monitoring).
	D3D12CommandQueue mCommandQueue;				///< Direct command queue and per-frame fence synchronization.
	DXGISwapChain mSwapChain;						///< Presentation swap chain and back buffers.
	D3D12CommandList mCommandList;					///< Graphics command list with per-frame command allocators.

	DescriptorHeap mSrvHeap;		///< Global shader-visible CBV/SRV/UAV descriptor heap.
	DescriptorHeap mRtvHeap;		///< Non-shader-visible RTV heap for G-Buffer and Phong render targets.
	UploadHeap mUploadHeap;			///< Shared linear upload heap for geometry and texture staging.
	HLSLCompiler mShaderCompiler;	///< DXC shader compiler wrapper.

	// Subsystems
	RenderTargets mTargets;  ///< Resolution-dependent framebuffers and descriptor handles.
	GpuScene mScene;         ///< Loaded models, GPU meshes, textures, lights, and DXR acceleration structures.
	StreamlineDLSS mDLSS;    ///< NVIDIA Streamline & DLSS Ray Reconstruction manager.
	ImGuiLayer mImGui;       ///< Dear ImGui context and DX12/Win32 rendering layer.

	// Root signatures
	D3D12RootSignature mMeshRootSignature;			///< Graphics root signature for Phong and Hybrid G-Buffer passes.
	D3D12RootSignature mTonemapRootSignature;		///< Compute root signature for ToneMapCS.
	D3D12RootSignature mRtGlobalRootSignature;		///< Global DXR root signature for Hybrid DeferredRT.
	D3D12RootSignature mFullRTGlobalRootSignature;	///< Global DXR root signature for FullRT.

	// Hybrid G-Buffer PSOs
	D3D12PipelineState mPipelineStateOpaqueSingle; ///< Deferred G-Buffer PSO for opaque single-sided geometry.
	D3D12PipelineState mPipelineStateOpaqueDouble; ///< Deferred G-Buffer PSO for opaque double-sided geometry.
	D3D12PipelineState mPipelineStateMaskedSingle; ///< Deferred G-Buffer PSO for alpha-tested single-sided geometry.
	D3D12PipelineState mPipelineStateMaskedDouble; ///< Deferred G-Buffer PSO for alpha-tested double-sided geometry.

	// Forward Phong PSOs
	D3D12PipelineState mPipelineStatePhongOpaqueSingle;      ///< Forward Phong PSO for opaque single-sided geometry.
	D3D12PipelineState mPipelineStatePhongOpaqueDouble;      ///< Forward Phong PSO for opaque double-sided geometry.
	D3D12PipelineState mPipelineStatePhongMaskedSingle;      ///< Forward Phong PSO for alpha-tested single-sided geometry.
	D3D12PipelineState mPipelineStatePhongMaskedDouble;      ///< Forward Phong PSO for alpha-tested double-sided geometry.
	D3D12PipelineState mPipelineStatePhongTransparentSingle; ///< Forward Phong PSO for transparent single-sided geometry.
	D3D12PipelineState mPipelineStatePhongTransparentDouble; ///< Forward Phong PSO for transparent double-sided geometry.

	D3D12PipelineState mPipelineStateTonemap; ///< Compute PSO for HDR-to-LDR tonemapping.

	// DXR Pipelines
	RayTracingPipeline mReflectionsPipeline; ///< DXR pipeline running DeferredRT.hlsl (Hybrid mode).
	RayTracingPipeline mFullRTPipeline;      ///< DXR pipeline running FullRT.hlsl (RayTraced mode).

	// Per-frame constant buffer & viewport state
	ConstantBufferData mConstantBufferData{}; ///< CPU-side staging copy of per-frame shader constants.
	D3D12Resource mConstantBuffer;            ///< Ring-buffered upload-heap constant buffer (1 aligned slice per frame in flight).

	UINT mWidth = 0;            ///< Native display / swap chain width in pixels.
	UINT mHeight = 0;           ///< Native display / swap chain height in pixels.
	UINT mRenderWidth = 0;      ///< Internal render width in pixels (may be lower than @ref mWidth when DLSS is active).
	UINT mRenderHeight = 0;     ///< Internal render height in pixels.
	D3D12_VIEWPORT mViewport{}; ///< Full-resolution viewport for Forward Phong rendering.
	D3D12_RECT mScissorRect{};  ///< Full-resolution scissor rectangle.
	UINT mFrameCount = 0;       ///< Total rendered frames counter (used for RNG seeding and Halton jitter).

	// Rendering settings
	RenderMode mCurrentRenderMode = RenderMode::ForwardPhong; ///< Active render pipeline mode.
	bool mShadowsEnabled = true;                              ///< Enables/disables RT shadow rays.
	bool mReflectionsEnabled = true;                          ///< Enables/disables RT glossy reflections.
	int mMaxReflectionDepth = 1;                              ///< Maximum recursive reflection bounce depth.
	int mMaxTransmissionDepth = 3;                            ///< Maximum recursive refraction/transparency depth.
	UINT mRISCandidates = 8;                                  ///< Number of RIS light candidates sampled per shadow ray.
	UINT mPointShadowRays = 1;                                ///< Number of RIS point-light shadow rays per pixel.

	/**
	 * @brief Creates the mesh graphics root signature and tonemap compute root signature.
	 */
	void InitializeRootSignatures();

	/**
	 * @brief Compiles raster shaders and creates all Hybrid G-Buffer and Forward Phong PSOs.
	 */
	void InitializePipelineState();

	/**
	 * @brief Compiles tonemap compute shader and creates the tonemapping compute PSO.
	 */
	void InitializeTonemapPipeline();

	/**
	 * @brief Compiles shaders for deffered and full ray tracing, builds DXR state objects, and rebuilds SBTs if a scene is loaded.
	 */
	void InitializeRayTracingPipelines();

	/**
	 * @brief Rebuilds Shader Binding Tables for both DXR pipelines from the active scene's mesh buckets.
	 */
	void RebuildPipelineSBTs();

	/**
	 * @brief Syncs light constants, waits for the frame slot fence, and uploads @ref mConstantBufferData to the GPU ring buffer.
	 * @param backBufferIndex Current swap chain back buffer index selecting the ring-buffer slice.
	 * @param outCbOffset Receives the byte offset of the uploaded slice inside @ref mConstantBuffer.
	 * @return true on success; false if mapping @ref mConstantBuffer failed (e.g. device removed).
	 */
	bool UploadFrameConstants(UINT backBufferIndex, size_t& outCbOffset);

	/**
	 * @brief Binds vertex/index buffers, material texture table, and material constants, then issues an indexed draw call.
	 * @param mesh GPU mesh to draw.
	 */
	void DrawMesh(const MeshGpuData& mesh);

	/**
	 * @brief Executes the Forward Phong rasterization pass into @ref RenderTargets::phongOutput.
	 * @param camera Active scene camera.
	 */
	void RenderPhong(const Camera& camera);

	/**
	 * @brief Executes the Hybrid pass: G-Buffer rasterization followed by DeferredRT ray tracing.
	 * @param cbOffset Byte offset into @ref mConstantBuffer for the current frame.
	 */
	void RenderHybrid(size_t cbOffset);

	/**
	 * @brief Executes the FullRT ray tracing pass writing radiance and G-Buffer guides in a single DXR dispatch.
	 * @param cbOffset Byte offset into @ref mConstantBuffer for the current frame.
	 */
	void RenderFullRayTraced(size_t cbOffset);

	/**
	 * @brief Runs the ToneMapCS compute shader on @p srcSrvHandle into @ref RenderTargets::tonemapOutput and returns @p srcResource to COMMON.
	 * @param srcSrvHandle GPU descriptor handle of the HDR input texture (Phong, Composite, or DLSS output).
	 * @param srcResource Underlying HDR input resource to transition back to COMMON after tonemapping.
	 */
	void ToneMap(D3D12_GPU_DESCRIPTOR_HANDLE srcSrvHandle, ID3D12Resource* srcResource);

	/**
	 * @brief Copies @ref RenderTargets::tonemapOutput to the current swap chain back buffer and leaves it in RENDER_TARGET state for ImGui.
	 */
	void CopyTonemapToSwapChain();

public:
	/**
	 * @brief Initializes Streamline, D3D12 device/swap chain, heaps, pipelines, render targets, scene subsystem, and ImGui.
	 * @param hwnd Native Win32 window handle.
	 * @param width Initial client area width in pixels.
	 * @param height Initial client area height in pixels.
	 */
	void Initialize(HWND hwnd, UINT width, UINT height);

	/**
	 * @brief Flushes the GPU and shuts down ImGui, scene resources, and Streamline in safe dependency order.
	 */
	~Renderer();

	/**
	 * @brief Recreates swap chain buffers, DLSS viewport, render targets, and viewport/scissor rects for a new window size.
	 * @param width New client width in pixels.
	 * @param height New client height in pixels.
	 */
	void OnResize(UINT width, UINT height);

	/**
	 * @brief Records and submits a full frame (active render mode, optional DLSS-RR, tonemapping, ImGui overlay) and presents it.
	 * @param camera Active camera providing view/projection matrices and clipping planes.
	 */
	void Update(const Camera& camera);

	/**
	 * @brief Loads a single CPU model as the active scene.
	 * @param model Model loaded on a background thread.
	 * @return true if uploaded successfully; false otherwise.
	 */
	bool LoadSceneFromModel(std::unique_ptr<Model> model);

	/**
	 * @brief Replaces the active scene with one or more CPU models and resets DLSS history.
	 * @param models Vector of models loaded on a background thread.
	 * @return true if at least one mesh was uploaded successfully; false otherwise.
	 */
	bool LoadMultipleScenes(std::vector<std::unique_ptr<Model>> models);

	/**
	 * @brief Appends extension models to the active scene without re-uploading existing meshes and resets DLSS history.
	 * @param models Extension models loaded on a background thread.
	 * @return true if added successfully; false if rolled back on error.
	 */
	bool AddExtensionScenes(std::vector<std::unique_ptr<Model>> models);

	/**
	 * @brief Unloads the active scene, reclaims scene SRV descriptors, clears light constants, and resets DLSS history.
	 */
	void UnloadScene();

	/** @brief Returns true if any model is currently loaded. */
	bool HasScene() const { return mScene.HasModels(); }

	/** @brief Returns the number of currently loaded models. */
	size_t GetLoadedModelsCount() const { return mScene.GetLoadedModelsCount(); }

	/** @brief Begins a new ImGui frame (delegates to @ref ImGuiLayer::BeginFrame). */
	void BeginImGuiFrame() { mImGui.BeginFrame(); }

	/**
	 * @brief Updates UI scaling on window DPI change.
	 * @param newDpiScale New DPI scale factor (1.0f = 96 DPI).
	 */
	void OnDpiChanged(float newDpiScale) { mImGui.OnDpiChanged(newDpiScale); }

	/** @brief Returns the current UI DPI scale factor. */
	float GetDpiScale() const { return mImGui.GetDpiScale(); }

	/** @brief Returns the active DXGI adapter (used by PerformanceMonitor for VRAM queries). */
	IDXGIAdapter3* GetAdapter() const { return mAdapter.Get(); }

	/** @brief Returns queried GPU feature support flags (DXR, DLSS-RR). */
	const GpuCapabilities& GetCapabilities() const { return mCapabilities; }

	/**
	 * @brief Changes the DLSS-RR quality mode and resizes internal render targets accordingly.
	 * @param mode Desired DLSS quality preset (or sl::DLSSMode::eOff).
	 */
	void SetDLSSMode(sl::DLSSMode mode);

	/** @brief Returns the active DLSS-RR quality mode. */
	sl::DLSSMode GetDLSSMode() const { return mDLSS.GetMode(); }

	/**
	 * @brief Switches the active rendering mode and resets DLSS temporal history if changed.
	 * @param mode Target render mode.
	 */
	void SetRenderMode(RenderMode mode);

	/** @brief Returns the active rendering mode. */
	RenderMode GetRenderMode() const { return mCurrentRenderMode; }

	/** @brief Enables or disables ray-traced shadows. */
	void SetShadowsEnabled(bool enabled) { mShadowsEnabled = enabled; }

	/** @brief Returns whether ray-traced shadows are enabled. */
	bool GetShadowsEnabled() const { return mShadowsEnabled; }

	/** @brief Enables or disables ray-traced glossy reflections. */
	void SetReflectionsEnabled(bool enabled) { mReflectionsEnabled = enabled; }

	/** @brief Returns whether ray-traced glossy reflections are enabled. */
	bool GetReflectionsEnabled() const { return mReflectionsEnabled; }

	/**
	 * @brief Sets maximum recursive reflection bounce depth (clamped to [1, Config::cMaxReflectionDepth]).
	 * @param depth Desired maximum reflection depth.
	 */
	void SetMaxReflectionDepth(UINT depth) { mMaxReflectionDepth = static_cast<int>(std::clamp(depth, 1u, Config::cMaxReflectionDepth)); }

	/** @brief Returns the current maximum reflection bounce depth. */
	UINT GetMaxReflectionDepth() const { return static_cast<UINT>(mMaxReflectionDepth); }

	/**
	 * @brief Sets maximum recursive transmission/transparency depth (clamped to [0, Config::cMaxTransmitionDepth]).
	 * @param depth Desired maximum transmission depth.
	 */
	void SetMaxTransmissionDepth(UINT depth) { mMaxTransmissionDepth = static_cast<int>(std::clamp(depth, 0u, Config::cMaxTransmitionDepth)); }

	/** @brief Returns the current maximum transmission/transparency depth. */
	UINT GetMaxTransmissionDepth() const { return static_cast<UINT>(mMaxTransmissionDepth); }

	/**
	 * @brief Sets the number of RIS light candidates evaluated per point-light shadow pass (clamped to [0, Config::cMaxRISCandidates]).
	 * @param n Candidate count.
	 */
	void SetRISCandidates(UINT n) { mRISCandidates = std::clamp(n, 0u, Config::cMaxRISCandidates); }

	/** @brief Returns the current number of RIS light candidates. */
	UINT GetRISCandidates() const { return mRISCandidates; }

	/**
	 * @brief Sets the number of RIS point-light shadow rays traced per pixel (clamped to [0, Config::cMaxPointShadowRays]).
	 * @param n Shadow ray count.
	 */
	void SetShadowRays(UINT n) { mPointShadowRays = std::clamp(n, 0u, Config::cMaxPointShadowRays); }

	/** @brief Returns the current number of RIS point-light shadow rays per pixel. */
	UINT GetShadowRays() const { return mPointShadowRays; }

	/**
	 * @brief Sets the directional sun light RGB color.
	 * @param r Red channel intensity.
	 * @param g Green channel intensity.
	 * @param b Blue channel intensity.
	 */
	void SetSunColor(float r, float g, float b) { mScene.SetSunColor(r, g, b); }

	/** @brief Returns the configured directional sun light RGB color. */
	DirectX::XMFLOAT3 GetSunColor() const { return mScene.GetSunColor(); }

	/** @brief Enables or disables the directional sun light. */
	void SetSunEnabled(bool enabled) { mScene.SetSunEnabled(enabled); }

	/** @brief Returns whether the directional sun light is enabled. */
	bool GetSunEnabled() const { return mScene.GetSunEnabled(); }

	/**
	 * @brief Sets and normalizes the directional sun ray direction.
	 * @param x Direction X component.
	 * @param y Direction Y component.
	 * @param z Direction Z component.
	 */
	void SetSunDirection(float x, float y, float z) { mScene.SetSunDirection(x, y, z); }

	/** @brief Returns the normalized directional sun ray direction. */
	DirectX::XMFLOAT3 GetSunDirection() const { return mScene.GetSunDirection(); }

	/** @brief Returns the number of point lights in the active scene (used for UI slider bounds). */
	UINT GetNumPointLights() const { return mScene.GetNumPointLights(); }
};
