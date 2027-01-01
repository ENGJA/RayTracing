#include "pch.h"
#include "StreamlineDLSS.h"

namespace
{
	sl::float4x4 XMMatrixToSLFloat4x4(const DirectX::XMMATRIX& mat)
	{
		sl::float4x4 result;
		DirectX::XMFLOAT4X4 temp;
		DirectX::XMStoreFloat4x4(&temp, mat);

		for (int row = 0; row < 4; ++row)
		{
			result[row].x = temp.m[row][0];
			result[row].y = temp.m[row][1];
			result[row].z = temp.m[row][2];
			result[row].w = temp.m[row][3];
		}
		return result;
	}

	float HaltonSequence(int index, int base)
	{
		float result = 0.0f;
		float f = 1.0f / static_cast<float>(base);
		int i = index;
		while (i > 0)
		{
			result += f * static_cast<float>(i % base);
			i /= base;
			f /= static_cast<float>(base);
		}
		return result;
	}
}

void StreamlineDLSS::InitializeStreamline()
{
	sl::Preferences pref{};
	pref.showConsole = false;
	pref.logLevel = sl::LogLevel::eDefault;
	pref.pathsToPlugins = nullptr;
	pref.numPathsToPlugins = 0;
	pref.applicationId = 231313132;
	pref.logMessageCallback = [](sl::LogType type, const char* msg)
	{
		if (type == sl::LogType::eError)
		{
			std::cerr << "[Streamline][Error] " << msg;
		}
	};

	sl::Feature featuresToLoad[] = { sl::kFeatureDLSS_RR };
	pref.featuresToLoad = featuresToLoad;
	pref.numFeaturesToLoad = _countof(featuresToLoad);
	pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;

	if (SL_FAILED(res, slInit(pref)))
	{
		std::cerr << "Failed to initialize Streamline. Result was: " << static_cast<int>(res) << std::endl;
		return;
	}

	mStreamlineInitialized = true;
	std::cout << "Streamline initialized successfully." << std::endl;
}

bool StreamlineDLSS::CheckDLSSRRSupport(LUID adapterLuid)
{
	mSupported = false;
	if (!mStreamlineInitialized)
	{
		mMode = sl::DLSSMode::eOff;
		return false;
	}

	sl::AdapterInfo adapterInfo{};
	adapterInfo.deviceLUID = reinterpret_cast<uint8_t*>(&adapterLuid);
	adapterInfo.deviceLUIDSizeInBytes = sizeof(adapterLuid);

	const sl::Result res = slIsFeatureSupported(sl::kFeatureDLSS_RR, adapterInfo);
	mSupported = (res == sl::Result::eOk);
	if (!mSupported)
	{
		mMode = sl::DLSSMode::eOff;
		std::cout << "DLSS-RR is not supported on this GPU. Result: " << static_cast<int>(res) << std::endl;
	}
	return mSupported;
}

void StreamlineDLSS::BindDeviceAndSwapChain(ID3D12Device* device, DXGISwapChain& swapChain)
{
	if (!mStreamlineInitialized)
		return;

	if (SL_FAILED(res, slSetD3DDevice(device)))
	{
		std::cerr << "Failed to set D3D device for Streamline. Result was: " << static_cast<int>(res) << std::endl;
		Shutdown(swapChain);
	}
	else if (SL_FAILED(res, slUpgradeInterface(reinterpret_cast<void**>(swapChain.GetAddressOf()))))
	{
		std::cerr << "Failed to upgrade swap chain for Streamline. Result was: " << static_cast<int>(res) << std::endl;
	}
}

void StreamlineDLSS::AllocateDescriptors(DescriptorHeap& srvHeap)
{
	mUavHandle = srvHeap.Allocate();
	mSrvHandle = srvHeap.Allocate();
}

void StreamlineDLSS::ConfigureViewport(
	ID3D12Device* device,
	UINT outputWidth,
	UINT outputHeight,
	UINT& outRenderWidth,
	UINT& outRenderHeight)
{
	mEnabled = false;

	if (!mStreamlineInitialized || !mSupported || mMode == sl::DLSSMode::eOff)
	{
		outRenderWidth = outputWidth;
		outRenderHeight = outputHeight;
		return;
	}

	mOptions = {};
	mOptions.mode = mMode;
	mOptions.outputWidth = outputWidth;
	mOptions.outputHeight = outputHeight;
	mOptions.colorBuffersHDR = sl::Boolean::eTrue;
	mOptions.preExposure = 1.0f;
	mOptions.exposureScale = 1.0f;
	mOptions.normalRoughnessMode = sl::DLSSDNormalRoughnessMode::eUnpacked;

	sl::DLSSDOptimalSettings optimalSettings{};
	if (SL_FAILED(res, slDLSSDGetOptimalSettings(mOptions, optimalSettings)) ||
		optimalSettings.optimalRenderWidth == 0 || optimalSettings.optimalRenderHeight == 0)
	{
		std::cerr << "Failed to get DLSS optimal settings. Result was: " << static_cast<int>(res) << std::endl;
		outRenderWidth = outputWidth;
		outRenderHeight = outputHeight;
		return;
	}

	outRenderWidth = optimalSettings.optimalRenderWidth;
	outRenderHeight = optimalSettings.optimalRenderHeight;
	std::cout << "DLSS Optimal Render Size: " << outRenderWidth << "x" << outRenderHeight << std::endl;

	auto dlssOutputDesc = CD3DX12_RESOURCE_DESC::Tex2D(
		DXGI_FORMAT_R16G16B16A16_FLOAT,
		outputWidth,
		outputHeight,
		1, 1, 1, 0,
		D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);

	mOutputTexture.Initialize(device, dlssOutputDesc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
	mOutputTexture.Get()->SetName(L"DLSS Output Texture");

	D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	device->CreateUnorderedAccessView(mOutputTexture.Get(), nullptr, &uavDesc, mUavHandle.cpuHandle);

	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Texture2D.MipLevels = 1;
	device->CreateShaderResourceView(mOutputTexture.Get(), &srvDesc, mSrvHandle.cpuHandle);

	if (SL_FAILED(res, slDLSSDSetOptions(mViewport, mOptions)))
	{
		std::cerr << "Failed to set DLSS options. Result was: " << static_cast<int>(res) << std::endl;
		return;
	}

	mEnabled = true;
	mResetHistory = true;
	std::cout << "DLSS initialized successfully." << std::endl;
}

bool StreamlineDLSS::SetMode(
	sl::DLSSMode mode,
	ID3D12Device* device,
	UINT outputWidth,
	UINT outputHeight,
	UINT& outRenderWidth,
	UINT& outRenderHeight)
{
	if (!mSupported && mode != sl::DLSSMode::eOff)
	{
		return false;
	}

	if (mMode == mode)
	{
		return false;
	}

	mMode = mode;
	std::cout << "DLSS Mode changed to: " << static_cast<int>(mode) << std::endl;

	if (mMode != sl::DLSSMode::eOff)
	{
		ConfigureViewport(device, outputWidth, outputHeight, outRenderWidth, outRenderHeight);
	}
	else
	{
		if (mEnabled)
		{
			sl::DLSSDOptions offOptions = {};
			offOptions.mode = sl::DLSSMode::eOff;
			slDLSSDSetOptions(mViewport, offOptions);

			if (SL_FAILED(res, slFreeResources(sl::kFeatureDLSS_RR, mViewport)))
			{
				std::cerr << "Failed to free DLSS-RR resources. Result was: " << static_cast<int>(res) << std::endl;
			}
			mEnabled = false;
		}
		mOutputTexture.Reset();
		outRenderWidth = outputWidth;
		outRenderHeight = outputHeight;
	}

	mResetHistory = true;
	return true;
}

void StreamlineDLSS::UpdateJitter(UINT frameIndex, UINT renderWidth, UINT renderHeight)
{
	if (renderWidth == 0 || renderHeight == 0)
	{
		return;
	}

	const int jitterIndex = static_cast<int>(frameIndex % 16) + 1;
	const float jitterX = HaltonSequence(jitterIndex, 2) - 0.5f;
	const float jitterY = HaltonSequence(jitterIndex, 3) - 0.5f;

	mJitterPixels = { jitterX, jitterY };
	mJitterNormalized = {
		jitterX / static_cast<float>(renderWidth),
		jitterY / static_cast<float>(renderHeight)
	};
}

void StreamlineDLSS::Evaluate(ID3D12GraphicsCommandList* cmdList, const DLSSFrameInputs& inputs)
{
	uint32_t frameIdx = inputs.frameIndex;
	sl::FrameToken* frameToken = nullptr;
	if (SL_FAILED(res, slGetNewFrameToken(frameToken, &frameIdx)))
	{
		std::cerr << "Failed to get new DLSS frame token. Result was: " << static_cast<int>(res) << std::endl;
		return;
	}

	if (mResetHistory)
	{
		mPrevViewMatrix = inputs.view;
		mPrevProjMatrix = inputs.proj;
	}

	sl::Constants slConstants{};
	slConstants.cameraViewToClip = XMMatrixToSLFloat4x4(inputs.proj);
	slConstants.clipToCameraView = XMMatrixToSLFloat4x4(inputs.invProj);

	const DirectX::XMMATRIX clipToPrevClip = inputs.invProj * inputs.invView * mPrevViewMatrix * mPrevProjMatrix;
	slConstants.clipToPrevClip = XMMatrixToSLFloat4x4(clipToPrevClip);

	const DirectX::XMMATRIX prevClipToClip = DirectX::XMMatrixInverse(nullptr, clipToPrevClip);
	slConstants.prevClipToClip = XMMatrixToSLFloat4x4(prevClipToClip);

	slConstants.jitterOffset = sl::float2(mJitterPixels.x, mJitterPixels.y);
	slConstants.mvecScale = sl::float2(
		1.0f / static_cast<float>(inputs.renderWidth),
		1.0f / static_cast<float>(inputs.renderHeight));

	DirectX::XMFLOAT4X4 invViewMat;
	DirectX::XMStoreFloat4x4(&invViewMat, inputs.invView);

	slConstants.cameraPos = sl::float3(inputs.cameraPos.x, inputs.cameraPos.y, inputs.cameraPos.z);
	slConstants.cameraRight = sl::float3(invViewMat._11, invViewMat._12, invViewMat._13);
	slConstants.cameraUp = sl::float3(invViewMat._21, invViewMat._22, invViewMat._23);
	slConstants.cameraFwd = sl::float3(inputs.cameraForward.x, inputs.cameraForward.y, inputs.cameraForward.z);

	slConstants.depthInverted = sl::Boolean::eFalse;
	slConstants.cameraMotionIncluded = sl::Boolean::eFalse;
	slConstants.motionVectors3D = sl::Boolean::eFalse;
	slConstants.reset = mResetHistory ? sl::Boolean::eTrue : sl::Boolean::eFalse;
	mResetHistory = false;

	slConstants.cameraNear = inputs.nearZ;
	slConstants.cameraFar = inputs.farZ;
	slConstants.cameraFOV = inputs.fovY;
	slConstants.cameraAspectRatio = inputs.aspectRatio;
	slConstants.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
	slConstants.motionVectorsInvalidValue = FLT_MIN;

	if (SL_FAILED(res, slSetConstants(slConstants, *frameToken, mViewport)))
	{
		std::cerr << "Failed to set DLSS constants. Result was: " << static_cast<int>(res) << std::endl;
		return;
	}

	sl::Resource depthResource(sl::ResourceType::eTex2d, inputs.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	sl::Resource mvecResource(sl::ResourceType::eTex2d, inputs.motionVectors, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	sl::Resource albedoResource(sl::ResourceType::eTex2d, inputs.albedo, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	sl::Resource normalResource(sl::ResourceType::eTex2d, inputs.normals, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	sl::Resource roughnessResource(sl::ResourceType::eTex2d, inputs.roughness, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	sl::Resource emissiveResource(sl::ResourceType::eTex2d, inputs.emissive, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	sl::Resource outputResource(sl::ResourceType::eTex2d, mOutputTexture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	sl::Resource inputColorResource(sl::ResourceType::eTex2d, inputs.inputColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	sl::Resource albedoSpecularResource(sl::ResourceType::eTex2d, inputs.specularAlbedo, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

	sl::Extent renderExtent{ 0, 0, inputs.renderWidth, inputs.renderHeight };
	sl::Extent outputExtent{ 0, 0, inputs.outputWidth, inputs.outputHeight };

	sl::ResourceTag tags[] = {
		sl::ResourceTag(&depthResource, sl::kBufferTypeDepth, sl::eValidUntilEvaluate, &renderExtent),
		sl::ResourceTag(&mvecResource, sl::kBufferTypeMotionVectors, sl::eValidUntilEvaluate, &renderExtent),
		sl::ResourceTag(&albedoResource, sl::kBufferTypeAlbedo, sl::eValidUntilEvaluate, &renderExtent),
		sl::ResourceTag(&normalResource, sl::kBufferTypeNormals, sl::eValidUntilEvaluate, &renderExtent),
		sl::ResourceTag(&roughnessResource, sl::kBufferTypeRoughness, sl::eValidUntilEvaluate, &renderExtent),
		sl::ResourceTag(&emissiveResource, sl::kBufferTypeEmissive, sl::eValidUntilEvaluate, &renderExtent),
		sl::ResourceTag(&outputResource, sl::kBufferTypeScalingOutputColor, sl::eValidUntilEvaluate, &outputExtent),
		sl::ResourceTag(&inputColorResource, sl::kBufferTypeScalingInputColor, sl::eValidUntilEvaluate, &renderExtent),
		sl::ResourceTag(&albedoSpecularResource, sl::kBufferTypeSpecularAlbedo, sl::eValidUntilEvaluate, &renderExtent)
	};

	if (SL_FAILED(res, slSetTagForFrame(*frameToken, mViewport, tags, _countof(tags), reinterpret_cast<sl::CommandBuffer*>(cmdList))))
	{
		std::cerr << "Failed to tag DLSS resources. Result was: " << static_cast<int>(res) << std::endl;
		return;
	}

	const sl::BaseStructure* evalInputs[] = { &mViewport };
	if (SL_FAILED(res, slEvaluateFeature(sl::kFeatureDLSS_RR, *frameToken, evalInputs, 1, reinterpret_cast<sl::CommandBuffer*>(cmdList))))
	{
		std::cerr << "Failed to evaluate DLSS frame. Result was: " << static_cast<int>(res) << std::endl;
	}
}

void StreamlineDLSS::RecordCameraHistory(const DirectX::XMMATRIX& view, const DirectX::XMMATRIX& proj)
{
	mPrevViewMatrix = view;
	mPrevProjMatrix = proj;
}

void StreamlineDLSS::Shutdown(DXGISwapChain& swapChain)
{
	if (mEnabled)
	{
		sl::DLSSDOptions offOptions = {};
		offOptions.mode = sl::DLSSMode::eOff;
		slDLSSDSetOptions(mViewport, offOptions);
		slFreeResources(sl::kFeatureDLSS_RR, mViewport);
		mEnabled = false;
		std::cout << "DLSS-RR resources freed." << std::endl;
	}

	mOutputTexture.Reset();

	// Upgraded swap chain proxy must be released before slShutdown()
	swapChain.Release();

	if (mStreamlineInitialized)
	{
		slShutdown();
		mStreamlineInitialized = false;
		std::cout << "Streamline shutdown completed." << std::endl;
	}
}
