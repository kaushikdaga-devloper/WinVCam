#include "WgcSource.h"

#include <windows.graphics.directx.direct3d11.interop.h>
#include <shobjidl.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <mutex>
#include <new>
#include <string>
#include <utility>

#include <winrt/Windows.Foundation.h>

namespace winrt_foundation = winrt::Windows::Foundation;
namespace winrt_graphics = winrt::Windows::Graphics;
namespace winrt_capture = winrt::Windows::Graphics::Capture;
namespace winrt_directx = winrt::Windows::Graphics::DirectX;
namespace winrt_direct3d11 = winrt::Windows::Graphics::DirectX::Direct3D11;

struct __declspec(uuid("A9B3D012-3DF2-4EE3-B8D1-8695F457D3C1"))
	IWinRtDxgiInterfaceAccess : IUnknown
{
	virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID riid, void** object) = 0;
};

struct WgcSource::State
{
	mutable std::mutex pixelsMutex;
	std::mutex captureMutex;
	Microsoft::WRL::ComPtr<ID3D11Device> device;
	Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> stagingTexture;
	winrt_direct3d11::IDirect3DDevice winrtDevice{ nullptr };
	winrt_capture::GraphicsCaptureItem item{ nullptr };
	winrt_capture::Direct3D11CaptureFramePool framePool{ nullptr };
	winrt_capture::GraphicsCaptureSession session{ nullptr };
	winrt_foundation::IAsyncOperation<winrt_capture::GraphicsCaptureItem> pickerOperation{ nullptr };
	winrt::event_token frameArrivedToken{};
	winrt_graphics::SizeInt32 frameSize{};
	std::wstring targetName;
	std::string error;
	std::vector<std::uint8_t> pixels;
	UINT width = 0;
	UINT height = 0;
	UINT stride = 0;
	std::uint64_t frameSequence = 0;
	std::atomic<float> cropLeft{ 0.0f };
	std::atomic<float> cropRight{ 0.0f };
	std::atomic<float> cropTop{ 0.0f };
	std::atomic<float> cropBottom{ 0.0f };
	std::atomic<bool> showCursor{ true };
	std::atomic<bool> active{ false };
	std::atomic<bool> selecting{ true };
	std::atomic<bool> stopping{ false };
	bool frameArrivedRegistered = false;
};

WgcSource::~WgcSource()
{
	Stop();
}

HRESULT WgcSource::CreateCaptureDevice(const std::shared_ptr<State>& state)
{
	const D3D_FEATURE_LEVEL featureLevels[] = {
		D3D_FEATURE_LEVEL_11_1,
		D3D_FEATURE_LEVEL_11_0,
		D3D_FEATURE_LEVEL_10_1,
		D3D_FEATURE_LEVEL_10_0
	};
	D3D_FEATURE_LEVEL selectedLevel{};
	auto hr = D3D11CreateDevice(
		nullptr,
		D3D_DRIVER_TYPE_HARDWARE,
		nullptr,
		D3D11_CREATE_DEVICE_BGRA_SUPPORT,
		featureLevels,
		static_cast<UINT>(std::size(featureLevels)),
		D3D11_SDK_VERSION,
		&state->device,
		&selectedLevel,
		&state->context);
	if (hr == E_INVALIDARG)
	{
		hr = D3D11CreateDevice(
			nullptr,
			D3D_DRIVER_TYPE_HARDWARE,
			nullptr,
			D3D11_CREATE_DEVICE_BGRA_SUPPORT,
			featureLevels + 1,
			static_cast<UINT>(std::size(featureLevels) - 1),
			D3D11_SDK_VERSION,
			&state->device,
			&selectedLevel,
			&state->context);
	}
	if (FAILED(hr))
		return hr;

	Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
	hr = state->device.As(&dxgiDevice);
	if (FAILED(hr))
		return hr;

	winrt::com_ptr<::IInspectable> inspectable;
	hr = CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), inspectable.put());
	if (FAILED(hr))
		return hr;
	state->winrtDevice = inspectable.as<winrt_direct3d11::IDirect3DDevice>();
	return S_OK;
}

HRESULT WgcSource::Select(HWND parentWindow)
{
	Stop();
	if (!parentWindow || !IsWindow(parentWindow))
		return E_INVALIDARG;
	if (!winrt_capture::GraphicsCaptureSession::IsSupported())
		return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);

	std::shared_ptr<State> state;
	try
	{
		state = std::make_shared<State>();
	}
	catch (std::bad_alloc const&)
	{
		return E_OUTOFMEMORY;
	}
	state->showCursor.store(_showCursor.load());
	state->cropLeft.store(_cropLeft.load());
	state->cropRight.store(_cropRight.load());
	state->cropTop.store(_cropTop.load());
	state->cropBottom.store(_cropBottom.load());
	state->frameSequence = _frameSequenceBase;

	auto hr = CreateCaptureDevice(state);
	if (FAILED(hr))
		return hr;

	try
	{
		winrt_capture::GraphicsCapturePicker picker;
		auto* pickerUnknown = reinterpret_cast<::IUnknown*>(winrt::get_abi(picker));
		Microsoft::WRL::ComPtr<IInitializeWithWindow> initializeWithWindow;
		hr = pickerUnknown->QueryInterface(IID_PPV_ARGS(&initializeWithWindow));
		if (FAILED(hr))
			return hr;
		hr = initializeWithWindow->Initialize(parentWindow);
		if (FAILED(hr))
			return hr;

		state->pickerOperation = picker.PickSingleItemAsync();
		_state = state;
		state->pickerOperation.Completed(
			[state](
				winrt_foundation::IAsyncOperation<winrt_capture::GraphicsCaptureItem> const& operation,
				winrt_foundation::AsyncStatus status)
			{
				if (state->stopping.load())
					return;
				if (status != winrt_foundation::AsyncStatus::Completed)
				{
					state->selecting.store(false);
					if (status == winrt_foundation::AsyncStatus::Error)
						WgcSource::SetStateError(state, "The screen or window picker failed.");
					else
						WgcSource::SetStateError(state, "Capture selection was cancelled.");
					return;
				}

				try
				{
					auto item = operation.GetResults();
					if (!item)
					{
						state->selecting.store(false);
						WgcSource::SetStateError(state, "No screen or window was selected.");
						return;
					}
					WgcSource::StartCapture(state, item);
				}
				catch (winrt::hresult_error const& error)
				{
					state->selecting.store(false);
					WgcSource::SetStateError(state, winrt::to_string(error.message()));
				}
			});
	}
	catch (winrt::hresult_error const& error)
	{
		state->selecting.store(false);
		SetStateError(state, winrt::to_string(error.message()));
		_state = state;
		return error.code();
	}
	return S_OK;
}

void WgcSource::Stop() noexcept
{
	auto state = std::move(_state);
	if (!state)
		return;
	state->stopping.store(true);
	state->selecting.store(false);
	try
	{
		if (state->pickerOperation)
			state->pickerOperation.Cancel();
	}
	catch (winrt::hresult_error const& error)
	{
		SetStateError(state, winrt::to_string(error.message()));
	}
	try
	{
		std::lock_guard lock(state->captureMutex);
		if (state->frameArrivedRegistered && state->framePool)
		{
			try
			{
				state->framePool.FrameArrived(state->frameArrivedToken);
			}
			catch (winrt::hresult_error const& error)
			{
				SetStateError(state, winrt::to_string(error.message()));
			}
			state->frameArrivedRegistered = false;
		}
		if (state->session)
		{
			try
			{
				state->session.Close();
			}
			catch (winrt::hresult_error const& error)
			{
				SetStateError(state, winrt::to_string(error.message()));
			}
		}
		if (state->framePool)
		{
			try
			{
				state->framePool.Close();
			}
			catch (winrt::hresult_error const& error)
			{
				SetStateError(state, winrt::to_string(error.message()));
			}
		}
	}
	catch (winrt::hresult_error const& error)
	{
		SetStateError(state, winrt::to_string(error.message()));
	}
	{
		std::lock_guard lock(state->pixelsMutex);
		_frameSequenceBase = std::max(_frameSequenceBase, state->frameSequence);
	}
}

bool WgcSource::CopyLatestFrameBgra(
	std::vector<std::uint8_t>& pixels,
	UINT& width,
	UINT& height,
	UINT& stride)
{
	auto state = _state;
	if (!state || !state->active.load())
		return false;
	std::lock_guard lock(state->pixelsMutex);
	if (!state->active.load() || state->pixels.empty())
		return false;
	pixels = state->pixels;
	width = state->width;
	height = state->height;
	stride = state->stride;
	return true;
}

bool WgcSource::IsActive() const noexcept
{
	return _state && _state->active.load();
}

std::uint64_t WgcSource::GetFrameSequence() const noexcept
{
	auto state = _state;
	if (!state)
		return 0;
	std::lock_guard lock(state->pixelsMutex);
	return state->frameSequence;
}

UINT WgcSource::GetWidth() const noexcept
{
	auto state = _state;
	if (!state)
		return 0;
	std::lock_guard lock(state->pixelsMutex);
	return state->width;
}

UINT WgcSource::GetHeight() const noexcept
{
	auto state = _state;
	if (!state)
		return 0;
	std::lock_guard lock(state->pixelsMutex);
	return state->height;
}

std::string WgcSource::GetLastError() const
{
	auto state = _state;
	if (!state)
		return {};
	std::lock_guard lock(state->pixelsMutex);
	return state->error;
}

void WgcSource::SetShowCursor(bool enabled) noexcept
{
	_showCursor.store(enabled);
	auto state = _state;
	if (!state)
		return;
	state->showCursor.store(enabled);
	try
	{
		std::lock_guard lock(state->captureMutex);
		if (state->session)
			state->session.IsCursorCaptureEnabled(enabled);
	}
	catch (winrt::hresult_error const& error)
	{
		SetStateError(state, winrt::to_string(error.message()));
	}
}

bool WgcSource::IsCursorCaptureEnabled() const noexcept
{
	return _showCursor.load();
}

void WgcSource::SetCrop(float left, float right, float top, float bottom) noexcept
{
	left = std::clamp(left, 0.0f, 45.0f);
	right = std::clamp(right, 0.0f, 45.0f);
	top = std::clamp(top, 0.0f, 45.0f);
	bottom = std::clamp(bottom, 0.0f, 45.0f);
	_cropLeft.store(left);
	_cropRight.store(right);
	_cropTop.store(top);
	_cropBottom.store(bottom);
	auto state = _state;
	if (!state)
		return;
	state->cropLeft.store(left);
	state->cropRight.store(right);
	state->cropTop.store(top);
	state->cropBottom.store(bottom);
}

bool WgcSource::IsSelecting() const noexcept
{
	return _state && _state->selecting.load();
}

std::wstring WgcSource::GetTargetName() const
{
	auto state = _state;
	if (!state)
		return {};
	std::lock_guard lock(state->pixelsMutex);
	return state->targetName;
}

HRESULT WgcSource::Start()
{
	return _state ? S_OK : HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
}

void WgcSource::StartCapture(
	const std::shared_ptr<State>& state,
	const winrt_capture::GraphicsCaptureItem& item)
{
	std::lock_guard captureLock(state->captureMutex);
	if (state->stopping.load())
		return;
	state->item = item;
	state->frameSize = item.Size();
	{
		std::lock_guard lock(state->pixelsMutex);
		const auto displayName = item.DisplayName();
		state->targetName = displayName.empty()
			? L"Selected capture target"
			: displayName.c_str();
		state->error.clear();
	}

	state->framePool = winrt_capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
		state->winrtDevice,
		winrt_directx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
		2,
		state->frameSize);
	state->session = state->framePool.CreateCaptureSession(item);
	state->session.IsCursorCaptureEnabled(state->showCursor.load());
	state->frameArrivedToken = state->framePool.FrameArrived(
		[state](
			winrt_capture::Direct3D11CaptureFramePool const& sender,
			winrt_foundation::IInspectable const&)
		{
			WgcSource::OnFrameArrived(state, sender);
		});
	state->frameArrivedRegistered = true;
	state->session.StartCapture();
	state->selecting.store(false);
}

void WgcSource::OnFrameArrived(
	const std::shared_ptr<State>& state,
	const winrt_capture::Direct3D11CaptureFramePool& sender)
{
	if (state->stopping.load())
		return;
	std::lock_guard captureLock(state->captureMutex);
	if (state->stopping.load())
		return;
	try
	{
		auto frame = sender.TryGetNextFrame();
		if (!frame)
			return;
		const auto contentSize = frame.ContentSize();
		auto surface = frame.Surface();
		auto access = surface.as<IWinRtDxgiInterfaceAccess>();
		Microsoft::WRL::ComPtr<ID3D11Texture2D> sourceTexture;
		auto hr = access->GetInterface(IID_PPV_ARGS(&sourceTexture));
		if (FAILED(hr))
		{
			SetStateError(state, "Could not access a captured Direct3D frame.");
			return;
		}

		D3D11_TEXTURE2D_DESC sourceDesc{};
		sourceTexture->GetDesc(&sourceDesc);
		const UINT sourceWidth = std::min<UINT>(
			sourceDesc.Width,
			static_cast<UINT>(std::max(0, contentSize.Width)));
		const UINT sourceHeight = std::min<UINT>(
			sourceDesc.Height,
			static_cast<UINT>(std::max(0, contentSize.Height)));
		if (sourceWidth == 0 || sourceHeight == 0 ||
			sourceWidth > 16384 || sourceHeight > 16384)
		{
			SetStateError(state, "The selected capture target has unsupported dimensions.");
			return;
		}

		const auto cropLeft = static_cast<UINT>(
			sourceWidth * state->cropLeft.load() / 100.0f);
		const auto cropRight = static_cast<UINT>(
			sourceWidth * state->cropRight.load() / 100.0f);
		const auto cropTop = static_cast<UINT>(
			sourceHeight * state->cropTop.load() / 100.0f);
		const auto cropBottom = static_cast<UINT>(
			sourceHeight * state->cropBottom.load() / 100.0f);
		const UINT outputWidth = std::max<UINT>(1, sourceWidth - cropLeft - cropRight);
		const UINT outputHeight = std::max<UINT>(1, sourceHeight - cropTop - cropBottom);
		const UINT outputStride = outputWidth * 4;
		std::vector<std::uint8_t> pixels(static_cast<size_t>(outputStride) * outputHeight);

		bool stagingSizeChanged = !state->stagingTexture;
		if (state->stagingTexture)
		{
			D3D11_TEXTURE2D_DESC stagingDesc{};
			state->stagingTexture->GetDesc(&stagingDesc);
			stagingSizeChanged = stagingDesc.Width != sourceDesc.Width ||
				stagingDesc.Height != sourceDesc.Height ||
				stagingDesc.Format != sourceDesc.Format;
		}
		if (stagingSizeChanged)
		{
			auto stagingDesc = sourceDesc;
			stagingDesc.Usage = D3D11_USAGE_STAGING;
			stagingDesc.BindFlags = 0;
			stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			stagingDesc.MiscFlags = 0;
			Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
			hr = state->device->CreateTexture2D(&stagingDesc, nullptr, &staging);
			if (FAILED(hr))
			{
				SetStateError(state, "Could not create a CPU-readable capture texture.");
				return;
			}
			state->stagingTexture = std::move(staging);
		}

		state->context->CopyResource(state->stagingTexture.Get(), sourceTexture.Get());
		D3D11_MAPPED_SUBRESOURCE mapped{};
		hr = state->context->Map(
			state->stagingTexture.Get(),
			0,
			D3D11_MAP_READ,
			0,
			&mapped);
		if (FAILED(hr))
		{
			SetStateError(state, "Could not read a captured screen or window frame.");
			return;
		}

		for (UINT row = 0; row < outputHeight; ++row)
		{
			const auto* input = static_cast<const std::uint8_t*>(mapped.pData) +
				static_cast<size_t>(row + cropTop) * mapped.RowPitch +
				static_cast<size_t>(cropLeft) * 4;
			auto* output = pixels.data() + static_cast<size_t>(row) * outputStride;
			std::memcpy(output, input, outputStride);
		}
		state->context->Unmap(state->stagingTexture.Get(), 0);

		const bool sizeChanged =
			contentSize.Width != state->frameSize.Width ||
			contentSize.Height != state->frameSize.Height;
		frame.Close();
		if (sizeChanged)
		{
			if (!state->stopping.load())
			{
				sender.Recreate(
					state->winrtDevice,
					winrt_directx::DirectXPixelFormat::B8G8R8A8UIntNormalized,
					2,
					contentSize);
				state->frameSize = contentSize;
			}
		}

		{
			std::lock_guard lock(state->pixelsMutex);
			state->pixels = std::move(pixels);
			state->width = outputWidth;
			state->height = outputHeight;
			state->stride = outputStride;
			++state->frameSequence;
			state->error.clear();
		}
		state->active.store(true);
	}
	catch (winrt::hresult_error const& error)
	{
		if (!state->stopping.load())
			SetStateError(state, winrt::to_string(error.message()));
	}
	catch (std::bad_alloc const&)
	{
		SetStateError(state, "Not enough memory to process a captured frame.");
	}
}

void WgcSource::SetStateError(const std::shared_ptr<State>& state, std::string error)
{
	std::lock_guard lock(state->pixelsMutex);
	state->error = std::move(error);
}
