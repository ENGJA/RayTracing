#pragma once

/**
 * @brief Hardware and driver feature support flags queried at device initialization.
 */
struct GpuCapabilities
{
	bool supportsDXR = false;                                           ///< True if the GPU supports the required DXR tier (1.1+).
	D3D12_RAYTRACING_TIER raytracingTier = D3D12_RAYTRACING_TIER_NOT_SUPPORTED; ///< Reported D3D12 ray tracing tier.
	bool supportsDLSSRR = false;                                        ///< True if Streamline reports DLSS Ray Reconstruction support on this adapter.
};

/**
 * @brief RAII wrapper for ID3D12Device5.
 */
class D3D12Device
{
private:
	Microsoft::WRL::ComPtr<ID3D12Device5> mDevice; ///< Native logical D3D12 device.
	GpuCapabilities mCapabilities{};               ///< Queried device capabilities.

public:
	/**
	 * @brief Creates the logical D3D12 device from the given adapter and queries feature support.
	 * @param pAdapter DXGI adapter.
	 */
	void Initialize(IDXGIAdapter* pAdapter);

	/**
	 * @brief Returns the native device pointer.
	 */
	ID3D12Device5* Get() const { return mDevice.Get(); }

	/**
	 * @brief Returns hardware capabilities queried during initialization.
	 */
	const GpuCapabilities& GetCapabilities() const { return mCapabilities; }
};
