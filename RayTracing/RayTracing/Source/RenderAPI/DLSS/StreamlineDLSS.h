#pragma once
#include "RenderAPI/D3D12/D3D12Resource.h"
#include "RenderAPI/Descriptors/DescriptorHeap.h"
#include "RenderAPI/DXGI/DXGISwapChain.h"

#include <streamline/sl.h>
#include <streamline/sl_dlss.h>
#include <streamline/sl_dlss_d.h>

/**
 * @brief Per-frame camera and G-Buffer inputs required to evaluate DLSS Ray Reconstruction.
 */
struct DLSSFrameInputs
{
	DirectX::XMMATRIX view;           ///< Unjittered world-to-view matrix for the current frame.
	DirectX::XMMATRIX proj;           ///< Unjittered view-to-clip projection matrix for the current frame.
	DirectX::XMMATRIX invView;        ///< Inverse of @ref view (view-to-world).
	DirectX::XMMATRIX invProj;        ///< Inverse of @ref proj (clip-to-view).
	DirectX::XMFLOAT3 cameraPos{};    ///< World-space camera position.
	DirectX::XMFLOAT3 cameraForward{};///< Normalized world-space camera forward vector.
	float nearZ = 0.1f;               ///< Camera near clip plane distance.
	float farZ = 1000.0f;             ///< Camera far clip plane distance.
	float fovY = 1.0f;                ///< Vertical field of view in radians.
	float aspectRatio = 1.0f;         ///< Viewport aspect ratio (width / height).
	UINT frameIndex = 0;              ///< Monotonically increasing frame counter passed to Streamline.
	UINT renderWidth = 0;             ///< Internal (pre-upscale) render width in pixels.
	UINT renderHeight = 0;            ///< Internal (pre-upscale) render height in pixels.
	UINT outputWidth = 0;             ///< Target display (post-upscale) width in pixels.
	UINT outputHeight = 0;            ///< Target display (post-upscale) height in pixels.

	ID3D12Resource* inputColor = nullptr;     ///< Noisy HDR radiance input (render resolution, NON_PIXEL_SHADER_RESOURCE).
	ID3D12Resource* depth = nullptr;          ///< Depth buffer (render resolution, NON_PIXEL_SHADER_RESOURCE).
	ID3D12Resource* motionVectors = nullptr;  ///< 2D motion vectors (render resolution, NON_PIXEL_SHADER_RESOURCE).
	ID3D12Resource* albedo = nullptr;         ///< Diffuse albedo guide buffer (render resolution, NON_PIXEL_SHADER_RESOURCE).
	ID3D12Resource* specularAlbedo = nullptr; ///< Specular albedo / F0 guide buffer (render resolution, NON_PIXEL_SHADER_RESOURCE).
	ID3D12Resource* normals = nullptr;        ///< World-space normal guide buffer (render resolution, NON_PIXEL_SHADER_RESOURCE).
	ID3D12Resource* roughness = nullptr;      ///< Material roughness guide buffer (render resolution, NON_PIXEL_SHADER_RESOURCE).
	ID3D12Resource* emissive = nullptr;       ///< Emissive radiance guide buffer (render resolution, NON_PIXEL_SHADER_RESOURCE).
};

/**
 * @brief Encapsulates NVIDIA Streamline initialization, DLSS Ray Reconstruction (DLSS-RR) lifecycle, and Halton camera jitter.
 */
class StreamlineDLSS
{
private:
	D3D12Resource mOutputTexture; ///< Display-resolution HDR output texture written by DLSS-RR (RGBA16F).
	DescriptorHandle mUavHandle;  ///< UAV handle for @ref mOutputTexture.
	DescriptorHandle mSrvHandle;  ///< SRV handle for @ref mOutputTexture (sampled by tonemapping).

	DirectX::XMMATRIX mPrevViewMatrix = DirectX::XMMatrixIdentity(); ///< Previous frame view matrix for temporal reprojection.
	DirectX::XMMATRIX mPrevProjMatrix = DirectX::XMMatrixIdentity(); ///< Previous frame projection matrix for temporal reprojection.

	sl::DLSSMode mMode = sl::DLSSMode::eMaxQuality; ///< Active DLSS quality preset (or eOff).
	sl::DLSSDOptions mOptions{};                    ///< Cached Streamline DLSS-RR viewport options.
	sl::ViewportHandle mViewport{ 0 };              ///< Streamline viewport identifier.

	DirectX::XMFLOAT2 mJitterNormalized{ 0.0f, 0.0f }; ///< Sub-pixel Halton jitter normalized to render dimensions.
	DirectX::XMFLOAT2 mJitterPixels{ 0.0f, 0.0f };     ///< Sub-pixel Halton jitter in pixel units [-0.5, 0.5].

	bool mStreamlineInitialized = false; ///< True if slInit() succeeded and Streamline is active.
	bool mSupported = false;             ///< True if the active GPU adapter supports DLSS-RR.
	bool mEnabled = false;               ///< True if DLSS-RR is configured and ready to evaluate.
	bool mResetHistory = true;           ///< When true, discards temporal history on the next Evaluate() call.

public:
	/**
	 * @brief Initializes the NVIDIA Streamline SDK and loads the DLSS-RR feature.
	 * @note Must be called before any DXGI or D3D12 API calls.
	 */
	void InitializeStreamline();

	/**
	 * @brief Queries Streamline to verify whether DLSS-RR is supported on the given adapter.
	 * @param adapterLuid LUID of the selected DXGI adapter.
	 * @return true if DLSS-RR is supported on this adapter; false otherwise.
	 */
	bool CheckDLSSRRSupport(LUID adapterLuid);

	/**
	 * @brief Registers the D3D12 device with Streamline and upgrades the swap chain to a Streamline proxy.
	 * @param device Native D3D12 device.
	 * @param swapChain Swap chain wrapper whose underlying interface will be upgraded.
	 */
	void BindDeviceAndSwapChain(ID3D12Device* device, DXGISwapChain& swapChain);

	/**
	 * @brief Allocates persistent UAV and SRV descriptor slots for the DLSS output texture.
	 * @param srvHeap Global shader-visible CBV/SRV/UAV descriptor heap.
	 */
	void AllocateDescriptors(DescriptorHeap& srvHeap);

	/**
	 * @brief Queries optimal render resolution, allocates the display-resolution DLSS output texture, and applies DLSS-RR options.
	 * @param device D3D12 device used to create the output texture and views.
	 * @param outputWidth Target display width in pixels.
	 * @param outputHeight Target display height in pixels.
	 * @param outRenderWidth Receives the optimal internal render width (equals @p outputWidth if DLSS is off/unavailable).
	 * @param outRenderHeight Receives the optimal internal render height (equals @p outputHeight if DLSS is off/unavailable).
	 */
	void ConfigureViewport(
		ID3D12Device* device,
		UINT outputWidth,
		UINT outputHeight,
		UINT& outRenderWidth,
		UINT& outRenderHeight);

	/**
	 * @brief Switches the DLSS quality mode and updates internal render resolution accordingly.
	 * @param mode New DLSS quality preset (or sl::DLSSMode::eOff).
	 * @param device D3D12 device used if DLSS output resources need reallocation.
	 * @param outputWidth Target display width in pixels.
	 * @param outputHeight Target display height in pixels.
	 * @param outRenderWidth Receives the updated internal render width.
	 * @param outRenderHeight Receives the updated internal render height.
	 * @return true if the mode changed and caller should resize render targets; false if unchanged.
	 */
	bool SetMode(
		sl::DLSSMode mode,
		ID3D12Device* device,
		UINT outputWidth,
		UINT outputHeight,
		UINT& outRenderWidth,
		UINT& outRenderHeight);

	/**
	 * @brief Tags per-frame resources, submits camera constants, and dispatches DLSS-RR evaluation on the command list.
	 * @param cmdList Graphics command list currently open for recording.
	 * @param inputs Camera matrices, dimensions, and input G-Buffer/radiance resources for the current frame.
	 */
	void Evaluate(ID3D12GraphicsCommandList* cmdList, const DLSSFrameInputs& inputs);

	/**
	 * @brief Advances the Halton sub-pixel camera jitter offset for the given frame.
	 * @param frameIndex Current frame counter.
	 * @param renderWidth Internal render width in pixels.
	 * @param renderHeight Internal render height in pixels.
	 */
	void UpdateJitter(UINT frameIndex, UINT renderWidth, UINT renderHeight);

	/**
	 * @brief Stores the current frame's unjittered camera matrices for next frame's temporal reprojection.
	 * @param view Current frame view matrix.
	 * @param proj Current frame projection matrix.
	 */
	void RecordCameraHistory(const DirectX::XMMATRIX& view, const DirectX::XMMATRIX& proj);

	/**
	 * @brief Marks temporal history as invalid so the next Evaluate() call resets accumulation.
	 */
	void ResetHistory() { mResetHistory = true; }

	/**
	 * @brief Frees DLSS-RR resources, releases the upgraded swap chain proxy, and shuts down Streamline.
	 * @param swapChain Swap chain wrapper to release before calling slShutdown().
	 */
	void Shutdown(DXGISwapChain& swapChain);

	/** @brief Returns whether the active adapter supports DLSS-RR. */
	bool IsSupported() const { return mSupported; }

	/** @brief Returns whether DLSS-RR is currently enabled and ready for evaluation. */
	bool IsEnabled() const { return mEnabled; }

	/** @brief Returns the active DLSS quality mode. */
	sl::DLSSMode GetMode() const { return mMode; }

	/** @brief Returns the current sub-pixel jitter normalized to internal render resolution. */
	DirectX::XMFLOAT2 GetJitterNormalized() const { return mJitterNormalized; }

	/** @brief Returns the DLSS-RR HDR output texture resource (or nullptr if disabled). */
	ID3D12Resource* GetOutputResource() const { return mOutputTexture.Get(); }

	/** @brief Returns the SRV descriptor handle for the DLSS-RR HDR output texture. */
	DescriptorHandle GetOutputSrv() const { return mSrvHandle; }
};
