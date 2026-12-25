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

enum class RenderMode
{
	ForwardPhong,
	RayTraced,
	Hybrid,
};

/**
 * @brief High-level DirectX 12 frame orchestrator coordinating render passes, GPU scene, render targets, DLSS-RR, and ImGui.
 */
class Renderer
{
private:
	// Core D3D12 objects (declared first so they are destroyed last)
	D3D12Device mDevice;
	Microsoft::WRL::ComPtr<IDXGIAdapter3> mAdapter;
	D3D12CommandQueue mCommandQueue;
	DXGISwapChain mSwapChain;
	D3D12CommandList mCommandList;

	DescriptorHeap mSrvHeap;
	DescriptorHeap mRtvHeap;
	UploadHeap mUploadHeap;
	HLSLCompiler mShaderCompiler;

	// Subsystems
	RenderTargets mTargets;
	GpuScene mScene;
	StreamlineDLSS mDLSS;
	ImGuiLayer mImGui;

	// Root signatures
	D3D12RootSignature mMeshRootSignature;
	D3D12RootSignature mTonemapRootSignature;
	D3D12RootSignature mRtGlobalRootSignature;
	D3D12RootSignature mFullRTGlobalRootSignature;

	// Raster & Compute PSOs
	D3D12PipelineState mPipelineStateOpaqueSingle;
	D3D12PipelineState mPipelineStateOpaqueDouble;
	D3D12PipelineState mPipelineStateMaskedSingle;
	D3D12PipelineState mPipelineStateMaskedDouble;

	D3D12PipelineState mPipelineStatePhongOpaqueSingle;
	D3D12PipelineState mPipelineStatePhongOpaqueDouble;
	D3D12PipelineState mPipelineStatePhongMaskedSingle;
	D3D12PipelineState mPipelineStatePhongMaskedDouble;
	D3D12PipelineState mPipelineStatePhongTransparentSingle;
	D3D12PipelineState mPipelineStatePhongTransparentDouble;

	D3D12PipelineState mPipelineStateTonemap;

	// DXR Pipelines
	RayTracingPipeline mReflectionsPipeline;
	RayTracingPipeline mFullRTPipeline;

	// Per-frame constant buffer & viewport state
	ConstantBufferData mConstantBufferData{};
	D3D12Resource mConstantBuffer;

	UINT mWidth = 0;
	UINT mHeight = 0;
	UINT mRenderWidth = 0;
	UINT mRenderHeight = 0;
	D3D12_VIEWPORT mViewport{};
	D3D12_RECT mScissorRect{};
	UINT mFrameCount = 0;

	// Rendering settings
	RenderMode mCurrentRenderMode = RenderMode::ForwardPhong;
	bool mShadowsEnabled = true;
	bool mReflectionsEnabled = true;
	int mMaxReflectionDepth = 1;
	int mMaxTransmissionDepth = 3;
	UINT mRISCandidates = 8;
	UINT mPointShadowRays = 1;

	void InitializeRootSignatures();
	void InitializePipelineState();
	void InitializeTonemapPipeline();
	void InitializeRayTracingPipelines();

	bool UploadFrameConstants(UINT backBufferIndex, size_t& outCbOffset);
	void DrawMesh(const MeshGpuData& mesh);

	void RenderPhong(const Camera& camera);
	void RenderHybrid(size_t cbOffset);
	void RenderFullRayTraced(size_t cbOffset);
	void ToneMap(D3D12_GPU_DESCRIPTOR_HANDLE srcSrvHandle, ID3D12Resource* srcResource);
	void CopyTonemapToSwapChain();

public:
	void Initialize(HWND hwnd, UINT width, UINT height);
	~Renderer();

	void OnResize(UINT width, UINT height);
	void Update(const Camera& camera);

	// Scene management
	bool LoadSceneFromModel(std::unique_ptr<Model> model);
	bool LoadMultipleScenes(std::vector<std::unique_ptr<Model>> models);
	bool AddExtensionScenes(std::vector<std::unique_ptr<Model>> models);
	void UnloadScene();
	bool HasScene() const { return mScene.HasModels(); }
	size_t GetLoadedModelsCount() const { return mScene.GetLoadedModelsCount(); }

	// ImGui & DPI
	void BeginImGuiFrame() { mImGui.BeginFrame(); }
	void OnDpiChanged(float newDpiScale) { mImGui.OnDpiChanged(newDpiScale); }
	float GetDpiScale() const { return mImGui.GetDpiScale(); }

	// Device info
	IDXGIAdapter3* GetAdapter() const { return mAdapter.Get(); }

	// DLSS
	void SetDLSSMode(sl::DLSSMode mode);
	sl::DLSSMode GetDLSSMode() const { return mDLSS.GetMode(); }

	// Render mode & RT parameters
	void SetRenderMode(RenderMode mode);
	RenderMode GetRenderMode() const { return mCurrentRenderMode; }

	void SetShadowsEnabled(bool enabled) { mShadowsEnabled = enabled; }
	bool GetShadowsEnabled() const { return mShadowsEnabled; }

	void SetReflectionsEnabled(bool enabled) { mReflectionsEnabled = enabled; }
	bool GetReflectionsEnabled() const { return mReflectionsEnabled; }

	void SetMaxReflectionDepth(UINT depth) { mMaxReflectionDepth = static_cast<int>(std::clamp(depth, 1u, Config::cMaxReflectionDepth)); }
	UINT GetMaxReflectionDepth() const { return static_cast<UINT>(mMaxReflectionDepth); }

	void SetMaxTransmissionDepth(UINT depth) { mMaxTransmissionDepth = static_cast<int>(std::clamp(depth, 0u, Config::cMaxTransmitionDepth)); }
	UINT GetMaxTransmissionDepth() const { return static_cast<UINT>(mMaxTransmissionDepth); }

	void SetRISCandidates(UINT n) { mRISCandidates = std::clamp(n, 0u, Config::cMaxRISCandidates); }
	UINT GetRISCandidates() const { return mRISCandidates; }

	void SetShadowRays(UINT n) { mPointShadowRays = std::clamp(n, 0u, Config::cMaxPointShadowRays); }
	UINT GetShadowRays() const { return mPointShadowRays; }

	// Sun & light queries
	void SetSunColor(float r, float g, float b) { mScene.SetSunColor(r, g, b); }
	DirectX::XMFLOAT3 GetSunColor() const { return mScene.GetSunColor(); }

	void SetSunEnabled(bool enabled) { mScene.SetSunEnabled(enabled); }
	bool GetSunEnabled() const { return mScene.GetSunEnabled(); }

	void SetSunDirection(float x, float y, float z) { mScene.SetSunDirection(x, y, z); }
	DirectX::XMFLOAT3 GetSunDirection() const { return mScene.GetSunDirection(); }

	UINT GetNumPointLights() const { return mScene.GetNumPointLights(); }
};
