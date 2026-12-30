#include "pch.h"
#include "D3D12Device.h"
#include "helpers.h"

void D3D12Device::Initialize(IDXGIAdapter* pAdapter)
{
	HRESULT hr = D3D12CreateDevice(pAdapter, D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(mDevice.ReleaseAndGetAddressOf()));
	ASSERT_HR(hr, "Failed to create D3D12 device");

	mCapabilities = {};

	D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
	if (SUCCEEDED(mDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5))))
	{
		mCapabilities.raytracingTier = options5.RaytracingTier;
		// RayTracingPipeline uses PipelineConfig1 and SKIP_PROCEDURAL_PRIMITIVES, which require DXR Tier 1.1+
		mCapabilities.supportsDXR = (options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1);
	}
}
