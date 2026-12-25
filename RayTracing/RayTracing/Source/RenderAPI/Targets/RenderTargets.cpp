#include "pch.h"
#include "RenderTargets.h"

namespace
{
	void CreateTexture2DSRV(ID3D12Device* device, ID3D12Resource* resource, DXGI_FORMAT format, D3D12_CPU_DESCRIPTOR_HANDLE handle)
	{
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Format = format;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		device->CreateShaderResourceView(resource, &srvDesc, handle);
	}

	void CreateTexture2DUAV(ID3D12Device* device, ID3D12Resource* resource, DXGI_FORMAT format, D3D12_CPU_DESCRIPTOR_HANDLE handle)
	{
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = format;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		uavDesc.Texture2D.MipSlice = 0;
		device->CreateUnorderedAccessView(resource, nullptr, &uavDesc, handle);
	}
}

void RenderTargets::AllocateDescriptors(DescriptorHeap& srvHeap, DescriptorHeap& rtvHeap)
{
	uavTonemapOutput = srvHeap.Allocate();

	// G-Buffer RTVs
	rtvGBufferAlbedo = rtvHeap.Allocate();
	rtvGBufferNormal = rtvHeap.Allocate();
	rtvGBufferMaterial = rtvHeap.Allocate();
	rtvGBufferEmissive = rtvHeap.Allocate();
	rtvGBufferVelocity = rtvHeap.Allocate();

	// Contiguous G-Buffer SRVs (t0..t4 in HybridRTGlobalRS): Albedo, Normal, Material, Depth, Emissive
	srvGBufferAlbedo = srvHeap.Allocate();
	srvGBufferNormal = srvHeap.Allocate();
	srvGBufferMaterial = srvHeap.Allocate();
	srvDepth = srvHeap.Allocate();
	srvGBufferEmissive = srvHeap.Allocate();
	srvGBufferVelocity = srvHeap.Allocate();

	srvCompositeOutput = srvHeap.Allocate();

	// Contiguous DXR UAVs (u0..u6 in FullRTGlobalRS; u0..u2 in HybridRTGlobalRS)
	uavCompositeOutput = srvHeap.Allocate();
	uavAlbedo = srvHeap.Allocate();
	uavAlbedoSpecular = srvHeap.Allocate();
	uavGBufferNormal = srvHeap.Allocate();
	uavGBufferEmissive = srvHeap.Allocate();
	uavGBufferMaterial = srvHeap.Allocate();
	uavRTDepth = srvHeap.Allocate();

	srvAlbedo = srvHeap.Allocate();
	srvAlbedoSpecular = srvHeap.Allocate();

	// Forward Phong target
	rtvPhongOutput = rtvHeap.Allocate();
	srvPhongOutput = srvHeap.Allocate();
}

void RenderTargets::Resize(
	ID3D12Device* device,
	UINT renderWidth,
	UINT renderHeight,
	UINT outputWidth,
	UINT outputHeight)
{
	// 1. Depth buffers
	nativeDepth.Initialize(device, outputWidth, outputHeight);
	renderDepth.Initialize(device, renderWidth, renderHeight);
	renderDepth.GetResource()->SetName(L"Depth Buffer");
	nativeDepth.GetResource()->SetName(L"Native Depth Buffer");
	CreateTexture2DSRV(device, renderDepth.GetResource(), DXGI_FORMAT_R32_FLOAT, srvDepth.cpuHandle);

	// 2. G-Buffer & RT Depth (render resolution)
	const auto albedoDesc = CD3DX12_RESOURCE_DESC::Tex2D(
		DXGI_FORMAT_R8G8B8A8_UNORM, renderWidth, renderHeight, 1, 1, 1, 0,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
	const auto normalDesc = CD3DX12_RESOURCE_DESC::Tex2D(
		DXGI_FORMAT_R16G16B16A16_FLOAT, renderWidth, renderHeight, 1, 1, 1, 0,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	const auto materialDesc = CD3DX12_RESOURCE_DESC::Tex2D(
		DXGI_FORMAT_R32G32_FLOAT, renderWidth, renderHeight, 1, 1, 1, 0,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	const auto emissiveDesc = CD3DX12_RESOURCE_DESC::Tex2D(
		DXGI_FORMAT_R16G16B16A16_FLOAT, renderWidth, renderHeight, 1, 1, 1, 0,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	const auto velocityDesc = CD3DX12_RESOURCE_DESC::Tex2D(
		DXGI_FORMAT_R16G16_FLOAT, renderWidth, renderHeight, 1, 1, 1, 0,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
	const auto rtDepthDesc = CD3DX12_RESOURCE_DESC::Tex2D(
		DXGI_FORMAT_R32_FLOAT, renderWidth, renderHeight, 1, 1, 1, 0,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

	const D3D12_CLEAR_VALUE clearBlack    = { DXGI_FORMAT_R8G8B8A8_UNORM,     { 0.0f, 0.0f, 0.0f, 1.0f } };
	const D3D12_CLEAR_VALUE clearNormal   = { DXGI_FORMAT_R16G16B16A16_FLOAT, { 0.5f, 0.5f, 1.0f, 1.0f } };
	const D3D12_CLEAR_VALUE clearMaterial = { DXGI_FORMAT_R32G32_FLOAT,       { 0.0f, 0.0f, 0.0f, 1.0f } };
	const D3D12_CLEAR_VALUE clearEmissive = { DXGI_FORMAT_R16G16B16A16_FLOAT, { 0.0f, 0.0f, 0.0f, 1.0f } };
	const D3D12_CLEAR_VALUE clearVelocity = { DXGI_FORMAT_R16G16_FLOAT,       { 0.0f, 0.0f, 0.0f, 1.0f } };

	gbufferAlbedo.Initialize(device, albedoDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, &clearBlack);
	gbufferNormal.Initialize(device, normalDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, &clearNormal);
	gbufferMaterial.Initialize(device, materialDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, &clearMaterial);
	gbufferEmission.Initialize(device, emissiveDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, &clearEmissive);
	gbufferVelocity.Initialize(device, velocityDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, &clearVelocity);
	rtDepth.Initialize(device, rtDepthDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);

	gbufferAlbedo.Get()->SetName(L"G-Buffer Albedo");
	gbufferNormal.Get()->SetName(L"G-Buffer Normal");
	gbufferMaterial.Get()->SetName(L"G-Buffer Material");
	gbufferEmission.Get()->SetName(L"G-Buffer Emissive");
	gbufferVelocity.Get()->SetName(L"G-Buffer Velocity");
	rtDepth.Get()->SetName(L"RT Depth Texture");

	device->CreateRenderTargetView(gbufferAlbedo.Get(), nullptr, rtvGBufferAlbedo.cpuHandle);
	device->CreateRenderTargetView(gbufferNormal.Get(), nullptr, rtvGBufferNormal.cpuHandle);
	device->CreateRenderTargetView(gbufferMaterial.Get(), nullptr, rtvGBufferMaterial.cpuHandle);
	device->CreateRenderTargetView(gbufferEmission.Get(), nullptr, rtvGBufferEmissive.cpuHandle);
	device->CreateRenderTargetView(gbufferVelocity.Get(), nullptr, rtvGBufferVelocity.cpuHandle);

	CreateTexture2DSRV(device, gbufferAlbedo.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, srvGBufferAlbedo.cpuHandle);
	CreateTexture2DSRV(device, gbufferNormal.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, srvGBufferNormal.cpuHandle);
	CreateTexture2DSRV(device, gbufferMaterial.Get(), DXGI_FORMAT_R32G32_FLOAT, srvGBufferMaterial.cpuHandle);
	CreateTexture2DSRV(device, gbufferEmission.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, srvGBufferEmissive.cpuHandle);
	CreateTexture2DSRV(device, gbufferVelocity.Get(), DXGI_FORMAT_R16G16_FLOAT, srvGBufferVelocity.cpuHandle);

	CreateTexture2DUAV(device, gbufferNormal.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, uavGBufferNormal.cpuHandle);
	CreateTexture2DUAV(device, gbufferMaterial.Get(), DXGI_FORMAT_R32G32_FLOAT, uavGBufferMaterial.cpuHandle);
	CreateTexture2DUAV(device, gbufferEmission.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, uavGBufferEmissive.cpuHandle);
	CreateTexture2DUAV(device, rtDepth.Get(), DXGI_FORMAT_R32_FLOAT, uavRTDepth.cpuHandle);

	// 3. Composite & RT Albedo / SpecularAlbedo HDR outputs (render resolution)
	const auto hdrUavDesc = CD3DX12_RESOURCE_DESC::Tex2D(
		DXGI_FORMAT_R16G16B16A16_FLOAT, renderWidth, renderHeight, 1, 1, 1, 0,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

	compositeOutput.Initialize(device, hdrUavDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
	outAlbedo.Initialize(device, hdrUavDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
	outAlbedoSpecular.Initialize(device, hdrUavDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);

	compositeOutput.Get()->SetName(L"Composite Output Texture");
	outAlbedo.Get()->SetName(L"RT Out Albedo Texture");
	outAlbedoSpecular.Get()->SetName(L"RT Out AlbedoSpecular Texture");

	CreateTexture2DUAV(device, compositeOutput.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, uavCompositeOutput.cpuHandle);
	CreateTexture2DSRV(device, compositeOutput.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, srvCompositeOutput.cpuHandle);

	CreateTexture2DUAV(device, outAlbedo.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, uavAlbedo.cpuHandle);
	CreateTexture2DSRV(device, outAlbedo.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, srvAlbedo.cpuHandle);

	CreateTexture2DUAV(device, outAlbedoSpecular.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, uavAlbedoSpecular.cpuHandle);
	CreateTexture2DSRV(device, outAlbedoSpecular.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, srvAlbedoSpecular.cpuHandle);

	// 4. Forward Phong HDR output (display resolution)
	const auto phongDesc = CD3DX12_RESOURCE_DESC::Tex2D(
		DXGI_FORMAT_R16G16B16A16_FLOAT, outputWidth, outputHeight, 1, 1, 1, 0,
		D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
	const D3D12_CLEAR_VALUE clearPhong = { DXGI_FORMAT_R16G16B16A16_FLOAT, { 0.0f, 0.0f, 0.0f, 1.0f } };

	phongOutput.Initialize(device, phongDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, &clearPhong);
	phongOutput.Get()->SetName(L"Phong Output Texture");
	device->CreateRenderTargetView(phongOutput.Get(), nullptr, rtvPhongOutput.cpuHandle);
	CreateTexture2DSRV(device, phongOutput.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, srvPhongOutput.cpuHandle);

	// 5. Tonemap LDR output (display resolution)
	const auto tonemapDesc = CD3DX12_RESOURCE_DESC::Tex2D(
		DXGI_FORMAT_R8G8B8A8_UNORM, outputWidth, outputHeight, 1, 1, 1, 0,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

	tonemapOutput.Initialize(device, tonemapDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
	tonemapOutput.Get()->SetName(L"Tonemap Output Texture");
	CreateTexture2DUAV(device, tonemapOutput.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, uavTonemapOutput.cpuHandle);
}
