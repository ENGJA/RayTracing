#pragma once
#include "RenderAPI/D3D12/D3D12Resource.h"
#include "RenderAPI/Depth/DepthBuffer.h"
#include "RenderAPI/Descriptors/DescriptorHeap.h"

/**
 * @brief Owns all resolution-dependent framebuffers (G-Buffer, depth buffers, RT/composite HDR targets, Phong target, and tonemap target)
 * along with their RTV, SRV, and UAV descriptors in root-signature-compatible contiguous blocks.
 */
class RenderTargets
{
public:
	static constexpr UINT kRequiredRtvCount = 6; // 5 G-Buffer RTVs + 1 Phong RTV

	// Depth buffers
	DepthBuffer renderDepth; ///< Render-resolution depth buffer (used by Hybrid G-Buffer pass).
	DepthBuffer nativeDepth; ///< Display-resolution depth buffer (used by Forward Phong pass).

	// G-Buffer & RT primary outputs (render resolution)
	D3D12Resource gbufferAlbedo;
	D3D12Resource gbufferNormal;
	D3D12Resource gbufferMaterial;
	D3D12Resource gbufferEmission;
	D3D12Resource gbufferVelocity;
	D3D12Resource rtDepth;

	// Ray tracing / composite intermediate HDR buffers (render resolution)
	D3D12Resource compositeOutput;
	D3D12Resource outAlbedo;
	D3D12Resource outAlbedoSpecular;

	// Display-resolution targets
	D3D12Resource phongOutput;
	D3D12Resource tonemapOutput;

	// RTV handles
	DescriptorHandle rtvGBufferAlbedo;
	DescriptorHandle rtvGBufferNormal;
	DescriptorHandle rtvGBufferMaterial;
	DescriptorHandle rtvGBufferEmissive;
	DescriptorHandle rtvGBufferVelocity;
	DescriptorHandle rtvPhongOutput;

	// Contiguous G-Buffer SRV table [t0..t4] for HybridRTGlobalRS: Albedo, Normal, Material, Depth, Emissive
	DescriptorHandle srvGBufferAlbedo;
	DescriptorHandle srvGBufferNormal;
	DescriptorHandle srvGBufferMaterial;
	DescriptorHandle srvDepth;
	DescriptorHandle srvGBufferEmissive;
	DescriptorHandle srvGBufferVelocity;

	// Contiguous DXR UAV table [u0..u6] for FullRTGlobalRS (and [u0..u2] for HybridRTGlobalRS)
	DescriptorHandle uavCompositeOutput;
	DescriptorHandle uavAlbedo;
	DescriptorHandle uavAlbedoSpecular;
	DescriptorHandle uavGBufferNormal;
	DescriptorHandle uavGBufferEmissive;
	DescriptorHandle uavGBufferMaterial;
	DescriptorHandle uavRTDepth;

	// Standalone SRVs / UAVs
	DescriptorHandle srvCompositeOutput;
	DescriptorHandle srvAlbedo;
	DescriptorHandle srvAlbedoSpecular;
	DescriptorHandle srvPhongOutput;
	DescriptorHandle uavTonemapOutput;

	/**
	 * @brief Allocates persistent descriptor slots from the global SRV/UAV and RTV heaps.
	 * Preserves contiguous ranges expected by HybridRTGlobalRS and FullRTGlobalRS.
	 */
	void AllocateDescriptors(DescriptorHeap& srvHeap, DescriptorHeap& rtvHeap);

	/**
	 * @brief Creates or resizes all render-resolution and display-resolution targets and updates their views.
	 */
	void Resize(
		ID3D12Device* device,
		UINT renderWidth,
		UINT renderHeight,
		UINT outputWidth,
		UINT outputHeight);
};
