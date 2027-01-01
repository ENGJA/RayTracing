#pragma once
#include "RenderAPI/Descriptors/DescriptorHeap.h"
#include "RenderAPI/D3D12/Command/D3D12CommandList.h"
#include "RenderAPI/D3D12/Command/D3D12CommandQueue.h"

struct ImGuiContext;

/**
 * @brief Manages the Dear ImGui context, DPI scaling, and DirectX 12 / Win32 backends.
 */
class ImGuiLayer
{
private:
	ImGuiContext* mContext = nullptr; ///< Owned Dear ImGui context pointer.
	DescriptorHeap mSrvHeap;          ///< Dedicated shader-visible SRV heap storing the ImGui font atlas descriptor.
	float mInitialDpiScale = 1.0f;    ///< DPI scale captured at initialization (used as baseline for font scaling).
	float mDpiScale = 1.0f;           ///< Current window DPI scale factor (1.0f = 96 DPI).

public:
	/**
	 * @brief Creates the ImGui context, loads fonts scaled to window DPI, initializes Win32/DX12 backends, and uploads the font atlas.
	 * @param hwnd Native Win32 window handle.
	 * @param device D3D12 device used to create backend resources.
	 * @param cmdList Command list used to upload the font atlas texture.
	 * @param cmdQueue Command queue used to execute and flush the font upload.
	 */
	void Initialize(HWND hwnd, ID3D12Device* device, D3D12CommandList& cmdList, D3D12CommandQueue& cmdQueue);

	/**
	 * @brief Shuts down DX12 and Win32 ImGui backends and destroys the context.
	 */
	void Shutdown();

	/**
	 * @brief Begins a new ImGui frame (must be called before any ImGui widget calls).
	 */
	void BeginFrame();

	/**
	 * @brief Finalizes ImGui draw data and records draw commands into the given command list.
	 * @param cmdList Graphics command list currently open for recording.
	 * @param rtvHandle Render target view of the swap chain back buffer to draw UI onto.
	 */
	void Render(ID3D12GraphicsCommandList* cmdList, D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle);

	/**
	 * @brief Ends an active ImGui frame without rendering (used when a frame aborts early).
	 */
	void CancelFrameIfActive();

	/**
	 * @brief Updates style sizes and font scaling when the window moves to a monitor with a different DPI.
	 * @param newDpiScale New DPI scale factor (1.0f = 96 DPI).
	 */
	void OnDpiChanged(float newDpiScale);

	/**
	 * @brief Returns the current UI DPI scale factor.
	 * @return Current DPI scale (1.0f = 96 DPI).
	 */
	float GetDpiScale() const { return mDpiScale; }
};
