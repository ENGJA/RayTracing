#pragma once
#include "RenderAPI/D3D12/D3D12Resource.h"
#include "RenderAPI/Depth/DepthBuffer.h"
#include "RenderAPI/Descriptors/DescriptorHeap.h"

/**
 * @brief Owns all resolution-dependent framebuffers (G-Buffer, depth buffers, RT/composite HDR targets, Phong target, and tonemap target)
 * along with their RTV, SRV, and UAV descriptors arranged in root-signature-compatible contiguous blocks.
 */
class RenderTargets
{
public:
	static constexpr UINT kRequiredRtvCount = 6; ///< Number of RTV slots required in the RTV heap (5 G-Buffer + 1 Phong).

	// Depth buffers
	DepthBuffer renderDepth; ///< Render-resolution depth buffer (used by Hybrid G-Buffer rasterization pass).
	DepthBuffer nativeDepth; ///< Display-resolution depth buffer (used by Forward Phong pass).

	// G-Buffer & RT primary outputs (render resolution)
	D3D12Resource gbufferAlbedo;   ///< G-Buffer base color target (R8G8B8A8_UNORM).
	D3D12Resource gbufferNormal;   ///< G-Buffer world-space normals (R16G16B16A16_FLOAT, RTV + UAV).
	D3D12Resource gbufferMaterial; ///< G-Buffer material parameters: x = roughness, y = metalness (R32G32_FLOAT, RTV + UAV).
	D3D12Resource gbufferEmission; ///< G-Buffer emissive radiance (R16G16B16A16_FLOAT, RTV + UAV).
	D3D12Resource gbufferVelocity; ///< G-Buffer 2D motion vectors (R16G16_FLOAT, RTV).
	D3D12Resource rtDepth;         ///< FullRT clip-space depth output written by RayGen (R32_FLOAT, UAV).

	// Ray tracing / composite intermediate HDR buffers (render resolution)
	D3D12Resource compositeOutput;   ///< Main HDR radiance output of Hybrid/FullRT passes (R16G16B16A16_FLOAT, UAV + SRV).
	D3D12Resource outAlbedo;         ///< Diffuse albedo guide output for DLSS-RR (R16G16B16A16_FLOAT, UAV + SRV).
	D3D12Resource outAlbedoSpecular; ///< Specular albedo / F0 guide output for DLSS-RR (R16G16B16A16_FLOAT, UAV + SRV).

	// Display-resolution targets
	D3D12Resource phongOutput;   ///< Forward Phong HDR output at native display resolution (R16G16B16A16_FLOAT, RTV + SRV).
	D3D12Resource tonemapOutput; ///< Tonemapped LDR output at native display resolution (R8G8B8A8_UNORM, UAV).

	// RTV handles
	DescriptorHandle rtvGBufferAlbedo;   ///< RTV for @ref gbufferAlbedo.
	DescriptorHandle rtvGBufferNormal;   ///< RTV for @ref gbufferNormal.
	DescriptorHandle rtvGBufferMaterial; ///< RTV for @ref gbufferMaterial.
	DescriptorHandle rtvGBufferEmissive; ///< RTV for @ref gbufferEmission.
	DescriptorHandle rtvGBufferVelocity; ///< RTV for @ref gbufferVelocity.
	DescriptorHandle rtvPhongOutput;     ///< RTV for @ref phongOutput.

	// Contiguous G-Buffer SRV table [t0..t4] for HybridRTGlobalRS: Albedo, Normal, Material, Depth, Emissive
	DescriptorHandle srvGBufferAlbedo;   ///< SRV t0 in HybridRTGlobalRS (@ref gbufferAlbedo).
	DescriptorHandle srvGBufferNormal;   ///< SRV t1 in HybridRTGlobalRS (@ref gbufferNormal).
	DescriptorHandle srvGBufferMaterial; ///< SRV t2 in HybridRTGlobalRS (@ref gbufferMaterial).
	DescriptorHandle srvDepth;           ///< SRV t3 in HybridRTGlobalRS (@ref renderDepth).
	DescriptorHandle srvGBufferEmissive; ///< SRV t4 in HybridRTGlobalRS (@ref gbufferEmission).
	DescriptorHandle srvGBufferVelocity; ///< SRV for @ref gbufferVelocity.

	// Contiguous DXR UAV table [u0..u6] for FullRTGlobalRS (and [u0..u2] for HybridRTGlobalRS)
	DescriptorHandle uavCompositeOutput; ///< UAV u0: final HDR color (@ref compositeOutput).
	DescriptorHandle uavAlbedo;          ///< UAV u1: diffuse albedo guide (@ref outAlbedo).
	DescriptorHandle uavAlbedoSpecular;  ///< UAV u2: specular albedo / F0 guide (@ref outAlbedoSpecular).
	DescriptorHandle uavGBufferNormal;   ///< UAV u3: world-space normals (@ref gbufferNormal).
	DescriptorHandle uavGBufferEmissive; ///< UAV u4: emissive radiance (@ref gbufferEmission).
	DescriptorHandle uavGBufferMaterial; ///< UAV u5: roughness/metalness (@ref gbufferMaterial).
	DescriptorHandle uavRTDepth;         ///< UAV u6: primary ray clip-space depth (@ref rtDepth).

	// Standalone SRVs / UAVs
	DescriptorHandle srvCompositeOutput; ///< SRV for @ref compositeOutput (sampled by Tonemap when DLSS is off).
	DescriptorHandle srvAlbedo;          ///< SRV for @ref outAlbedo.
	DescriptorHandle srvAlbedoSpecular;  ///< SRV for @ref outAlbedoSpecular.
	DescriptorHandle srvPhongOutput;     ///< SRV for @ref phongOutput (sampled by Tonemap in ForwardPhong mode).
	DescriptorHandle uavTonemapOutput;   ///< UAV for @ref tonemapOutput (written by ToneMapCS).

	/**
	 * @brief Allocates persistent descriptor slots from the global SRV/UAV and RTV heaps.
	 * @param srvHeap Global shader-visible CBV/SRV/UAV descriptor heap.
	 * @param rtvHeap Non-shader-visible RTV descriptor heap (must have at least @ref kRequiredRtvCount slots).
	 * @note Preserves contiguous SRV/UAV ranges required by HybridRTGlobalRS and FullRTGlobalRS.
	 */
	void AllocateDescriptors(DescriptorHeap& srvHeap, DescriptorHeap& rtvHeap);

	/**
	 * @brief Creates or recreates all render-resolution and display-resolution textures and refreshes their RTV/SRV/UAV views.
	 * @param device D3D12 device used to create resources and views.
	 * @param renderWidth Internal render width in pixels (e.g. DLSS optimal width).
	 * @param renderHeight Internal render height in pixels (e.g. DLSS optimal height).
	 * @param outputWidth Native display width in pixels.
	 * @param outputHeight Native display height in pixels.
	 */
	void Resize(
		ID3D12Device* device,
		UINT renderWidth,
		UINT renderHeight,
		UINT outputWidth,
		UINT outputHeight);
};
