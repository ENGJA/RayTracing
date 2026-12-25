#pragma once
#include "RenderAPI/Descriptors/DescriptorHeap.h"
#include "RenderAPI/D3D12/Command/D3D12CommandList.h"
#include "RenderAPI/D3D12/Command/D3D12CommandQueue.h"

struct ImGuiContext;

/**
 * @brief Manages Dear ImGui context, DPI scaling, and DirectX 12 / Win32 backends.
 */
class ImGuiLayer
{
private:
	ImGuiContext* mContext = nullptr;
	DescriptorHeap mSrvHeap;
	float mInitialDpiScale = 1.0f;
	float mDpiScale = 1.0f;

public:
	void Initialize(HWND hwnd, ID3D12Device* device, D3D12CommandList& cmdList, D3D12CommandQueue& cmdQueue);
	void Shutdown();

	void BeginFrame();
	void Render(ID3D12GraphicsCommandList* cmdList, D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle);
	void CancelFrameIfActive();

	void OnDpiChanged(float newDpiScale);
	float GetDpiScale() const { return mDpiScale; }
};
