#include "pch.h"
#include "GpuScene.h"
#include "config.h"
#include "helpers.h"

using std::wcout, std::endl, std::string, std::wstring, std::vector, std::unordered_map, std::function;

namespace
{
	int TextureTypeToSlot(TextureType type)
	{
		return static_cast<int>(type);
	}

	DXGI_FORMAT MakeSRGB(DXGI_FORMAT format)
	{
		switch (format)
		{
		case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
		case DXGI_FORMAT_BC1_UNORM:      return DXGI_FORMAT_BC1_UNORM_SRGB;
		case DXGI_FORMAT_BC2_UNORM:      return DXGI_FORMAT_BC2_UNORM_SRGB;
		case DXGI_FORMAT_BC3_UNORM:      return DXGI_FORMAT_BC3_UNORM_SRGB;
		case DXGI_FORMAT_BC7_UNORM:      return DXGI_FORMAT_BC7_UNORM_SRGB;
		default:                         return format;
		}
	}

	DirectX::XMFLOAT3 NormalizeSafe(float x, float y, float z, const DirectX::XMFLOAT3& fallback)
	{
		DirectX::XMVECTOR v = DirectX::XMVectorSet(x, y, z, 0.0f);
		if (DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(v)) < 1e-8f)
		{
			return fallback;
		}
		DirectX::XMFLOAT3 out{};
		DirectX::XMStoreFloat3(&out, DirectX::XMVector3Normalize(v));
		return out;
	}

	void SortMeshListBackToFront(std::vector<MeshGpuData>& meshes, const DirectX::XMFLOAT3& cameraPos)
	{
		const DirectX::XMVECTOR camPos = DirectX::XMLoadFloat3(&cameraPos);
		for (auto& mesh : meshes)
		{
			const DirectX::XMVECTOR center = DirectX::XMLoadFloat3(&mesh.center);
			const DirectX::XMVECTOR toCamera = DirectX::XMVectorSubtract(camPos, center);
			mesh.distanceToCameraSquared = DirectX::XMVectorGetX(DirectX::XMVector3LengthSq(toCamera));
		}

		std::sort(meshes.begin(), meshes.end(),
			[](const MeshGpuData& a, const MeshGpuData& b)
			{
				return a.distanceToCameraSquared > b.distanceToCameraSquared;
			});
	}
}

void GpuScene::Initialize(
	ID3D12Device5* device,
	DescriptorHeap& srvHeap,
	D3D12CommandList& cmdList,
	D3D12CommandQueue& cmdQueue,
	UploadHeap& uploadHeap,
	const HLSLCompiler& shaderCompiler,
	bool rayTracingSupported)
{
	mDevice = device;
	mSrvHeap = &srvHeap;
	mCommandList = &cmdList;
	mCommandQueue = &cmdQueue;
	mUploadHeap = &uploadHeap;
	mRayTracingSupported = rayTracingSupported;

	HLSLShader mipmapShader = shaderCompiler.CompileFromFile(L"Source/Shaders/MipmapShader.hlsl", L"cs_6_0");
	mTextureLoader.Initialize(mDevice, mSrvHeap, mCommandQueue, mCommandList, mUploadHeap, std::move(mipmapShader));

	if (mRayTracingSupported)
	{
		mRayTracingBuilder.Initialize(mDevice, mCommandList->Get(), mCommandQueue);
	}

	EnsureLightBufferCapacity(cMaxLights);
	InitializeDummyTextures();
}

void GpuScene::InitializeDummyTextures()
{
	mUploadHeap->Reset();
	mCommandList->ResetCommandList(0);

	mDefaultTextures =
	{
		.white  = mTextureLoader.CreateSolidDummyTexture(0xFFFFFFFF),
		.normal = mTextureLoader.CreateSolidDummyTexture(0xFFFF8080),
	};

	mCommandList->Get()->Close();
	ID3D12CommandList* lists[] = { mCommandList->Get() };
	mCommandQueue->ExecuteCommandLists(1, lists);
	mCommandQueue->Flush();
}

void GpuScene::EnsureLightBufferCapacity(size_t requiredLightCount)
{
	const size_t targetCapacity = std::max<size_t>(requiredLightCount, cMaxLights);
	if (targetCapacity <= mLightBufferCapacity && mGlobalLightBuffer.Get() != nullptr)
		return;

	mCommandQueue->Flush();

	const UINT bufferBytes = static_cast<UINT>(targetCapacity * sizeof(LightData));
	mGlobalLightBuffer.Initialize(
		mDevice,
		bufferBytes,
		D3D12_HEAP_TYPE_UPLOAD,
		D3D12_RESOURCE_STATE_GENERIC_READ);
	mGlobalLightBuffer.Get()->SetName(L"Global Light Buffer");
	mLightBufferCapacity = targetCapacity;
}

void GpuScene::CreateTextureView(ID3D12Resource* resource, DXGI_FORMAT format, D3D12_CPU_DESCRIPTOR_HANDLE handle, UINT mipLevels)
{
	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Format = format;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Texture2D.MipLevels = mipLevels;
	mDevice->CreateShaderResourceView(resource, &srvDesc, handle);
}

void GpuScene::DispatchTextureDecoding(size_t startModelIndex)
{
	for (size_t i = startModelIndex; i < mModels.size(); ++i)
	{
		const auto& modelPtr = mModels[i];
		for (const Mesh& mesh : modelPtr->mMeshes)
		{
			for (const Texture& cpuTex : mesh.mTextures)
			{
				string fullPath = modelPtr->mDirectory + "\\" + cpuTex.mPath;
				if (fullPath.ends_with(".dds") || fullPath.ends_with(".DDS"))
					continue;

				if (!mTextureCache.contains(fullPath))
				{
					auto fut = std::async(
						std::launch::async,
						ImageDecoder::DecodeImageRGBA8_ThreadSafe,
						wstring(fullPath.begin(), fullPath.end()));
					mTextureCache[fullPath].decodeFuture = std::move(fut);
				}
			}
		}
	}
}

void GpuScene::CreateMaterial(
	const Mesh& mesh,
	const string& directory,
	MeshGpuData& gpuData,
	const function<void()>& executeBatch,
	DirectX::ResourceUploadBatch& ddsBatch)
{
	unordered_map<int, string> textureMap;
	for (const Texture& cpuTex : mesh.mTextures)
		textureMap[TextureTypeToSlot(cpuTex.mType)] = cpuTex.mPath;

	gpuData.materialTable = mSrvHeap->Allocate(Config::cNumberOfTextureSlots);
	if (gpuData.materialTable.index == UINT_MAX)
	{
		throw std::runtime_error("Shader-visible SRV descriptor heap exhausted while creating material.");
	}

	const UINT descriptorStride = mDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

	auto processSlot = [&](int slotIndex, const GPUTexture& fallback)
	{
		D3D12_CPU_DESCRIPTOR_HANDLE dst = gpuData.materialTable.cpuHandle;
		dst.ptr += static_cast<SIZE_T>(slotIndex) * descriptorStride;

		auto it = textureMap.find(slotIndex);
		if (it != textureMap.end())
		{
			string fullPath = directory + "\\" + it->second;
			GPUTextureLoadState& loadState = mTextureCache[fullPath];

			if (!loadState.gpuTexture.resource.Get())
			{
				const bool isSRGB = (slotIndex == 0 || slotIndex == 4); // Albedo or Emissive
				const bool isDDS = fullPath.ends_with(".dds") || fullPath.ends_with(".DDS");
				if (isDDS)
				{
					loadState.gpuTexture = mTextureLoader.CreateTextureFromDDSPath(wstring(fullPath.begin(), fullPath.end()), ddsBatch);
					if (isSRGB)
					{
						loadState.gpuTexture.format = MakeSRGB(loadState.gpuTexture.format);
					}
				}
				else
				{
					if (loadState.decodeFuture.valid())
					{
						loadState.decodedImage = loadState.decodeFuture.get();
					}

					loadState.gpuTexture = mTextureLoader.CreateTextureFromDecodedImage(loadState.decodedImage, executeBatch, isSRGB);
					loadState.decodedImage = {};
				}
			}

			GPUTexture& gpuTex = loadState.gpuTexture;
			CreateTextureView(gpuTex.resource.Get(), gpuTex.format, dst, gpuTex.mipLevels);
		}
		else
		{
			CreateTextureView(fallback.resource.Get(), fallback.format, dst, fallback.mipLevels);
		}
	};

	processSlot(0, mDefaultTextures.white);  // Albedo
	processSlot(1, mDefaultTextures.white);  // Metallic
	processSlot(2, mDefaultTextures.white);  // Roughness
	processSlot(3, mDefaultTextures.normal); // Normal
	processSlot(4, mDefaultTextures.white);  // Emissive
}

void GpuScene::UploadSingleMesh(
	const Mesh& mesh,
	const string& directory,
	const function<void()>& executeBatch,
	DirectX::ResourceUploadBatch& ddsBatch)
{
	const size_t vbSize = mesh.mVertices.size() * sizeof(::Vertex);
	const size_t ibSize = mesh.mIndices.size() * sizeof(unsigned int);
	const UINT vbSizeUINT = static_cast<UINT>(vbSize);
	const UINT ibSizeUINT = static_cast<UINT>(ibSize);

	if (!mUploadHeap->CanAllocate(vbSize + ibSize))
	{
		executeBatch();
	}

	MeshGpuData gpu{};
	gpu.materialData = mesh.mMaterialData;
	gpu.vb.Initialize(mDevice, vbSizeUINT, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
	gpu.ib.Initialize(mDevice, ibSizeUINT, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);

	auto vbAlloc = mUploadHeap->Allocate(vbSize);
	auto ibAlloc = mUploadHeap->Allocate(ibSize);
	if (!vbAlloc.cpuPtr || !ibAlloc.cpuPtr)
		throw std::runtime_error("Upload heap out of space for mesh buffers batch.");

	memcpy(vbAlloc.cpuPtr, mesh.mVertices.data(), vbSize);
	memcpy(ibAlloc.cpuPtr, mesh.mIndices.data(), ibSize);

	mCommandList->Get()->CopyBufferRegion(gpu.vb.Get(), 0, mUploadHeap->GetResource(), vbAlloc.offset, vbSize);
	mCommandList->Get()->CopyBufferRegion(gpu.ib.Get(), 0, mUploadHeap->GetResource(), ibAlloc.offset, ibSize);

	// Combined read states allow both Input Assembler binding and DXR ByteAddressBuffer / BLAS reads
	D3D12_RESOURCE_BARRIER barriers[] = {
		CD3DX12_RESOURCE_BARRIER::Transition(
			gpu.vb.Get(),
			D3D12_RESOURCE_STATE_COPY_DEST,
			D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
		CD3DX12_RESOURCE_BARRIER::Transition(
			gpu.ib.Get(),
			D3D12_RESOURCE_STATE_COPY_DEST,
			D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
	};
	mCommandList->Get()->ResourceBarrier(_countof(barriers), barriers);

	gpu.vbv.BufferLocation = gpu.vb.Get()->GetGPUVirtualAddress();
	gpu.vbv.SizeInBytes = vbSizeUINT;
	gpu.vbv.StrideInBytes = sizeof(::Vertex);

	gpu.ibv.BufferLocation = gpu.ib.Get()->GetGPUVirtualAddress();
	gpu.ibv.SizeInBytes = ibSizeUINT;
	gpu.ibv.Format = DXGI_FORMAT_R32_UINT;

	CreateMaterial(mesh, directory, gpu, executeBatch, ddsBatch);

	gpu.center = mesh.mCenter;
	switch (mesh.mRenderLayer)
	{
	case RenderLayer::Opaque:
		if (mesh.mDoubleSided) mOpaqueDoubleSidedMeshes.push_back(std::move(gpu));
		else                   mOpaqueSingleSidedMeshes.push_back(std::move(gpu));
		break;
	case RenderLayer::Masked:
		if (mesh.mDoubleSided) mMaskedDoubleSidedMeshes.push_back(std::move(gpu));
		else                   mMaskedSingleSidedMeshes.push_back(std::move(gpu));
		break;
	case RenderLayer::Blend:
		if (mesh.mDoubleSided) mTransparentDoubleSidedMeshes.push_back(std::move(gpu));
		else                   mTransparentSingleSidedMeshes.push_back(std::move(gpu));
		break;
	default:
		break;
	}
}

void GpuScene::UploadMeshes(size_t startModelIndex, const function<void()>& executeBatch, DirectX::ResourceUploadBatch& ddsBatch)
{
	for (size_t i = startModelIndex; i < mModels.size(); ++i)
	{
		const auto& modelPtr = mModels[i];
		for (const Mesh& mesh : modelPtr->mMeshes)
		{
			UploadSingleMesh(mesh, modelPtr->mDirectory, executeBatch, ddsBatch);
		}
	}
}

void GpuScene::BuildMeshGpuData(size_t startModelIndex)
{
	mUploadHeap->Reset();
	mCommandList->ResetCommandList(0);
	DirectX::ResourceUploadBatch ddsBatch(mDevice);
	ddsBatch.Begin();

	auto executeBatch = [this]()
	{
		mCommandList->Get()->Close();
		ID3D12CommandList* lists[] = { mCommandList->Get() };
		mCommandQueue->ExecuteCommandLists(1, lists);
		mCommandQueue->Flush();

		mUploadHeap->Reset();
		mCommandList->ResetCommandList(0);
		mTextureLoader.Reset();
	};

	DispatchTextureDecoding(startModelIndex);
	UploadMeshes(startModelIndex, executeBatch, ddsBatch);
	executeBatch();

	auto ddsUploadFuture = ddsBatch.End(mCommandQueue->Get());
	ddsUploadFuture.wait();

	mCommandList->Get()->Close();
}

void GpuScene::CollectStaticLights()
{
	mStaticLights.clear();
	mSunIndex = -1;

	vector<LightData> dirLights;
	for (const auto& modelPtr : mModels)
	{
		for (const auto& light : modelPtr->mLights)
		{
			if (light.dirType.w > 0.5f)
			{
				dirLights.push_back(light);
			}
			else
			{
				mStaticLights.push_back(light);
			}	
		}
	}

	mNumPointLights = static_cast<int>(mStaticLights.size());

	// Directional lights follow all point lights (FullRT expects point lights in [0, numPointLights) and directional in [numPointLights, numLights))
	mStaticLights.insert(mStaticLights.end(), dirLights.begin(), dirLights.end());

	mSunIndex = static_cast<int>(mStaticLights.size());
	LightData sunLight{};
	sunLight.dirType = DirectX::XMFLOAT4(mSunDirection.x, mSunDirection.y, mSunDirection.z, 1.0f);

	const DirectX::XMFLOAT3 activeSunColor = mSunEnabled ? mSunColor : DirectX::XMFLOAT3(0.0f, 0.0f, 0.0f);
	sunLight.diffuseColor = DirectX::XMFLOAT4(activeSunColor.x, activeSunColor.y, activeSunColor.z, 1.0f);
	sunLight.specularColor = DirectX::XMFLOAT4(activeSunColor.x, activeSunColor.y, activeSunColor.z, 1.0f);
	mStaticLights.push_back(sunLight);

	UploadLightsToGPU();
}

void GpuScene::UploadLightsToGPU()
{
	if (mStaticLights.empty())
		return;

	EnsureLightBufferCapacity(mStaticLights.size());

	void* pData = nullptr;
	const D3D12_RANGE readRange = { 0, 0 };
	HRESULT hr = mGlobalLightBuffer.Get()->Map(0, &readRange, &pData);
	ASSERT_HR(hr, "Failed to map global light buffer for update.");

	memcpy(pData, mStaticLights.data(), mStaticLights.size() * sizeof(LightData));
	mGlobalLightBuffer.Get()->Unmap(0, nullptr);
}

void GpuScene::SyncLightConstants(ConstantBufferData& cbData) const
{
	const size_t cbLightCount = std::min<size_t>(mStaticLights.size(), cMaxLights);
	if (cbLightCount > 0)
	{
		memcpy(cbData.lights, mStaticLights.data(), cbLightCount * sizeof(LightData));
	}
	for (size_t i = cbLightCount; i < cMaxLights; ++i)
	{
		cbData.lights[i] = LightData{};
	}

	cbData.numLights = static_cast<int>(mStaticLights.size());
	cbData.numPointLights = mNumPointLights;
}

void GpuScene::BuildAccelerationStructuresAndSBTs(
	RayTracingPipeline& reflectionsPipeline,
	RayTracingPipeline& fullRtPipeline)
{
	if (!mRayTracingSupported)
		return;

	mCommandList->ResetCommandList(0);

	mRayTracingBuilder.BuildSingleGlobalBLAS(
		mOpaqueSingleSidedMeshes,
		mOpaqueDoubleSidedMeshes,
		mMaskedSingleSidedMeshes,
		mMaskedDoubleSidedMeshes,
		mTransparentSingleSidedMeshes,
		mTransparentDoubleSidedMeshes,
		mUnifiedBLAS);

	const UINT instanceDescSize = static_cast<UINT>(sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
	mInstanceDescBuffer.Initialize(
		mDevice,
		instanceDescSize,
		D3D12_HEAP_TYPE_UPLOAD,
		D3D12_RESOURCE_STATE_GENERIC_READ);

	mRayTracingBuilder.BuildSingleGlobalTLAS(
		mUnifiedBLAS,
		mTLAS,
		mTLAS_Scratch,
		mInstanceDescBuffer);

	mCommandList->Get()->Close();
	ID3D12CommandList* lists[] = { mCommandList->Get() };
	mCommandQueue->ExecuteCommandLists(1, lists);
	mCommandQueue->Flush();

	mRayTracingBuilder.ClearScratchResources();

	RebuildPipelineSBTs(reflectionsPipeline, fullRtPipeline);
}

void GpuScene::RebuildPipelineSBTs(
	RayTracingPipeline& reflectionsPipeline,
	RayTracingPipeline& fullRtPipeline) const
{
	if (!mRayTracingSupported || !mSceneLoaded)
		return;

	std::initializer_list<std::span<const MeshGpuData>> allMeshes =
	{
		mOpaqueSingleSidedMeshes,
		mOpaqueDoubleSidedMeshes,
		mMaskedSingleSidedMeshes,
		mMaskedDoubleSidedMeshes,
		mTransparentSingleSidedMeshes,
		mTransparentDoubleSidedMeshes
	};

	reflectionsPipeline.BuildSBT(mDevice, allMeshes);
	fullRtPipeline.BuildSBT(mDevice, allMeshes);
}

bool GpuScene::LoadMultipleScenes(
	std::vector<std::unique_ptr<Model>> models,
	RayTracingPipeline& reflectionsPipeline,
	RayTracingPipeline& fullRtPipeline)
{
	if (!mModels.empty() || mSceneLoaded)
		Unload();

	if (models.empty())
		return false;

	wcout << L"Loading " << models.size() << L" scene(s)..." << endl;
	mCommandQueue->Flush();

	size_t successfullyLoaded = 0;
	const size_t totalAttempted = models.size();

	for (size_t i = 0; i < models.size(); ++i)
	{
		auto& model = models[i];
		if (!model)
			continue;

		if (model->mMeshes.empty())
		{
			wcout << L"Warning: Model " << (i + 1) << L" has no meshes, skipping." << endl;
			continue;
		}

		mModels.push_back(std::move(model));
		successfullyLoaded++;
		wcout << L"Successfully added model " << successfullyLoaded << L" / " << totalAttempted << endl;
	}

	if (successfullyLoaded == 0)
	{
		wcout << L"Error: No models could be loaded." << endl;
		return false;
	}

	try
	{
		const auto startTime = std::chrono::steady_clock::now();
		BuildMeshGpuData(0);
		const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - startTime;
		wcout << L"Mesh GPU data built in " << elapsed.count() << L" seconds." << endl;
	}
	catch (const std::exception& e)
	{
		wcout << L"Error building mesh GPU data: " << e.what() << endl;
		if (GetTotalMeshCount() == 0)
		{
			wcout << L"No meshes could be uploaded to GPU. Unloading all models." << endl;
			Unload();
			return false;
		}
	}

	try
	{
		const auto rtStart = std::chrono::steady_clock::now();
		mSceneLoaded = (GetTotalMeshCount() > 0);
		BuildAccelerationStructuresAndSBTs(reflectionsPipeline, fullRtPipeline);
		const std::chrono::duration<double> rtElapsed = std::chrono::steady_clock::now() - rtStart;
		wcout << L"Ray tracing structures built in " << rtElapsed.count() << L" seconds." << endl;
	}
	catch (const std::exception& e)
	{
		wcout << L"Warning: Failed to build ray tracing structures: " << e.what() << endl;
	}

	try
	{
		CollectStaticLights();
	}
	catch (const std::exception& e)
	{
		wcout << L"Warning: Failed to collect lights: " << e.what() << endl;
	}

	const size_t loadedMeshCount = GetTotalMeshCount();
	if (loadedMeshCount > 0)
	{
		wcout << L"Scene(s) loaded successfully! (" << successfullyLoaded << L" model(s), "
			<< loadedMeshCount << L" meshes)" << endl;
		mSceneLoaded = true;
		return true;
	}

	wcout << L"No meshes could be loaded to GPU." << endl;
	Unload();
	return false;
}

bool GpuScene::AddExtensionScenes(
	std::vector<std::unique_ptr<Model>> models,
	RayTracingPipeline& reflectionsPipeline,
	RayTracingPipeline& fullRtPipeline)
{
	if (models.empty())
	{
		return false;
	}

	wcout << L"Adding " << models.size() << L" extension scene(s)..." << endl;
	mCommandQueue->Flush();

	const size_t previousModelCount = mModels.size();
	const size_t previousMeshCount = GetTotalMeshCount();
	const UINT previousSrvOffset = mSrvHeap->GetAllocatedCount();

	const size_t prevOpaqueSingle = mOpaqueSingleSidedMeshes.size();
	const size_t prevOpaqueDouble = mOpaqueDoubleSidedMeshes.size();
	const size_t prevMaskedSingle = mMaskedSingleSidedMeshes.size();
	const size_t prevMaskedDouble = mMaskedDoubleSidedMeshes.size();
	const size_t prevTransSingle  = mTransparentSingleSidedMeshes.size();
	const size_t prevTransDouble  = mTransparentDoubleSidedMeshes.size();

	size_t successfullyLoaded = 0;
	const size_t totalAttempted = models.size();

	for (size_t i = 0; i < models.size(); ++i)
	{
		auto& model = models[i];
		if (!model)
			continue;

		if (model->mMeshes.empty())
		{
			wcout << L"Warning: Extension model " << (i + 1) << L" has no meshes, skipping." << endl;
			continue;
		}

		mModels.push_back(std::move(model));
		successfullyLoaded++;
		wcout << L"Successfully added extension model " << successfullyLoaded << L" / " << totalAttempted << endl;
	}

	if (successfullyLoaded == 0)
	{
		wcout << L"Error: No extension models could be loaded." << endl;
		return false;
	}

	try
	{
		const auto startTime = std::chrono::steady_clock::now();
		// Only upload the newly appended models [previousModelCount .. end)
		BuildMeshGpuData(previousModelCount);
		const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - startTime;
		wcout << L"Extension mesh GPU data uploaded in " << elapsed.count() << L" seconds." << endl;
	}
	catch (const std::exception& e)
	{
		wcout << L"Error uploading extension mesh GPU data: " << e.what() << L". Reverting extension load." << endl;
		mCommandQueue->Flush();
		mModels.resize(previousModelCount);
		mOpaqueSingleSidedMeshes.resize(prevOpaqueSingle);
		mOpaqueDoubleSidedMeshes.resize(prevOpaqueDouble);
		mMaskedSingleSidedMeshes.resize(prevMaskedSingle);
		mMaskedDoubleSidedMeshes.resize(prevMaskedDouble);
		mTransparentSingleSidedMeshes.resize(prevTransSingle);
		mTransparentDoubleSidedMeshes.resize(prevTransDouble);
		mSrvHeap->ResetTo(previousSrvOffset);
		return false;
	}

	mSceneLoaded = (GetTotalMeshCount() > 0);

	try
	{
		const auto rtStart = std::chrono::steady_clock::now();
		BuildAccelerationStructuresAndSBTs(reflectionsPipeline, fullRtPipeline);
		const std::chrono::duration<double> rtElapsed = std::chrono::steady_clock::now() - rtStart;
		wcout << L"Ray tracing structures rebuilt in " << rtElapsed.count() << L" seconds." << endl;
	}
	catch (const std::exception& e)
	{
		wcout << L"Warning: Failed to rebuild ray tracing structures: " << e.what() << endl;
	}

	try
	{
		CollectStaticLights();
	}
	catch (const std::exception& e)
	{
		wcout << L"Warning: Failed to collect lights: " << e.what() << endl;
	}

	const size_t newMeshCount = GetTotalMeshCount();
	const size_t addedMeshCount = newMeshCount - previousMeshCount;
	wcout << L"Extension scene(s) added successfully! (Total: " << mModels.size() << L" model(s), "
		<< newMeshCount << L" meshes, added: " << addedMeshCount << L" meshes)" << endl;
	return true;
}

void GpuScene::Unload()
{
	wcout << L"Unloading scene..." << endl;
	if (mCommandQueue)
	{
		mCommandQueue->Flush();
	}

	mOpaqueSingleSidedMeshes.clear();
	mOpaqueDoubleSidedMeshes.clear();
	mMaskedSingleSidedMeshes.clear();
	mMaskedDoubleSidedMeshes.clear();
	mTransparentSingleSidedMeshes.clear();
	mTransparentDoubleSidedMeshes.clear();

	mModels.clear();
	mTextureCache.clear();
	mStaticLights.clear();
	mSunIndex = -1;
	mNumPointLights = 0;

	if (mUploadHeap)
	{
		mUploadHeap->Reset();
	}
	mTextureLoader.Reset();

	if (mSrvHeap && mSceneSrvHeapWatermark > 0)
	{
		mSrvHeap->ResetTo(mSceneSrvHeapWatermark);
	}

	mUnifiedBLAS.Reset();
	mTLAS.Reset();
	mTLAS_Scratch.Reset();
	mInstanceDescBuffer.Reset();
	mSceneLoaded = false;

	wcout << L"Scene unloaded." << endl;
}

void GpuScene::SortTransparentMeshes(const DirectX::XMFLOAT3& cameraPos)
{
	SortMeshListBackToFront(mTransparentSingleSidedMeshes, cameraPos);
	SortMeshListBackToFront(mTransparentDoubleSidedMeshes, cameraPos);
}

void GpuScene::SetSunColor(float r, float g, float b)
{
	mSunColor = { r, g, b };

	if (mSunIndex >= 0 && mSunIndex < static_cast<int>(mStaticLights.size()))
	{
		const DirectX::XMFLOAT3 c = mSunEnabled ? mSunColor : DirectX::XMFLOAT3(0.0f, 0.0f, 0.0f);
		mStaticLights[mSunIndex].diffuseColor = { c.x, c.y, c.z, 1.0f };
		mStaticLights[mSunIndex].specularColor = { c.x, c.y, c.z, 1.0f };
		UploadLightsToGPU();
	}
}

void GpuScene::SetSunEnabled(bool enabled)
{
	mSunEnabled = enabled;
	if (mSunIndex >= 0 && mSunIndex < static_cast<int>(mStaticLights.size()))
	{
		const DirectX::XMFLOAT3 c = mSunEnabled ? mSunColor : DirectX::XMFLOAT3(0.0f, 0.0f, 0.0f);
		mStaticLights[mSunIndex].diffuseColor = { c.x, c.y, c.z, 1.0f };
		mStaticLights[mSunIndex].specularColor = { c.x, c.y, c.z, 1.0f };
		UploadLightsToGPU();
	}
}

void GpuScene::SetSunDirection(float x, float y, float z)
{
	mSunDirection = NormalizeSafe(x, y, z, mSunDirection);

	if (mSunIndex >= 0 && mSunIndex < static_cast<int>(mStaticLights.size()))
	{
		LightData& sun = mStaticLights[mSunIndex];
		if (sun.dirType.w > 0.5f)
		{
			sun.dirType = { mSunDirection.x, mSunDirection.y, mSunDirection.z, 1.0f };
		}
		UploadLightsToGPU();
	}
}

size_t GpuScene::GetTotalMeshCount() const
{
	return
		mOpaqueSingleSidedMeshes.size() +
		mOpaqueDoubleSidedMeshes.size() +
		mMaskedSingleSidedMeshes.size() +
		mMaskedDoubleSidedMeshes.size() +
		mTransparentSingleSidedMeshes.size() +
		mTransparentDoubleSidedMeshes.size();
}
