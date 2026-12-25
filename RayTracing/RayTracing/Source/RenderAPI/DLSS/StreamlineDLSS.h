#pragma once
#include "RenderAPI/D3D12/D3D12Resource.h"
#include "RenderAPI/Descriptors/DescriptorHeap.h"
#include "RenderAPI/DXGI/DXGISwapChain.h"

#include <streamline/sl.h>
#include <streamline/sl_dlss.h>
#include <streamline/sl_dlss_d.h>

/**
 * @brief Per-frame camera and G-Buffer inputs for DLSS Ray Reconstruction evaluation.
 */
struct DLSSFrameInputs
{
	DirectX::XMMATRIX view;
	DirectX::XMMATRIX proj;
	DirectX::XMMATRIX invView;
	DirectX::XMMATRIX invProj;
	DirectX::XMFLOAT3 cameraPos{};
	DirectX::XMFLOAT3 cameraForward{};
	float nearZ = 0.1f;
	float farZ = 1000.0f;
	float fovY = 1.0f;
	float aspectRatio = 1.0f;
	UINT frameIndex = 0;
	UINT renderWidth = 0;
	UINT renderHeight = 0;
	UINT outputWidth = 0;
	UINT outputHeight = 0;

	ID3D12Resource* inputColor = nullptr;
	ID3D12Resource* depth = nullptr;
	ID3D12Resource* motionVectors = nullptr;
	ID3D12Resource* albedo = nullptr;
	ID3D12Resource* specularAlbedo = nullptr;
	ID3D12Resource* normals = nullptr;
	ID3D12Resource* roughness = nullptr;
	ID3D12Resource* emissive = nullptr;
};

/**
 * @brief Encapsulates NVIDIA Streamline initialization, DLSS Ray Reconstruction (DLSS-RR) lifecycle, and Halton camera jitter.
 */
class StreamlineDLSS
{
private:
	D3D12Resource mOutputTexture;
	DescriptorHandle mUavHandle;
	DescriptorHandle mSrvHandle;

	DirectX::XMMATRIX mPrevViewMatrix = DirectX::XMMatrixIdentity();
	DirectX::XMMATRIX mPrevProjMatrix = DirectX::XMMatrixIdentity();

	sl::DLSSMode mMode = sl::DLSSMode::eMaxQuality;
	sl::DLSSDOptions mOptions{};
	sl::ViewportHandle mViewport{ 0 };

	DirectX::XMFLOAT2 mJitterNormalized{ 0.0f, 0.0f };
	DirectX::XMFLOAT2 mJitterPixels{ 0.0f, 0.0f };

	bool mStreamlineInitialized = false;
	bool mEnabled = false;
	bool mResetHistory = true;

public:
	/**
	 * @brief Initializes Streamline SDK. Must be called before any DXGI/D3D12 calls.
	 */
	void InitializeStreamline();

	/**
	 * @brief Binds the D3D12 device and upgrades the swap chain to Streamline's proxy.
	 */
	void BindDeviceAndSwapChain(ID3D12Device* device, DXGISwapChain& swapChain);

	/**
	 * @brief Allocates persistent UAV/SRV slots for the DLSS output texture.
	 */
	void AllocateDescriptors(DescriptorHeap& srvHeap);

	/**
	 * @brief Configures DLSS-RR for the target output dimensions and computes optimal render resolution.
	 */
	void ConfigureViewport(
		ID3D12Device* device,
		UINT outputWidth,
		UINT outputHeight,
		UINT& outRenderWidth,
		UINT& outRenderHeight);

	/**
	 * @brief Changes the DLSS quality mode. Returns true if the mode changed and render targets must be resized.
	 */
	bool SetMode(
		sl::DLSSMode mode,
		ID3D12Device* device,
		UINT outputWidth,
		UINT outputHeight,
		UINT& outRenderWidth,
		UINT& outRenderHeight);

	/**
	 * @brief Evaluates DLSS-RR for the current frame.
	 */
	void Evaluate(ID3D12GraphicsCommandList* cmdList, const DLSSFrameInputs& inputs);

	/**
	 * @brief Advances the 16-phase Halton sub-pixel jitter offset.
	 */
	void UpdateJitter(UINT frameIndex, UINT renderWidth, UINT renderHeight);

	/**
	 * @brief Stores current camera matrices for next frame's temporal reprojection.
	 */
	void RecordCameraHistory(const DirectX::XMMATRIX& view, const DirectX::XMMATRIX& proj);

	/**
	 * @brief Flags temporal history to be discarded on the next Evaluate() call (e.g. scene load or render mode switch).
	 */
	void ResetHistory() { mResetHistory = true; }

	/**
	 * @brief Frees DLSS-RR resources, releases the proxy swap chain, and shuts down Streamline.
	 */
	void Shutdown(DXGISwapChain& swapChain);

	bool IsEnabled() const { return mEnabled; }
	sl::DLSSMode GetMode() const { return mMode; }
	DirectX::XMFLOAT2 GetJitterNormalized() const { return mJitterNormalized; }
	ID3D12Resource* GetOutputResource() const { return mOutputTexture.Get(); }
	DescriptorHandle GetOutputSrv() const { return mSrvHandle; }
};
