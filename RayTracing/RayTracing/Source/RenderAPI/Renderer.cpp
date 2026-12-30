#include "pch.h"
#include "Renderer.h"

#include "D3D12/D3D12Debug.h"
#include "DXGI/DXGIDebug.h"
#include "DXGI/DXGIFactory.h"
#include "Input/InputManager.h"
#include "config.h"
#include "helpers.h"

using std::wcout, std::endl;

namespace
{
	constexpr size_t AlignConstantBufferSize(size_t size)
	{
		constexpr size_t alignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
		return (size + (alignment - 1)) & ~(alignment - 1);
	}
}

void Renderer::Initialize(HWND hwnd, UINT width, UINT height)
{
#ifdef _DEBUG
	D3D12Debug::GetInstance().Enable();
	DXGIDebug::GetInstance().Enable();
#endif

	// Streamline must be initialized before any DXGI/D3D12 API calls
	 mDLSS.InitializeStreamline();

	DXGIFactory factory;
	DXGIAdapter adapter = factory.GetAdapter();

	DXGI_ADAPTER_DESC desc{};
	HRESULT hr = adapter->GetDesc(&desc);
	CHECK_HR(hr, "Failed to get adapter description.");
	wcout << L"Selected device: " << desc.Description << endl;

	mAdapter = adapter;

	mDevice.Initialize(adapter.Get());
	mCapabilities = mDevice.GetCapabilities();
	mCapabilities.supportsDLSSRR = mDLSS.CheckDLSSRRSupport(desc.AdapterLuid);

	std::cout << "GPU Capabilities: DXR=" << (mCapabilities.supportsDXR ? "Supported" : "Unsupported")
		<< " (Tier " << static_cast<int>(mCapabilities.raytracingTier) << ")"
		<< ", DLSS-RR=" << (mCapabilities.supportsDLSSRR ? "Supported" : "Unsupported")
		<< std::endl;

	mCommandQueue.Initialize(mDevice.Get());
	mCommandList.Initialize(mDevice.Get());
	mSwapChain.Initialize(factory.Get(), hwnd, mCommandQueue.Get(), mDevice.Get(), width, height);

	mDLSS.BindDeviceAndSwapChain(mDevice.Get(), mSwapChain);

	mWidth = width;
	mHeight = height;
	mRenderWidth = width;
	mRenderHeight = height;

	mSrvHeap.Initialize(mDevice.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, Config::cNumberOfSrvDescriptors, true);
	mRtvHeap.Initialize(mDevice.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, RenderTargets::kRequiredRtvCount, false);

	mTargets.AllocateDescriptors(mSrvHeap, mRtvHeap);
	mDLSS.AllocateDescriptors(mSrvHeap);

	mUploadHeap.Initialize(mDevice.Get(), 512ull * 1024ull * 1024ull);
	mShaderCompiler.Initialize();

	InitializeRootSignatures();
	InitializePipelineState();
	InitializeTonemapPipeline();

	mDLSS.ConfigureViewport(mDevice.Get(), mWidth, mHeight, mRenderWidth, mRenderHeight);
	mDLSS.UpdateJitter(mFrameCount, mRenderWidth, mRenderHeight);
	mTargets.Resize(mDevice.Get(), mRenderWidth, mRenderHeight, mWidth, mHeight);

	mScene.Initialize(mDevice.Get(), mSrvHeap, mCommandList, mCommandQueue, mUploadHeap, mShaderCompiler, mCapabilities.supportsDXR);
	mScene.CaptureSrvHeapWatermark();

	if (mCapabilities.supportsDXR)
	{
		InitializeRayTracingPipelines();
	}

	mViewport = { 0.0f, 0.0f, static_cast<FLOAT>(mWidth), static_cast<FLOAT>(mHeight), 0.0f, 1.0f };
	mScissorRect = { 0, 0, static_cast<LONG>(mWidth), static_cast<LONG>(mHeight) };

	mConstantBufferData.vpMatrix = DirectX::XMMatrixIdentity();
	constexpr UINT alignedCbSize = static_cast<UINT>(AlignConstantBufferSize(sizeof(ConstantBufferData)));
	mConstantBuffer.Initialize(
		mDevice.Get(),
		alignedCbSize * Config::cFrameCount,
		D3D12_HEAP_TYPE_UPLOAD,
		D3D12_RESOURCE_STATE_GENERIC_READ);
	mConstantBuffer.Get()->SetName(L"Constant Buffer");

	mImGui.Initialize(hwnd, mDevice.Get(), mCommandList, mCommandQueue);

	InputManager::Instance.RegisterKeyPressedCallback('G',
		[this]()
		{
			InitializePipelineState();
			if (mCapabilities.supportsDXR)
			{
				InitializeRayTracingPipelines();
			}
		});
	InputManager::Instance.RegisterKeyPressedCallback('H', [this]() { SetRenderMode(RenderMode::Hybrid); });
	InputManager::Instance.RegisterKeyPressedCallback('P', [this]() { SetRenderMode(RenderMode::ForwardPhong); });
	InputManager::Instance.RegisterKeyPressedCallback('R', [this]() { SetRenderMode(RenderMode::RayTraced); });
}

Renderer::~Renderer()
{
	wcout << L"Renderer destructor: cleaning up GPU resources..." << endl;

	mCommandQueue.Flush();
	mImGui.Shutdown();
	mScene.Unload();
	mDLSS.Shutdown(mSwapChain);

	wcout << L"Renderer cleanup complete" << endl;
}

void Renderer::SetRenderMode(RenderMode mode)
{
	if (!mCapabilities.supportsDXR)
	{
		mode = RenderMode::ForwardPhong;
	}

	if (mCurrentRenderMode != mode)
	{
		mCurrentRenderMode = mode;
		mDLSS.ResetHistory();
	}
}

void Renderer::SetDLSSMode(sl::DLSSMode mode)
{
	if (!mCapabilities.supportsDLSSRR)
		return;

	mCommandQueue.Flush();
	if (!mDLSS.SetMode(mode, mDevice.Get(), mWidth, mHeight, mRenderWidth, mRenderHeight))
	{
		return;
	}

	mDLSS.UpdateJitter(mFrameCount, mRenderWidth, mRenderHeight);
	mTargets.Resize(mDevice.Get(), mRenderWidth, mRenderHeight, mWidth, mHeight);
	std::cout << "Render resolution updated to: " << mRenderWidth << "x" << mRenderHeight << std::endl;
}

void Renderer::OnResize(UINT width, UINT height)
{
	if (width == 0 || height == 0 || (width == mWidth && height == mHeight))
	{
		return;
	}

	wcout << L"Resizing renderer to " << width << L"x" << height << endl;
	mCommandQueue.Flush();

	mWidth = width;
	mHeight = height;
	mSwapChain.Resize(width, height);

	if (mDLSS.IsEnabled())
	{
		mDLSS.ConfigureViewport(mDevice.Get(), mWidth, mHeight, mRenderWidth, mRenderHeight);
	}
	else
	{
		mRenderWidth = mWidth;
		mRenderHeight = mHeight;
	}
	mDLSS.ResetHistory();
	mDLSS.UpdateJitter(mFrameCount, mRenderWidth, mRenderHeight);

	mTargets.Resize(mDevice.Get(), mRenderWidth, mRenderHeight, mWidth, mHeight);

	mViewport.Width = static_cast<FLOAT>(width);
	mViewport.Height = static_cast<FLOAT>(height);
	mScissorRect.right = static_cast<LONG>(width);
	mScissorRect.bottom = static_cast<LONG>(height);

	std::cout << "Resize complete." << std::endl;
}

bool Renderer::LoadSceneFromModel(std::unique_ptr<Model> model)
{
	if (!model)
	{
		return false;
	}

	std::vector<std::unique_ptr<Model>> models;
	models.push_back(std::move(model));
	return LoadMultipleScenes(std::move(models));
}

bool Renderer::LoadMultipleScenes(std::vector<std::unique_ptr<Model>> models)
{
	const bool ok = mScene.LoadMultipleScenes(std::move(models));
	if (ok)
	{
		RebuildPipelineSBTs();
	}
	mDLSS.ResetHistory();
	return ok;
}

bool Renderer::AddExtensionScenes(std::vector<std::unique_ptr<Model>> models)
{
	const bool ok = mScene.AddExtensionScenes(std::move(models));
	if (ok)
	{
		RebuildPipelineSBTs();
	}
	mDLSS.ResetHistory();
	return ok;
}

void Renderer::UnloadScene()
{
	mScene.Unload();
	mScene.SyncLightConstants(mConstantBufferData);
	mDLSS.ResetHistory();
}

void Renderer::InitializeRootSignatures()
{
	mMeshRootSignature.InitializeMeshRS(mDevice.Get());
	mTonemapRootSignature.InitializeTonemapRS(mDevice.Get());
}

void Renderer::InitializeTonemapPipeline()
{
	HLSLShader tonemapShader = mShaderCompiler.CompileFromFile(L"Source/Shaders/TonemapCS.hlsl", L"cs_6_0");
	mPipelineStateTonemap.InitializeCompute(
		mDevice.Get(),
		mTonemapRootSignature.Get(),
		std::move(tonemapShader));
}

void Renderer::InitializePipelineState()
{
	HLSLShader deferredVS = mShaderCompiler.CompileFromFile(L"Source/Shaders/DeferredVS.hlsl", L"vs_6_0");
	HLSLShader deferredPS = mShaderCompiler.CompileFromFile(L"Source/Shaders/DeferredPS.hlsl", L"ps_6_0");
	HLSLShader phongVS = mShaderCompiler.CompileFromFile(L"Source/Shaders/PhongVS.hlsl", L"vs_6_0");
	HLSLShader phongPS = mShaderCompiler.CompileFromFile(L"Source/Shaders/PhongPS.hlsl", L"ps_6_0");

	const std::vector<ShaderMacro> maskedDefines = { { L"ALPHA_TEST", L"1" } };
	HLSLShader maskedDeferredPS = mShaderCompiler.CompileFromFile(L"Source/Shaders/DeferredPS.hlsl", L"ps_6_0", maskedDefines);
	HLSLShader maskedPhongPS = mShaderCompiler.CompileFromFile(L"Source/Shaders/PhongPS.hlsl", L"ps_6_0", maskedDefines);

	constexpr D3D12_INPUT_ELEMENT_DESC inputElementDescs[] =
	{
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT,    0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TANGENT",  0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT,       0, D3D12_APPEND_ALIGNED_ELEMENT, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
	};
	const D3D12_INPUT_LAYOUT_DESC inputLayoutDesc
	{
		.pInputElementDescs = inputElementDescs,
		.NumElements = _countof(inputElementDescs),
	};

	mCommandQueue.Flush();

	// Hybrid G-Buffer PSOs
	mPipelineStateOpaqueSingle.InitializeOpaque(mDevice.Get(), mMeshRootSignature.Get(), deferredVS, deferredPS, inputLayoutDesc);
	mPipelineStateMaskedSingle.InitializeOpaque(mDevice.Get(), mMeshRootSignature.Get(), deferredVS, maskedDeferredPS, inputLayoutDesc);
	mPipelineStateOpaqueDouble.InitializeOpaque(mDevice.Get(), mMeshRootSignature.Get(), deferredVS, std::move(deferredPS), inputLayoutDesc, true);
	mPipelineStateMaskedDouble.InitializeOpaque(mDevice.Get(), mMeshRootSignature.Get(), std::move(deferredVS), std::move(maskedDeferredPS), inputLayoutDesc, true);

	// Forward Phong PSOs
	mPipelineStatePhongOpaqueSingle.InitializeForwardOpaque(mDevice.Get(), mMeshRootSignature.Get(), phongVS, phongPS, inputLayoutDesc);
	mPipelineStatePhongMaskedSingle.InitializeForwardOpaque(mDevice.Get(), mMeshRootSignature.Get(), phongVS, maskedPhongPS, inputLayoutDesc);
	mPipelineStatePhongTransparentSingle.InitializeForwardTransparent(mDevice.Get(), mMeshRootSignature.Get(), phongVS, phongPS, inputLayoutDesc);
	mPipelineStatePhongOpaqueDouble.InitializeForwardOpaque(mDevice.Get(), mMeshRootSignature.Get(), phongVS, phongPS, inputLayoutDesc, true);
	mPipelineStatePhongMaskedDouble.InitializeForwardOpaque(mDevice.Get(), mMeshRootSignature.Get(), phongVS, std::move(maskedPhongPS), inputLayoutDesc, true);
	mPipelineStatePhongTransparentDouble.InitializeForwardTransparent(mDevice.Get(), mMeshRootSignature.Get(), std::move(phongVS), std::move(phongPS), inputLayoutDesc, true);
}

void Renderer::InitializeRayTracingPipelines()
{
	CD3DX12_ROOT_PARAMETER1 localParams[4]{};
	localParams[0].InitAsShaderResourceView(0, 1); // Index buffer (t0, space1)
	localParams[1].InitAsShaderResourceView(1, 1); // Vertex buffer (t1, space1)

	CD3DX12_DESCRIPTOR_RANGE1 texRange{};
	texRange.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 2, 1); // Material textures (t2..t6, space1)
	localParams[2].InitAsDescriptorTable(1, &texRange);

	localParams[3].InitAsConstants(sizeof(MeshMaterialData) / 4, 0, 1); // Material CB (b0, space1)

	CD3DX12_STATIC_SAMPLER_DESC sampler(0, D3D12_FILTER_ANISOTROPIC);

	CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC localDesc{};
	localDesc.Init_1_1(_countof(localParams), localParams, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE);

	D3D12RootSignature localRootSig;
	localRootSig.Initialize(mDevice.Get(), localDesc);

	// Hybrid RT pipeline
	{
		mRtGlobalRootSignature.InitializeHybridRTGlobalRS(mDevice.Get());
		HLSLShader libraryShader = mShaderCompiler.CompileFromFile(L"Source/Shaders/DeferredRT.hlsl", L"lib_6_5", {}, L"");

		RTPipelineSettings reflSettings;
		reflSettings.maxPayloadSize = sizeof(float) * 8;
		mReflectionsPipeline.Initialize(mDevice.Get(), &mRtGlobalRootSignature, &localRootSig, libraryShader.GetShaderBlob(), reflSettings);
	}

	// Full RT pipeline
	{
		mFullRTGlobalRootSignature.InitializeFullRTGlobalRS(mDevice.Get());
		HLSLShader fullRtLibraryShader = mShaderCompiler.CompileFromFile(L"Source/Shaders/FullRT.hlsl", L"lib_6_5", {}, L"");

		RTPipelineSettings fullRtSettings;
		fullRtSettings.maxPayloadSize = sizeof(float) * 25;
		fullRtSettings.maxRecursion = Config::cMaxReflectionDepth + Config::cMaxTransmitionDepth;
		mFullRTPipeline.Initialize(mDevice.Get(), &mFullRTGlobalRootSignature, &localRootSig, fullRtLibraryShader.GetShaderBlob(), fullRtSettings);
	}

	RebuildPipelineSBTs();
}

void Renderer::RebuildPipelineSBTs()
{
	if (!mCapabilities.supportsDXR || !mScene.IsLoaded())
		return;

	const auto meshBuckets = mScene.GetMeshBuckets();
	mReflectionsPipeline.BuildSBT(mDevice.Get(), meshBuckets);
	mFullRTPipeline.BuildSBT(mDevice.Get(), meshBuckets);
}

bool Renderer::UploadFrameConstants(UINT backBufferIndex, size_t& outCbOffset)
{
	mScene.SyncLightConstants(mConstantBufferData);

	mCommandQueue.WaitForFenceInFrame(backBufferIndex);
	constexpr size_t alignedSize = AlignConstantBufferSize(sizeof(ConstantBufferData));
	outCbOffset = alignedSize * backBufferIndex;

	void* pData = nullptr;
	const D3D12_RANGE readRange = { 0, 0 };
	HRESULT mapHr = mConstantBuffer.Get()->Map(0, &readRange, &pData);
	if (FAILED(mapHr) || !pData)
	{
		std::cerr << "Failed to map constant buffer. HR: 0x" << std::hex << mapHr
			<< " DeviceRemovedReason: 0x" << mDevice.Get()->GetDeviceRemovedReason() << std::dec << std::endl;
		return false;
	}

	memcpy(static_cast<uint8_t*>(pData) + outCbOffset, &mConstantBufferData, sizeof(ConstantBufferData));
	mConstantBuffer.Get()->Unmap(0, nullptr);
	return true;
}

void Renderer::DrawMesh(const MeshGpuData& mesh)
{
	auto* cmd = mCommandList.Get();
	cmd->IASetVertexBuffers(0, 1, &mesh.vbv);
	cmd->IASetIndexBuffer(&mesh.ibv);
	cmd->SetGraphicsRootDescriptorTable(1, mesh.materialTable.gpuHandle);
	cmd->SetGraphicsRoot32BitConstants(2, sizeof(MeshMaterialData) / 4, &mesh.materialData, 0);
	cmd->DrawIndexedInstanced(mesh.ibv.SizeInBytes / sizeof(UINT), 1, 0, 0, 0);
}

void Renderer::RenderPhong(const Camera& camera)
{
	const auto cameraPos = camera.GetPosition();
	mConstantBufferData.vpMatrix = camera.GetViewProjection();
	mConstantBufferData.viewPos = cameraPos;
	mConstantBufferData.frameCount = static_cast<int>(mFrameCount);

	mScene.SortTransparentMeshes(cameraPos);

	const UINT backBufferIndex = mSwapChain.GetCurrentBackBufferIndex();
	size_t cbOffset = 0;
	if (!UploadFrameConstants(backBufferIndex, cbOffset))
	{
		return;
	}

	mCommandList.ResetCommandList(backBufferIndex);
	auto* cmd = mCommandList.Get();

	ID3D12DescriptorHeap* heaps[] = { mSrvHeap.Get() };
	cmd->SetDescriptorHeaps(_countof(heaps), heaps);

	D3D12_RESOURCE_BARRIER beginBarriers[] = {
		CD3DX12_RESOURCE_BARRIER::Transition(mTargets.phongOutput.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
		CD3DX12_RESOURCE_BARRIER::Transition(mTargets.nativeDepth.GetResource(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE)
	};
	cmd->ResourceBarrier(_countof(beginBarriers), beginBarriers);

	auto rtvHandle = mTargets.rtvPhongOutput.cpuHandle;
	auto dsvHandle = mTargets.nativeDepth.GetDSVHandle();
	const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	cmd->ClearRenderTargetView(rtvHandle, clearColor, 0, nullptr);
	cmd->ClearDepthStencilView(dsvHandle, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
	cmd->OMSetRenderTargets(1, &rtvHandle, FALSE, &dsvHandle);

	cmd->RSSetViewports(1, &mViewport);
	cmd->RSSetScissorRects(1, &mScissorRect);

	cmd->SetGraphicsRootSignature(mMeshRootSignature.Get());
	cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	cmd->SetGraphicsRootConstantBufferView(0, mConstantBuffer.Get()->GetGPUVirtualAddress() + cbOffset);
	cmd->SetGraphicsRootShaderResourceView(3, mScene.GetLightBufferAddress());

	cmd->SetPipelineState(mPipelineStatePhongOpaqueSingle.Get());
	for (const auto& mesh : mScene.GetOpaqueSingleSided()) DrawMesh(mesh);

	cmd->SetPipelineState(mPipelineStatePhongOpaqueDouble.Get());
	for (const auto& mesh : mScene.GetOpaqueDoubleSided()) DrawMesh(mesh);

	cmd->SetPipelineState(mPipelineStatePhongMaskedSingle.Get());
	for (const auto& mesh : mScene.GetMaskedSingleSided()) DrawMesh(mesh);

	cmd->SetPipelineState(mPipelineStatePhongMaskedDouble.Get());
	for (const auto& mesh : mScene.GetMaskedDoubleSided()) DrawMesh(mesh);

	cmd->SetPipelineState(mPipelineStatePhongTransparentSingle.Get());
	for (const auto& mesh : mScene.GetTransparentSingleSided()) DrawMesh(mesh);

	cmd->SetPipelineState(mPipelineStatePhongTransparentDouble.Get());
	for (const auto& mesh : mScene.GetTransparentDoubleSided()) DrawMesh(mesh);

	D3D12_RESOURCE_BARRIER endBarriers[] = {
		CD3DX12_RESOURCE_BARRIER::Transition(mTargets.phongOutput.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
		CD3DX12_RESOURCE_BARRIER::Transition(mTargets.nativeDepth.GetResource(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COMMON),
	};
	cmd->ResourceBarrier(_countof(endBarriers), endBarriers);
}

void Renderer::RenderHybrid(size_t cbOffset)
{
	mCommandList.ResetCommandList(mSwapChain.GetCurrentBackBufferIndex());
	auto* cmd = mCommandList.Get();

	ID3D12DescriptorHeap* heaps[] = { mSrvHeap.Get() };
	cmd->SetDescriptorHeaps(_countof(heaps), heaps);

	// Stage 1: G-Buffer Rasterization Pass
	{
		D3D12_RESOURCE_BARRIER barriers[] = {
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferAlbedo.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferNormal.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferMaterial.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.renderDepth.GetResource(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE),
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferEmission.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferVelocity.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
		};
		cmd->ResourceBarrier(_countof(barriers), barriers);

		const float clearBlack[4]  = { 0.0f, 0.0f, 0.0f, 1.0f };
		const float clearNormal[4] = { 0.5f, 0.5f, 1.0f, 1.0f };

		cmd->ClearRenderTargetView(mTargets.rtvGBufferAlbedo.cpuHandle, clearBlack, 0, nullptr);
		cmd->ClearRenderTargetView(mTargets.rtvGBufferNormal.cpuHandle, clearNormal, 0, nullptr);
		cmd->ClearRenderTargetView(mTargets.rtvGBufferMaterial.cpuHandle, clearBlack, 0, nullptr);
		cmd->ClearRenderTargetView(mTargets.rtvGBufferEmissive.cpuHandle, clearBlack, 0, nullptr);
		cmd->ClearRenderTargetView(mTargets.rtvGBufferVelocity.cpuHandle, clearBlack, 0, nullptr);
		cmd->ClearDepthStencilView(mTargets.renderDepth.GetDSVHandle(), D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);

		// DeferredPS outputs 4 targets (Albedo, Normal, Material, Emissive)
		D3D12_CPU_DESCRIPTOR_HANDLE gbufferRtvs[] = {
			mTargets.rtvGBufferAlbedo.cpuHandle,
			mTargets.rtvGBufferNormal.cpuHandle,
			mTargets.rtvGBufferMaterial.cpuHandle,
			mTargets.rtvGBufferEmissive.cpuHandle,
		};
		const D3D12_VIEWPORT renderViewport = { 0.0f, 0.0f, static_cast<float>(mRenderWidth), static_cast<float>(mRenderHeight), 0.0f, 1.0f };
		const D3D12_RECT renderScissorRect = { 0, 0, static_cast<LONG>(mRenderWidth), static_cast<LONG>(mRenderHeight) };
		auto dsvHandle = mTargets.renderDepth.GetDSVHandle();

		cmd->OMSetRenderTargets(_countof(gbufferRtvs), gbufferRtvs, FALSE, &dsvHandle);
		cmd->RSSetViewports(1, &renderViewport);
		cmd->RSSetScissorRects(1, &renderScissorRect);

		cmd->SetGraphicsRootSignature(mMeshRootSignature.Get());
		cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		cmd->SetGraphicsRootConstantBufferView(0, mConstantBuffer.Get()->GetGPUVirtualAddress() + cbOffset);

		cmd->SetPipelineState(mPipelineStateOpaqueSingle.Get());
		for (const auto& mesh : mScene.GetOpaqueSingleSided()) DrawMesh(mesh);

		cmd->SetPipelineState(mPipelineStateOpaqueDouble.Get());
		for (const auto& mesh : mScene.GetOpaqueDoubleSided()) DrawMesh(mesh);

		cmd->SetPipelineState(mPipelineStateMaskedSingle.Get());
		for (const auto& mesh : mScene.GetMaskedSingleSided()) DrawMesh(mesh);

		cmd->SetPipelineState(mPipelineStateMaskedDouble.Get());
		for (const auto& mesh : mScene.GetMaskedDoubleSided()) DrawMesh(mesh);
	}

	// Stage 2: DXR Lighting & Reflections Pass
	{
		D3D12_RESOURCE_BARRIER barriers[] = {
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferAlbedo.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferNormal.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferMaterial.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.renderDepth.GetResource(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferVelocity.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferEmission.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.compositeOutput.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.outAlbedo.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			CD3DX12_RESOURCE_BARRIER::Transition(mTargets.outAlbedoSpecular.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		};
		cmd->ResourceBarrier(_countof(barriers), barriers);

		cmd->SetComputeRootSignature(mRtGlobalRootSignature.Get());
		cmd->SetComputeRootConstantBufferView(0, mConstantBuffer.Get()->GetGPUVirtualAddress() + cbOffset);
		cmd->SetComputeRootDescriptorTable(1, mTargets.srvGBufferAlbedo.gpuHandle);
		cmd->SetComputeRootShaderResourceView(2, mScene.GetTLASAddress());
		cmd->SetComputeRootShaderResourceView(3, mScene.GetLightBufferAddress());
		cmd->SetComputeRootDescriptorTable(4, mTargets.uavCompositeOutput.gpuHandle);

		mReflectionsPipeline.Dispatch(cmd, mRenderWidth, mRenderHeight);
	}
}

void Renderer::RenderFullRayTraced(size_t cbOffset)
{
	mCommandList.ResetCommandList(mSwapChain.GetCurrentBackBufferIndex());
	auto* cmd = mCommandList.Get();

	ID3D12DescriptorHeap* heaps[] = { mSrvHeap.Get() };
	cmd->SetDescriptorHeaps(_countof(heaps), heaps);

	{
		D3D12_RESOURCE_BARRIER clearBarrier = CD3DX12_RESOURCE_BARRIER::Transition(
			mTargets.gbufferVelocity.Get(),
			D3D12_RESOURCE_STATE_COMMON,
			D3D12_RESOURCE_STATE_RENDER_TARGET);
		cmd->ResourceBarrier(1, &clearBarrier);

		const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		cmd->ClearRenderTargetView(mTargets.rtvGBufferVelocity.cpuHandle, clearColor, 0, nullptr);

		D3D12_RESOURCE_BARRIER readyBarrier = CD3DX12_RESOURCE_BARRIER::Transition(
			mTargets.gbufferVelocity.Get(),
			D3D12_RESOURCE_STATE_RENDER_TARGET,
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		cmd->ResourceBarrier(1, &readyBarrier);
	}

	D3D12_RESOURCE_BARRIER barriers[] = {
		CD3DX12_RESOURCE_BARRIER::Transition(mTargets.outAlbedo.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		CD3DX12_RESOURCE_BARRIER::Transition(mTargets.outAlbedoSpecular.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		CD3DX12_RESOURCE_BARRIER::Transition(mTargets.compositeOutput.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferNormal.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferEmission.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferMaterial.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		CD3DX12_RESOURCE_BARRIER::Transition(mTargets.rtDepth.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
	};
	cmd->ResourceBarrier(_countof(barriers), barriers);

	cmd->SetComputeRootSignature(mFullRTGlobalRootSignature.Get());
	cmd->SetComputeRootConstantBufferView(0, mConstantBuffer.Get()->GetGPUVirtualAddress() + cbOffset);
	cmd->SetComputeRootDescriptorTable(1, mTargets.uavCompositeOutput.gpuHandle);
	cmd->SetComputeRootShaderResourceView(2, mScene.GetTLASAddress());
	cmd->SetComputeRootShaderResourceView(3, mScene.GetLightBufferAddress());

	mFullRTPipeline.Dispatch(cmd, mRenderWidth, mRenderHeight);
}

void Renderer::ToneMap(D3D12_GPU_DESCRIPTOR_HANDLE srcSrvHandle, ID3D12Resource* srcResource)
{
	auto* cmd = mCommandList.Get();

	D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(
		mTargets.tonemapOutput.Get(),
		D3D12_RESOURCE_STATE_COMMON,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	cmd->ResourceBarrier(1, &barrier);

	ID3D12DescriptorHeap* heaps[] = { mSrvHeap.Get() };
	cmd->SetDescriptorHeaps(_countof(heaps), heaps);
	cmd->SetComputeRootSignature(mTonemapRootSignature.Get());
	cmd->SetPipelineState(mPipelineStateTonemap.Get());
	cmd->SetComputeRootDescriptorTable(0, srcSrvHandle);
	cmd->SetComputeRootDescriptorTable(1, mTargets.uavTonemapOutput.gpuHandle);
	cmd->Dispatch((mWidth + 7) / 8, (mHeight + 7) / 8, 1);

	D3D12_RESOURCE_BARRIER srcBarrier = CD3DX12_RESOURCE_BARRIER::Transition(
		srcResource,
		D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		D3D12_RESOURCE_STATE_COMMON);
	cmd->ResourceBarrier(1, &srcBarrier);
}

void Renderer::CopyTonemapToSwapChain()
{
	auto* cmd = mCommandList.Get();

	D3D12_RESOURCE_BARRIER barriers[] = {
		CD3DX12_RESOURCE_BARRIER::Transition(mTargets.tonemapOutput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
		CD3DX12_RESOURCE_BARRIER::Transition(mSwapChain.GetCurrentBackBuffer(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST),
	};
	cmd->ResourceBarrier(_countof(barriers), barriers);

	cmd->CopyResource(mSwapChain.GetCurrentBackBuffer(), mTargets.tonemapOutput.Get());

	D3D12_RESOURCE_BARRIER cleanupBarriers[] = {
		CD3DX12_RESOURCE_BARRIER::Transition(mSwapChain.GetCurrentBackBuffer(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET),
		CD3DX12_RESOURCE_BARRIER::Transition(mTargets.tonemapOutput.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
	};
	cmd->ResourceBarrier(_countof(cleanupBarriers), cleanupBarriers);
}

void Renderer::Update(const Camera& camera)
{
	if (mScene.IsLoaded())
	{
		DescriptorHandle tonemapInputSrv{};
		ID3D12Resource* tonemapInputResource = nullptr;

		if (mCurrentRenderMode == RenderMode::ForwardPhong)
		{
			RenderPhong(camera);
			tonemapInputSrv = mTargets.srvPhongOutput;
			tonemapInputResource = mTargets.phongOutput.Get();
		}
		else
		{
			const auto view = camera.GetViewMatrix();
			const auto invView = DirectX::XMMatrixInverse(nullptr, view);
			const auto proj = camera.GetProjMatrix();
			const auto invProj = DirectX::XMMatrixInverse(nullptr, proj);
			const auto cameraPos = camera.GetPosition();
			const auto cameraFwd = camera.GetForward();

			if (mDLSS.IsEnabled())
			{
				const DirectX::XMFLOAT2 jitter = mDLSS.GetJitterNormalized();
				const auto jitterMatrix = DirectX::XMMatrixTranslation(jitter.x * 2.0f, -jitter.y * 2.0f, 0.0f);
				const auto jitteredViewProj = view * (proj * jitterMatrix);
				mConstantBufferData.vpMatrix = jitteredViewProj;
				mConstantBufferData.InvVpMatrix = DirectX::XMMatrixInverse(nullptr, jitteredViewProj);
			}
			else
			{
				const auto viewProj = view * proj;
				mConstantBufferData.vpMatrix = viewProj;
				mConstantBufferData.InvVpMatrix = DirectX::XMMatrixInverse(nullptr, viewProj);
			}

			mConstantBufferData.viewPos = cameraPos;
			mConstantBufferData.frameCount = static_cast<int>(mFrameCount);
			mConstantBufferData.shadowsEnabled = mShadowsEnabled ? 1 : 0;
			mConstantBufferData.reflectionsEnabled = mReflectionsEnabled ? 1 : 0;
			mConstantBufferData.maxReflectionDepth = mMaxReflectionDepth;
			mConstantBufferData.maxTransmissionDepth = mMaxTransmissionDepth;
			mConstantBufferData.risCandidates = static_cast<int>(mRISCandidates);
			mConstantBufferData.shadowRays = static_cast<int>(mPointShadowRays);
			mConstantBufferData.nearZ = camera.GetNearZ();
			mConstantBufferData.farZ = camera.GetFarZ();

			size_t cbOffset = 0;
			if (!UploadFrameConstants(mSwapChain.GetCurrentBackBufferIndex(), cbOffset))
			{
				mImGui.CancelFrameIfActive();
				return;
			}

			ID3D12Resource* depthResource = nullptr;
			std::vector<D3D12_RESOURCE_BARRIER> specificBarriers;

			if (mCurrentRenderMode == RenderMode::Hybrid)
			{
				RenderHybrid(cbOffset);
				depthResource = mTargets.renderDepth.GetResource();
			}
			else
			{
				RenderFullRayTraced(cbOffset);
				depthResource = mTargets.rtDepth.Get();
				specificBarriers = {
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferNormal.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferMaterial.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferEmission.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.rtDepth.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				};
			}

			if (mDLSS.IsEnabled())
			{
				std::vector<D3D12_RESOURCE_BARRIER> preDlssBarriers = {
					CD3DX12_RESOURCE_BARRIER::Transition(mDLSS.GetOutputResource(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.compositeOutput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.outAlbedo.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.outAlbedoSpecular.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				};
				preDlssBarriers.insert(preDlssBarriers.end(), specificBarriers.begin(), specificBarriers.end());
				mCommandList.Get()->ResourceBarrier(static_cast<UINT>(preDlssBarriers.size()), preDlssBarriers.data());

				DLSSFrameInputs dlssInputs{};
				dlssInputs.view = view;
				dlssInputs.proj = proj;
				dlssInputs.invView = invView;
				dlssInputs.invProj = invProj;
				dlssInputs.cameraPos = cameraPos;
				dlssInputs.cameraForward = cameraFwd;
				dlssInputs.nearZ = camera.GetNearZ();
				dlssInputs.farZ = camera.GetFarZ();
				dlssInputs.fovY = camera.GetFovY();
				dlssInputs.aspectRatio = camera.GetAspect();
				dlssInputs.frameIndex = mFrameCount;
				dlssInputs.renderWidth = mRenderWidth;
				dlssInputs.renderHeight = mRenderHeight;
				dlssInputs.outputWidth = mWidth;
				dlssInputs.outputHeight = mHeight;
				dlssInputs.inputColor = mTargets.compositeOutput.Get();
				dlssInputs.depth = depthResource;
				dlssInputs.motionVectors = mTargets.gbufferVelocity.Get();
				dlssInputs.albedo = mTargets.outAlbedo.Get();
				dlssInputs.specularAlbedo = mTargets.outAlbedoSpecular.Get();
				dlssInputs.normals = mTargets.gbufferNormal.Get();
				dlssInputs.roughness = mTargets.gbufferMaterial.Get();
				dlssInputs.emissive = mTargets.gbufferEmission.Get();

				mDLSS.Evaluate(mCommandList.Get(), dlssInputs);

				std::vector<D3D12_RESOURCE_BARRIER> restoreBarriers = {
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.outAlbedo.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.outAlbedoSpecular.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.compositeOutput.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(depthResource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferVelocity.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferNormal.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferMaterial.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferEmission.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(mDLSS.GetOutputResource(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				};
				if (mCurrentRenderMode == RenderMode::Hybrid)
				{
					restoreBarriers.push_back(CD3DX12_RESOURCE_BARRIER::Transition(
						mTargets.gbufferAlbedo.Get(),
						D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
						D3D12_RESOURCE_STATE_COMMON));
				}
				mCommandList.Get()->ResourceBarrier(static_cast<UINT>(restoreBarriers.size()), restoreBarriers.data());

				tonemapInputSrv = mDLSS.GetOutputSrv();
				tonemapInputResource = mDLSS.GetOutputResource();
			}
			else
			{
				std::vector<D3D12_RESOURCE_BARRIER> restoreBarriers = {
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.compositeOutput.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.outAlbedo.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.outAlbedoSpecular.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferVelocity.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
				};
				if (mCurrentRenderMode == RenderMode::Hybrid)
				{
					restoreBarriers.insert(restoreBarriers.end(),
						{
							CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferAlbedo.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
							CD3DX12_RESOURCE_BARRIER::Transition(mTargets.renderDepth.GetResource(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
							CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferNormal.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
							CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferMaterial.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
							CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferEmission.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
						});
				}
				else
				{
					restoreBarriers.insert(restoreBarriers.end(),
						{
							CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferNormal.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
							CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferMaterial.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
							CD3DX12_RESOURCE_BARRIER::Transition(mTargets.gbufferEmission.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
							CD3DX12_RESOURCE_BARRIER::Transition(mTargets.rtDepth.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
						});
				}
				mCommandList.Get()->ResourceBarrier(static_cast<UINT>(restoreBarriers.size()), restoreBarriers.data());

				tonemapInputSrv = mTargets.srvCompositeOutput;
				tonemapInputResource = mTargets.compositeOutput.Get();
			}
		}

		ToneMap(tonemapInputSrv.gpuHandle, tonemapInputResource);
		CopyTonemapToSwapChain();
	}
	else
	{
		const UINT backBufferIndex = mSwapChain.GetCurrentBackBufferIndex();
		mCommandQueue.WaitForFenceInFrame(backBufferIndex);
		mCommandList.ResetCommandList(backBufferIndex);

		D3D12_RESOURCE_BARRIER rtBarrier = CD3DX12_RESOURCE_BARRIER::Transition(
			mSwapChain.GetCurrentBackBuffer(),
			D3D12_RESOURCE_STATE_PRESENT,
			D3D12_RESOURCE_STATE_RENDER_TARGET);
		mCommandList.Get()->ResourceBarrier(1, &rtBarrier);

		const float clearColor[4] = { 0.1f, 0.1f, 0.1f, 1.0f };
		mCommandList.Get()->ClearRenderTargetView(mSwapChain.GetCurrentBackBufferView(), clearColor, 0, nullptr);
	}

	mImGui.Render(mCommandList.Get(), mSwapChain.GetCurrentBackBufferView());

	D3D12_RESOURCE_BARRIER presentBarrier = CD3DX12_RESOURCE_BARRIER::Transition(
		mSwapChain.GetCurrentBackBuffer(),
		D3D12_RESOURCE_STATE_RENDER_TARGET,
		D3D12_RESOURCE_STATE_PRESENT);
	mCommandList.Get()->ResourceBarrier(1, &presentBarrier);

	mCommandList.Get()->Close();
	ID3D12CommandList* commandLists[] = { mCommandList.Get() };
	mCommandQueue.ExecuteCommandLists(1, commandLists);

	const UINT renderedFrameIndex = mSwapChain.GetCurrentBackBufferIndex();
	mSwapChain.Present();
	mCommandQueue.SignalFenceInFrame(renderedFrameIndex);

	mDLSS.RecordCameraHistory(camera.GetViewMatrix(), camera.GetProjMatrix());
	mFrameCount++;
	mDLSS.UpdateJitter(mFrameCount, mRenderWidth, mRenderHeight);
}
