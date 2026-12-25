#include "pch.h"
#include "ImGuiLayer.h"
#include "config.h"

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx12.h"

void ImGuiLayer::Initialize(HWND hwnd, ID3D12Device* device, D3D12CommandList& cmdList, D3D12CommandQueue& cmdQueue)
{
	IMGUI_CHECKVERSION();
	mContext = ImGui::CreateContext();
	ImGui::SetCurrentContext(mContext);

	ImGuiIO& io = ImGui::GetIO();
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

	float dpiScale = ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd);
	if (dpiScale <= 0.0f)
	{
		dpiScale = 1.0f;
	}
	mInitialDpiScale = dpiScale;
	mDpiScale = dpiScale;

	ImFontConfig fontConfig;
	fontConfig.OversampleH = 3;
	fontConfig.OversampleV = 3;
	fontConfig.PixelSnapH = false;

	ImFont* font = io.Fonts->AddFontFromFileTTF("C:/Windows/Fonts/segoeui.ttf", 17.0f * dpiScale, &fontConfig);
	if (!font)
	{
		std::wcout << L"Warning: Could not load Segoe UI font, using default ImGui font" << std::endl;
		fontConfig.SizePixels = 13.0f * dpiScale;
		io.Fonts->AddFontDefault(&fontConfig);
	}
	io.Fonts->Build();

	ImGui::StyleColorsDark();
	ImGuiStyle& style = ImGui::GetStyle();
	style.AntiAliasedLines = true;
	style.AntiAliasedFill = true;
	style.AntiAliasedLinesUseTex = true;
	style.WindowRounding = 6.0f;
	style.FrameRounding = 4.0f;
	style.GrabRounding = 4.0f;
	style.ScaleAllSizes(dpiScale);

	mSrvHeap.Initialize(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);

	ImGui_ImplWin32_Init(hwnd);
	ImGui_ImplDX12_Init(
		device,
		Config::cFrameCount,
		Config::cBackBufferFormat,
		mSrvHeap.Get(),
		mSrvHeap.GetCpuHandle(0),
		mSrvHeap.GetGpuHandle(0));

	unsigned char* pixels = nullptr;
	int width = 0;
	int height = 0;
	io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

	cmdList.ResetCommandList(0);
	ID3D12DescriptorHeap* heaps[] = { mSrvHeap.Get() };
	cmdList.Get()->SetDescriptorHeaps(_countof(heaps), heaps);

	ImGui_ImplDX12_CreateDeviceObjects();

	cmdList.Get()->Close();
	ID3D12CommandList* lists[] = { cmdList.Get() };
	cmdQueue.ExecuteCommandLists(1, lists);
	cmdQueue.Flush();

	std::wcout << L"ImGui initialized: Font atlas " << width << L"x" << height << L" uploaded to GPU" << std::endl;
}

void ImGuiLayer::Shutdown()
{
	if (!mContext)
		return;

	ImGui::SetCurrentContext(mContext);
	ImGui_ImplDX12_Shutdown();
	ImGui_ImplWin32_Shutdown();
	ImGui::DestroyContext(mContext);
	mContext = nullptr;
}

void ImGuiLayer::BeginFrame()
{
	if (!mContext)
		return;

	ImGui::SetCurrentContext(mContext);
	ImGui_ImplDX12_NewFrame();
	ImGui_ImplWin32_NewFrame();
	ImGui::NewFrame();
}

void ImGuiLayer::Render(ID3D12GraphicsCommandList* cmdList, D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle)
{
	if (!mContext)
		return;

	ImGui::SetCurrentContext(mContext);
	if (!ImGui::GetIO().BackendRendererUserData)
		return;

	cmdList->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
	ImGui::Render();

	ID3D12DescriptorHeap* imguiHeaps[] = { mSrvHeap.Get() };
	cmdList->SetDescriptorHeaps(_countof(imguiHeaps), imguiHeaps);
	ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), cmdList);
}

void ImGuiLayer::CancelFrameIfActive()
{
	if (!mContext)
		return;

	ImGui::SetCurrentContext(mContext);
	if (ImGui::GetIO().BackendRendererUserData)
	{
		ImGui::EndFrame();
	}
}

void ImGuiLayer::OnDpiChanged(float newDpiScale)
{
	if (!mContext || newDpiScale <= 0.0f || newDpiScale == mDpiScale)
		return;

	ImGui::SetCurrentContext(mContext);
	ImGuiStyle& style = ImGui::GetStyle();
	style.ScaleAllSizes(newDpiScale / mDpiScale);
	style.FontScaleDpi = newDpiScale / mInitialDpiScale;
	mDpiScale = newDpiScale;
}
