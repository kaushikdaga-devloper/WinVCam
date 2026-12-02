#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <strsafe.h>
#include <d3d11.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mfvirtualcamera.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include "SharedFrameBuffer.h"
#include "resource.h"
#include "sources/ImageSource.h"
#include "sources/IVideoSource.h"
#include "sources/UrlStreamSource.h"
#include "sources/VideoFileSource.h"
#include "sources/WgcSource.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
	HWND window,
	UINT message,
	WPARAM wParam,
	LPARAM lParam);

namespace
{
	constexpr wchar_t WindowClassName[] = L"WinVCam.MainWindow";
	constexpr wchar_t WindowTitle[] = L"WinVCam";
	constexpr UINT TrayCallbackMessage = WM_APP + 1;
	constexpr UINT TrayIconId = 1;
	constexpr UINT MenuShowHide = 1001;
	constexpr UINT MenuToggleCamera = 1002;
	constexpr UINT MenuExit = 1003;
	constexpr int InitialClientWidth = 960;
	constexpr int InitialClientHeight = 600;
	constexpr auto FrameInterval = std::chrono::nanoseconds(1'000'000'000 / 30);
	constexpr wchar_t CameraSourceId[] = L"{3cad447d-f283-4af4-a3b2-6f5363309f52}";

	template<typename T>
	void ReleaseCom(T*& object) noexcept
	{
		if (object)
		{
			object->Release();
			object = nullptr;
		}
	}

	std::string ToUtf8(const std::wstring& value)
	{
		const int required = WideCharToMultiByte(
			CP_UTF8,
			WC_ERR_INVALID_CHARS,
			value.c_str(),
			-1,
			nullptr,
			0,
			nullptr,
			nullptr);
		if (required <= 1)
			return {};
		std::string result(static_cast<size_t>(required), '\0');
		if (WideCharToMultiByte(
			CP_UTF8,
			WC_ERR_INVALID_CHARS,
			value.c_str(),
			-1,
			result.data(),
			required,
			nullptr,
			nullptr) == 0)
			return {};
		result.resize(static_cast<size_t>(required - 1));
		return result;
	}

	void ActivateExistingInstance() noexcept
	{
		HWND window = nullptr;
		for (int attempt = 0; attempt < 20 && !window; ++attempt)
		{
			window = FindWindowW(WindowClassName, WindowTitle);
			if (!window)
				Sleep(50);
		}
		if (!window)
			return;

		ShowWindow(window, SW_RESTORE);
		BringWindowToTop(window);
		SetForegroundWindow(window);
		FlashWindow(window, TRUE);
	}

	class WinVCamApp
	{
	public:
		HRESULT Initialize(HINSTANCE instance, int showCommand)
		{
			_instance = instance;

			auto hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
			if (FAILED(hr))
				return hr;
			_comInitialized = true;

			hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
			if (FAILED(hr))
				return hr;
			_mfStarted = true;

			auto largeIcon = static_cast<HICON>(LoadImageW(
				_instance,
				MAKEINTRESOURCEW(IDI_VCAM_ICON),
				IMAGE_ICON,
				0,
				0,
				LR_DEFAULTSIZE));
			auto smallIcon = static_cast<HICON>(LoadImageW(
				_instance,
				MAKEINTRESOURCEW(IDI_VCAM_ICON),
				IMAGE_ICON,
				16,
				16,
				LR_DEFAULTCOLOR));
			_largeIcon = largeIcon;
			_smallIcon = smallIcon;
			if (!_largeIcon || !_smallIcon)
				return HRESULT_FROM_WIN32(GetLastError());

			WNDCLASSEXW windowClass{};
			windowClass.cbSize = sizeof(windowClass);
			windowClass.style = CS_HREDRAW | CS_VREDRAW;
			windowClass.lpfnWndProc = WindowProc;
			windowClass.hInstance = _instance;
			windowClass.hIcon = _largeIcon;
			windowClass.hIconSm = _smallIcon;
			windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
			windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
			windowClass.lpszClassName = WindowClassName;
			if (!RegisterClassExW(&windowClass))
				return HRESULT_FROM_WIN32(GetLastError());
			_classRegistered = true;

			RECT windowRect{ 0, 0, InitialClientWidth, InitialClientHeight };
			if (!AdjustWindowRect(&windowRect, WS_OVERLAPPEDWINDOW, FALSE))
				return HRESULT_FROM_WIN32(GetLastError());

			_window = CreateWindowExW(
				0,
				WindowClassName,
				WindowTitle,
				WS_OVERLAPPEDWINDOW,
				CW_USEDEFAULT,
				CW_USEDEFAULT,
				windowRect.right - windowRect.left,
				windowRect.bottom - windowRect.top,
				nullptr,
				nullptr,
				_instance,
				this);
			if (!_window)
				return HRESULT_FROM_WIN32(GetLastError());

			SendMessageW(_window, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(_largeIcon));
			SendMessageW(_window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(_smallIcon));

			hr = CreateD3DDevice();
			if (FAILED(hr))
				return hr;
			hr = CreateCompositorTexture();
			if (FAILED(hr))
				return hr;

			IMGUI_CHECKVERSION();
			ImGui::CreateContext();
			_imguiContextCreated = true;
			ImGui::GetIO().IniFilename = nullptr;
			ImGui::StyleColorsDark();
			ImGui::GetStyle().WindowRounding = 5.0f;
			ImGui::GetStyle().FrameRounding = 4.0f;
			if (!ImGui_ImplWin32_Init(_window))
				return E_FAIL;
			_imguiWin32Initialized = true;
			if (!ImGui_ImplDX11_Init(_d3dDevice, _d3dContext))
				return E_FAIL;
			_imguiDx11Initialized = true;

			hr = AddTrayIcon();
			if (FAILED(hr))
				return hr;

			ShowWindow(_window, showCommand);
			UpdateWindow(_window);
			return S_OK;
		}

		int Run()
		{
			auto nextFrame = std::chrono::steady_clock::now();
			bool running = true;
			while (running)
			{
				MSG message{};
				while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
				{
					if (message.message == WM_QUIT)
					{
						running = false;
						break;
					}
					TranslateMessage(&message);
					DispatchMessageW(&message);
				}
				if (!running)
					break;

				const bool windowVisible = _window && IsWindowVisible(_window);
				if (!windowVisible && !_live)
				{
					WaitMessage();
					nextFrame = std::chrono::steady_clock::now();
					continue;
				}

				auto now = std::chrono::steady_clock::now();
				if (now >= nextFrame)
				{
					UpdateCompositor();
					if (windowVisible)
						RenderFrame();
					nextFrame = now + FrameInterval;
				}
				else
				{
					auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(nextFrame - now).count();
					auto waitMs = static_cast<DWORD>(std::max<std::int64_t>(1, remaining));
					MsgWaitForMultipleObjectsEx(0, nullptr, waitMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
				}
			}
			return 0;
		}

		void Shutdown() noexcept
		{
			if (_activeSource)
				_activeSource->Stop();
			_urlSource.Stop();
			_wgcSource.Stop();
			_videoSource.Stop();
			_imageSource.Stop();
			StopCamera(false);
			if (_mfStarted)
			{
				MFShutdown();
				_mfStarted = false;
			}
			if (_trayInstalled)
			{
				NOTIFYICONDATAW data{};
				data.cbSize = sizeof(data);
				data.hWnd = _window;
				data.uID = TrayIconId;
				Shell_NotifyIconW(NIM_DELETE, &data);
				_trayInstalled = false;
			}

			if (_imguiDx11Initialized)
				ImGui_ImplDX11_Shutdown();
			if (_imguiWin32Initialized)
				ImGui_ImplWin32_Shutdown();
			if (_imguiContextCreated)
				ImGui::DestroyContext();
			_imguiDx11Initialized = false;
			_imguiWin32Initialized = false;
			_imguiContextCreated = false;

			ReleaseCom(_compositorView);
			ReleaseCom(_compositorTexture);
			ReleaseCom(_renderTargetView);
			ReleaseCom(_swapChain);
			ReleaseCom(_d3dContext);
			ReleaseCom(_d3dDevice);

			if (_window && IsWindow(_window))
				DestroyWindow(_window);
			_window = nullptr;
			if (_classRegistered)
			{
				UnregisterClassW(WindowClassName, _instance);
				_classRegistered = false;
			}
			if (_largeIcon)
				DestroyIcon(_largeIcon);
			if (_smallIcon)
				DestroyIcon(_smallIcon);
			_largeIcon = nullptr;
			_smallIcon = nullptr;

			if (_comInitialized)
			{
				CoUninitialize();
				_comInitialized = false;
			}
		}

	private:
		static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
		{
			WinVCamApp* app = reinterpret_cast<WinVCamApp*>(GetWindowLongPtrW(window, GWLP_USERDATA));
			if (message == WM_NCCREATE)
			{
				auto create = reinterpret_cast<CREATESTRUCTW*>(lParam);
				app = static_cast<WinVCamApp*>(create->lpCreateParams);
				app->_window = window;
				SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
			}

			if (app && app->_imguiWin32Initialized &&
				ImGui_ImplWin32_WndProcHandler(window, message, wParam, lParam))
				return 1;

			if (app)
				return app->HandleMessage(message, wParam, lParam);
			return DefWindowProcW(window, message, wParam, lParam);
		}

		LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam)
		{
			switch (message)
			{
			case WM_SIZE:
				if (wParam != SIZE_MINIMIZED)
				{
					auto width = LOWORD(lParam);
					auto height = HIWORD(lParam);
					if (width && height && _swapChain)
					{
						auto hr = ResizeSwapChain(width, height);
						if (FAILED(hr))
							SetError("Resize window", hr);
					}
				}
				else
				{
					ShowWindow(_window, SW_HIDE);
				}
				return 0;
			case WM_CLOSE:
				if (_closeToTray)
					ShowWindow(_window, SW_HIDE);
				else
					PostQuitMessage(0);
				return 0;
			case WM_COMMAND:
				HandleMenuCommand(LOWORD(wParam));
				return 0;
			case TrayCallbackMessage:
				HandleTrayCallback(lParam);
				return 0;
			case WM_DESTROY:
				PostQuitMessage(0);
				return 0;
			default:
				return DefWindowProcW(_window, message, wParam, lParam);
			}
		}

		HRESULT CreateD3DDevice()
		{
			DXGI_SWAP_CHAIN_DESC swapDesc{};
			swapDesc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			swapDesc.SampleDesc.Count = 1;
			swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			swapDesc.BufferCount = 2;
			swapDesc.OutputWindow = _window;
			swapDesc.Windowed = TRUE;
			swapDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

			const D3D_FEATURE_LEVEL levels[] = {
				D3D_FEATURE_LEVEL_11_1,
				D3D_FEATURE_LEVEL_11_0,
				D3D_FEATURE_LEVEL_10_1,
				D3D_FEATURE_LEVEL_10_0
			};
			D3D_FEATURE_LEVEL selectedLevel{};
			auto hr = D3D11CreateDeviceAndSwapChain(
				nullptr,
				D3D_DRIVER_TYPE_HARDWARE,
				nullptr,
				D3D11_CREATE_DEVICE_BGRA_SUPPORT,
				levels,
				static_cast<UINT>(std::size(levels)),
				D3D11_SDK_VERSION,
				&swapDesc,
				&_swapChain,
				&_d3dDevice,
				&selectedLevel,
				&_d3dContext);
			if (hr == E_INVALIDARG)
			{
				hr = D3D11CreateDeviceAndSwapChain(
					nullptr,
					D3D_DRIVER_TYPE_HARDWARE,
					nullptr,
					D3D11_CREATE_DEVICE_BGRA_SUPPORT,
					levels + 1,
					static_cast<UINT>(std::size(levels) - 1),
					D3D11_SDK_VERSION,
					&swapDesc,
					&_swapChain,
					&_d3dDevice,
					&selectedLevel,
					&_d3dContext);
			}
			if (FAILED(hr))
				return hr;
			return CreateRenderTarget();
		}

		HRESULT CreateRenderTarget()
		{
			ID3D11Texture2D* backBuffer = nullptr;
			auto hr = _swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
			if (SUCCEEDED(hr))
				hr = _d3dDevice->CreateRenderTargetView(backBuffer, nullptr, &_renderTargetView);
			ReleaseCom(backBuffer);
			return hr;
		}

		HRESULT ResizeSwapChain(UINT width, UINT height)
		{
			ReleaseCom(_renderTargetView);
			auto hr = _swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
			if (FAILED(hr))
				return hr;
			return CreateRenderTarget();
		}

		std::pair<UINT, UINT> CurrentResolution() const noexcept
		{
			return _resolutionIndex == 0
				? std::pair<UINT, UINT>{ 1280, 720 }
				: std::pair<UINT, UINT>{ 1920, 1080 };
		}

		HRESULT CreateCompositorTexture()
		{
			if (!_d3dDevice)
				return E_UNEXPECTED;

			auto [width, height] = CurrentResolution();
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = width;
			desc.Height = height;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

			ID3D11Texture2D* texture = nullptr;
			auto hr = _d3dDevice->CreateTexture2D(&desc, nullptr, &texture);
			if (FAILED(hr))
				return hr;

			ID3D11ShaderResourceView* view = nullptr;
			hr = _d3dDevice->CreateShaderResourceView(texture, nullptr, &view);
			if (FAILED(hr))
			{
				ReleaseCom(texture);
				return hr;
			}

			ReleaseCom(_compositorView);
			ReleaseCom(_compositorTexture);
			_compositorTexture = texture;
			_compositorView = view;
			_compositorWidth = width;
			_compositorHeight = height;
			_pixels.resize(static_cast<size_t>(width) * height * 4);
			_blankRow.resize(static_cast<size_t>(width) * 4);
			for (size_t offset = 0; offset < _blankRow.size(); offset += 4)
			{
				_blankRow[offset] = 0;
				_blankRow[offset + 1] = 0;
				_blankRow[offset + 2] = 0;
				_blankRow[offset + 3] = 255;
			}
			_patternRows.resize(static_cast<size_t>(width) * 3 * 4);
			_compositorDirty = true;
			return S_OK;
		}

		void UpdateCompositor()
		{
			if (!_compositorTexture || !_d3dContext)
				return;

			const bool sourceActive = _activeSource && _activeSource->IsActive();
			const auto sourceSequence = sourceActive
				? _activeSource->GetFrameSequence()
				: 0;
			const bool needsUpdate = _compositorDirty ||
				!_hasCompositorFrame ||
				!sourceActive ||
				_activeSource != _lastRenderedSource ||
				sourceSequence != _lastRenderedSequence;
			if (needsUpdate)
			{
				const bool copiedSource = CopyScaledSource();
				if (!copiedSource)
					GenerateTestPattern();

				_d3dContext->UpdateSubresource(
					_compositorTexture,
					0,
					nullptr,
					_pixels.data(),
					_compositorWidth * 4,
					0);
				_compositorDirty = false;
				_hasCompositorFrame = true;
				_lastRenderedSource = copiedSource ? _activeSource : nullptr;
				_lastRenderedSequence = copiedSource ? sourceSequence : 0;
				_frameNeedsPublish = true;
			}

			if (_live)
			{
				HRESULT hr = S_OK;
				if (_frameNeedsPublish)
				{
					hr = _frameBuffer.WriteFrame(
						_pixels.data(),
						static_cast<LONG>(_compositorWidth),
						static_cast<LONG>(_compositorHeight),
						static_cast<LONG>(_compositorWidth * 4));
					if (SUCCEEDED(hr))
						_frameNeedsPublish = false;
					else
						SetError("Write shared camera frame", hr);
				}
				else
				{
					hr = _frameBuffer.Heartbeat();
					if (FAILED(hr))
					{
						_frameNeedsPublish = true;
						SetError("Update shared camera heartbeat", hr);
					}
				}
			}
		}

		bool CopyScaledSource()
		{
			if (!_activeSource || !_activeSource->IsActive())
				return false;

			auto& source = _sourcePixels;
			UINT sourceWidth = 0;
			UINT sourceHeight = 0;
			UINT sourceStride = 0;
			if (!_activeSource->CopyLatestFrameBgra(
				source,
				sourceWidth,
				sourceHeight,
				sourceStride) ||
				sourceWidth == 0 ||
				sourceHeight == 0 ||
				sourceStride < static_cast<std::size_t>(sourceWidth) * 4 ||
				source.size() < static_cast<std::size_t>(sourceStride) * sourceHeight)
				return false;

			if (!_mirrorFlip &&
				sourceWidth == _compositorWidth &&
				sourceHeight == _compositorHeight)
			{
				const auto rowBytes = static_cast<size_t>(_compositorWidth) * 4;
				for (UINT row = 0; row < _compositorHeight; ++row)
				{
					std::memcpy(
						_pixels.data() + static_cast<size_t>(row) * rowBytes,
						source.data() + static_cast<size_t>(row) * sourceStride,
						rowBytes);
				}
				return true;
			}

			double cropLeft = 0.0;
			double cropTop = 0.0;
			double cropWidth = sourceWidth;
			double cropHeight = sourceHeight;
			double destinationWidth = _compositorWidth;
			double destinationHeight = _compositorHeight;
			double destinationLeft = 0.0;
			double destinationTop = 0.0;

			if (_fitSource)
			{
				const double scale = std::min(
					static_cast<double>(_compositorWidth) / sourceWidth,
					static_cast<double>(_compositorHeight) / sourceHeight);
				destinationWidth = sourceWidth * scale;
				destinationHeight = sourceHeight * scale;
				destinationLeft = (_compositorWidth - destinationWidth) * 0.5;
				destinationTop = (_compositorHeight - destinationHeight) * 0.5;
			}
			else
			{
				const double sourceAspect = static_cast<double>(sourceWidth) / sourceHeight;
				const double outputAspect = static_cast<double>(_compositorWidth) / _compositorHeight;
				if (sourceAspect > outputAspect)
				{
					cropWidth = sourceHeight * outputAspect;
					cropLeft = (sourceWidth - cropWidth) * 0.5;
				}
				else
				{
					cropHeight = sourceWidth / outputAspect;
					cropTop = (sourceHeight - cropHeight) * 0.5;
				}
			}

			const auto firstX = static_cast<UINT>(std::max(0.0, std::ceil(destinationLeft)));
			const auto firstY = static_cast<UINT>(std::max(0.0, std::ceil(destinationTop)));
			const auto lastX = static_cast<UINT>(std::min<double>(
				_compositorWidth,
				std::ceil(destinationLeft + destinationWidth)));
			const auto lastY = static_cast<UINT>(std::min<double>(
				_compositorHeight,
				std::ceil(destinationTop + destinationHeight)));

			if (firstX != 0 || lastX != _compositorWidth ||
				firstY != 0 || lastY != _compositorHeight)
			{
				const auto rowBytes = static_cast<size_t>(_compositorWidth) * 4;
				for (UINT row = 0; row < _compositorHeight; ++row)
				{
					std::memcpy(
						_pixels.data() + static_cast<size_t>(row) * rowBytes,
						_blankRow.data(),
						rowBytes);
				}
			}

			constexpr std::int64_t FixedPointScale = 1ll << 16;
			const auto cropLeftFixed = static_cast<std::int64_t>(cropLeft * FixedPointScale);
			const auto cropTopFixed = static_cast<std::int64_t>(cropTop * FixedPointScale);
			const auto sourceStepX = static_cast<std::int64_t>(
				cropWidth * FixedPointScale / destinationWidth);
			const auto sourceStepY = static_cast<std::int64_t>(
				cropHeight * FixedPointScale / destinationHeight);
			const auto sourceMaxX = static_cast<std::int64_t>(sourceWidth - 1) * FixedPointScale;
			const auto sourceMaxY = static_cast<std::int64_t>(sourceHeight - 1) * FixedPointScale;

			for (UINT y = firstY; y < lastY; ++y)
			{
				auto sourceYFixed = cropTopFixed + static_cast<std::int64_t>(
					(static_cast<double>(y) + 0.5 - destinationTop) * sourceStepY);
				sourceYFixed = std::clamp(sourceYFixed, std::int64_t{ 0 }, sourceMaxY);
				const auto sourceY = static_cast<UINT>(sourceYFixed / FixedPointScale);
				auto sourceXFixed = cropLeftFixed + static_cast<std::int64_t>(
					(static_cast<double>(firstX) + 0.5 - destinationLeft) * sourceStepX);
				for (UINT x = firstX; x < lastX; ++x)
				{
					sourceXFixed = std::clamp(sourceXFixed, std::int64_t{ 0 }, sourceMaxX);
					auto sourceX = static_cast<UINT>(sourceXFixed / FixedPointScale);
					if (_mirrorFlip)
						sourceX = sourceWidth - sourceX - 1;
					const auto* input = source.data() +
						static_cast<size_t>(sourceY) * sourceStride +
						static_cast<size_t>(sourceX) * 4;
					auto* output = _pixels.data() +
						(static_cast<size_t>(y) * _compositorWidth + x) * 4;
					std::memcpy(output, input, 4);
					sourceXFixed += sourceStepX;
				}
			}
			return true;
		}

		void GenerateTestPattern()
		{
			_scrollOffset %= _compositorWidth;
			static constexpr BYTE bars[7][3] = {
				{ 235, 235, 235 },
				{ 0, 210, 235 },
				{ 220, 210, 0 },
				{ 0, 200, 0 },
				{ 220, 0, 210 },
				{ 0, 0, 235 },
				{ 210, 0, 0 }
			};
			const auto pulse = static_cast<BYTE>(160.0f + 95.0f *
				(0.5f + 0.5f * std::sin(static_cast<float>(_frameNumber) * 0.12f)));
			const int indicatorX = static_cast<int>(_compositorWidth) - 42;
			const int indicatorY = 42;
			const int radiusSquared = 16 * 16;
			const UINT rowStride = _compositorWidth * 4;
			const float tones[] = { 1.0f, 0.48f, 0.16f };
			for (size_t toneIndex = 0; toneIndex < std::size(tones); ++toneIndex)
			{
				for (UINT x = 0; x < _compositorWidth; ++x)
				{
					const UINT sourceX = _mirrorFlip ? _compositorWidth - x - 1 : x;
					const UINT shiftedX = sourceX + _scrollOffset;
					const UINT movingX = shiftedX >= _compositorWidth
						? shiftedX - _compositorWidth
						: shiftedX;
					const UINT bar = std::min<UINT>(6, movingX * 7 / _compositorWidth);
					auto* pixel = _patternRows.data() +
						(static_cast<size_t>(toneIndex) * _compositorWidth + x) * 4;
					pixel[0] = static_cast<BYTE>(bars[bar][0] * tones[toneIndex]);
					pixel[1] = static_cast<BYTE>(bars[bar][1] * tones[toneIndex]);
					pixel[2] = static_cast<BYTE>(bars[bar][2] * tones[toneIndex]);
					pixel[3] = 255;
				}
			}
			for (UINT y = 0; y < _compositorHeight; ++y)
			{
				const UINT toneIndex = y < _compositorHeight * 0.70f
					? 0
					: (y < _compositorHeight * 0.78f ? 1 : 2);
				auto* outputRow = _pixels.data() + static_cast<size_t>(y) * rowStride;
				std::memcpy(
					outputRow,
					_patternRows.data() + static_cast<size_t>(toneIndex) * rowStride,
					rowStride);

				const int dy = static_cast<int>(y) - indicatorY;
				const int remainingRadius = radiusSquared - dy * dy;
				if (remainingRadius < 0)
					continue;
				const int horizontalRadius = static_cast<int>(std::sqrt(
					static_cast<float>(remainingRadius)));
				const int firstX = std::max(0, indicatorX - horizontalRadius);
				const int lastX = std::min(
					static_cast<int>(_compositorWidth) - 1,
					indicatorX + horizontalRadius);
				for (int x = firstX; x <= lastX; ++x)
				{
					auto* pixel = outputRow + static_cast<size_t>(x) * 4;
					pixel[0] = 38;
					pixel[1] = _live ? pulse : 175;
					pixel[2] = _live ? 70 : 235;
				}
			}
			_scrollOffset = (_scrollOffset + 4) % _compositorWidth;
			++_frameNumber;
		}

		void RenderFrame()
		{
			if (!_d3dContext || !_renderTargetView)
				return;

			ImGui_ImplDX11_NewFrame();
			ImGui_ImplWin32_NewFrame();
			ImGui::NewFrame();
			BuildUi();
			ImGui::Render();

			const float clearColor[] = { 0.035f, 0.045f, 0.065f, 1.0f };
			_d3dContext->OMSetRenderTargets(1, &_renderTargetView, nullptr);
			_d3dContext->ClearRenderTargetView(_renderTargetView, clearColor);
			ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
			_swapChain->Present(1, 0);
		}

		void BuildUi()
		{
			auto& io = ImGui::GetIO();
			ImGui::SetNextWindowPos(ImVec2(0, 0));
			ImGui::SetNextWindowSize(io.DisplaySize);
			ImGui::Begin(
				"WinVCam",
				nullptr,
				ImGuiWindowFlags_NoDecoration |
				ImGuiWindowFlags_NoMove |
				ImGuiWindowFlags_NoResize |
				ImGuiWindowFlags_NoSavedSettings);

			ImGui::TextColored(
				_live ? ImVec4(0.25f, 0.92f, 0.62f, 1.0f) : ImVec4(0.95f, 0.58f, 0.35f, 1.0f),
				_live ? "LIVE" : "OFFLINE");
			ImGui::SameLine();
			if (ImGui::Button(_live ? "Stop Virtual Camera" : "Start Virtual Camera"))
				ToggleCamera();
			ImGui::SameLine();
			ImGui::SetNextItemWidth(125.0f);
			const char* resolutions[] = { "720p30", "1080p30" };
			int selectedResolution = _resolutionIndex;
			if (ImGui::Combo("Resolution", &selectedResolution, resolutions, 2))
				ChangeResolution(selectedResolution);
			ImGui::SameLine();
			if (ImGui::Button(_fitSource ? "Fit" : "Fill"))
			{
				_fitSource = !_fitSource;
				_compositorDirty = true;
			}
			ImGui::SameLine();
			if (ImGui::Checkbox("Mirror Flip", &_mirrorFlip))
				_compositorDirty = true;
			ImGui::SameLine();
			if (ImGui::Button("Minimize to Tray"))
				ShowWindow(_window, SW_HIDE);
			ImGui::SameLine();
			ImGui::Checkbox("X minimizes to tray", &_closeToTray);
			const auto statusError = CurrentError();
			if (!statusError.empty())
				ImGui::TextColored(ImVec4(1.0f, 0.38f, 0.35f, 1.0f), "%s", statusError.c_str());

			auto available = ImGui::GetContentRegionAvail();
			const float tabsHeight = 155.0f;
			const float previewHeight = std::max(80.0f, available.y - tabsHeight);
			ImGui::BeginChild("PreviewStage", ImVec2(0, previewHeight));
			DrawPreview();
			ImGui::EndChild();

			if (ImGui::BeginTabBar("Sources"))
			{
				if (ImGui::BeginTabItem("Photo"))
				{
					if (ImGui::Button("Browse Photo"))
						ChoosePhoto();
					ImGui::SameLine();
					if (ImGui::Button("Clear / Return to Test Pattern"))
						ClearPhoto();

					const auto& photoPath = _imageSource.GetPath();
					if (!photoPath.empty())
					{
						const auto pathUtf8 = ToUtf8(photoPath);
						ImGui::TextWrapped("Loaded: %s", pathUtf8.c_str());
						ImGui::Text(
							"Dimensions: %u x %u",
							_imageSource.GetWidth(),
							_imageSource.GetHeight());
					}
					else
						ImGui::TextDisabled("No photo loaded.");
					ImGui::EndTabItem();
				}
				if (ImGui::BeginTabItem("Video (Loop)"))
				{
					if (ImGui::Button("Browse Video"))
						ChooseVideo();
					ImGui::SameLine();
					const auto videoPath = _videoSource.GetPath();
					const bool hasVideo = !videoPath.empty();
					if (hasVideo)
					{
						if (ImGui::Button(_videoSource.IsPlaying() ? "Pause" : "Play"))
						{
							if (_videoSource.IsPlaying())
								_videoSource.SetPaused(true);
							else
							{
								const auto hr = _videoSource.Start();
								if (FAILED(hr))
									SetError("Start video playback", hr);
								else
									_activeSource = &_videoSource;
							}
						}
						ImGui::SameLine();
						bool looping = _videoSource.IsLooping();
						if (ImGui::Checkbox("Loop", &looping))
						{
							_videoSource.SetLoop(looping);
							if (looping && _videoSource.IsFinished())
							{
								const auto hr = _videoSource.Start();
								if (FAILED(hr))
									SetError("Restart video playback", hr);
							}
						}
						ImGui::SameLine();
						if (ImGui::Button("Clear"))
							ClearVideo();

						const auto pathUtf8 = ToUtf8(videoPath);
						ImGui::TextWrapped("Loaded: %s", pathUtf8.c_str());
						ImGui::Text(
							"Dimensions: %u x %u",
							_videoSource.GetWidth(),
							_videoSource.GetHeight());
						const double duration = _videoSource.GetDurationSeconds();
						if (duration > 0.0)
						{
							float position = static_cast<float>(
								std::clamp(_videoSource.GetPositionSeconds(), 0.0, duration));
							ImGui::SetNextItemWidth(-1.0f);
							if (ImGui::SliderFloat(
								"##VideoScrubber",
								&position,
								0.0f,
								static_cast<float>(duration),
								""))
								_videoSource.Seek(position);
							const auto timestamp = FormatTimestamp(position) +
								" / " + FormatTimestamp(duration);
							ImGui::Text("%s", timestamp.c_str());
						}
						else
							ImGui::TextDisabled("Preparing video...");
					}
					else
					{
						ImGui::SameLine();
						ImGui::TextDisabled("No video loaded.");
					}
					ImGui::EndTabItem();
				}
				if (ImGui::BeginTabItem("Screen / Window"))
				{
					if (ImGui::Button("Select Screen or Window"))
						SelectCaptureTarget();

					const auto targetName = ToUtf8(_wgcSource.GetTargetName());
					if (!targetName.empty())
						ImGui::TextWrapped("Capturing: %s", targetName.c_str());
					else if (_wgcSource.IsSelecting())
						ImGui::TextDisabled("Waiting for a screen or window selection...");
					else
						ImGui::TextDisabled("No screen or window selected.");

					bool showCursor = _wgcSource.IsCursorCaptureEnabled();
					if (ImGui::Checkbox("Show Cursor", &showCursor))
						_wgcSource.SetShowCursor(showCursor);
					ImGui::SameLine();
					if (ImGui::Button("Stop Capture"))
					{
						_wgcSource.Stop();
						if (_activeSource == &_wgcSource)
							_activeSource = nullptr;
						_error.clear();
					}

					const float sliderWidth = std::max(
						120.0f,
						(ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f);
					ImGui::SetNextItemWidth(sliderWidth);
					if (ImGui::SliderFloat("Crop Left (%)", &_cropLeft, 0.0f, 45.0f, "%.0f%%"))
					{
						_wgcSource.SetCrop(_cropLeft, _cropRight, _cropTop, _cropBottom);
						_compositorDirty = true;
					}
					ImGui::SameLine();
					ImGui::SetNextItemWidth(sliderWidth);
					if (ImGui::SliderFloat("Crop Right (%)", &_cropRight, 0.0f, 45.0f, "%.0f%%"))
					{
						_wgcSource.SetCrop(_cropLeft, _cropRight, _cropTop, _cropBottom);
						_compositorDirty = true;
					}
					ImGui::SetNextItemWidth(sliderWidth);
					if (ImGui::SliderFloat("Crop Top (%)", &_cropTop, 0.0f, 45.0f, "%.0f%%"))
					{
						_wgcSource.SetCrop(_cropLeft, _cropRight, _cropTop, _cropBottom);
						_compositorDirty = true;
					}
					ImGui::SameLine();
					ImGui::SetNextItemWidth(sliderWidth);
					if (ImGui::SliderFloat("Crop Bottom (%)", &_cropBottom, 0.0f, 45.0f, "%.0f%%"))
					{
						_wgcSource.SetCrop(_cropLeft, _cropRight, _cropTop, _cropBottom);
						_compositorDirty = true;
					}
					ImGui::EndTabItem();
				}
				if (ImGui::BeginTabItem("Media Link"))
				{
					ImGui::SetNextItemWidth(-1.0f);
					ImGui::InputTextWithHint(
						"##MediaLinkUrl",
						"Enter a media URL",
						_urlInput.data(),
						_urlInput.size());
					if (ImGui::Button("Play Link"))
						PlayUrl();
					ImGui::SameLine();
					ImGui::Checkbox("Loop / Auto-Reconnect", &_urlLoop);
					_urlSource.SetLoop(_urlLoop);
					ImGui::SameLine();
					if (ImGui::Button("Stop Link"))
					{
						_urlSource.Stop();
						if (_activeSource == &_urlSource)
							_activeSource = nullptr;
						_error.clear();
					}
					const auto linkStatus = _urlSource.GetStatus();
					ImGui::Text(
						"%s%s",
						_urlSource.IsResolving() ? "Loading: " : "Status: ",
						linkStatus.c_str());
					ImGui::EndTabItem();
				}
				ImGui::EndTabBar();
			}
			ImGui::End();
		}

		void DrawPreview()
		{
			if (!_compositorView)
			{
				ImGui::TextDisabled("Preview is not available.");
				return;
			}

			const ImVec2 area = ImGui::GetContentRegionAvail();
			const float aspect = static_cast<float>(_compositorWidth) / _compositorHeight;
			ImVec2 imageSize = area;
			ImVec2 uv0(0.0f, 0.0f);
			ImVec2 uv1(1.0f, 1.0f);
			if (area.x / std::max(area.y, 1.0f) > aspect)
				imageSize.x = area.y * aspect;
			else
				imageSize.y = area.x / aspect;

			const ImVec2 start = ImGui::GetCursorScreenPos();
			const ImVec2 offset((area.x - imageSize.x) * 0.5f, (area.y - imageSize.y) * 0.5f);
			ImGui::SetCursorScreenPos(ImVec2(start.x + offset.x, start.y + offset.y));
			const auto textureId = reinterpret_cast<ImTextureID>(_compositorView);
			ImGui::Image(textureId, imageSize, uv0, uv1);
		}

		bool OpenMediaFile(const wchar_t* title, const wchar_t* filter, std::wstring& path)
		{
			std::array<wchar_t, 32768> selectedPath{};
			OPENFILENAMEW dialog{};
			dialog.lStructSize = sizeof(dialog);
			dialog.hwndOwner = _window;
			dialog.lpstrFilter = filter;
			dialog.lpstrFile = selectedPath.data();
			dialog.nMaxFile = static_cast<DWORD>(selectedPath.size());
			dialog.lpstrTitle = title;
			dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
			if (GetOpenFileNameW(&dialog))
			{
				path.assign(selectedPath.data());
				return true;
			}

			const DWORD error = CommDlgExtendedError();
			if (error != 0)
				SetError("Open media file dialog", HRESULT_FROM_WIN32(error));
			return false;
		}

		void ChoosePhoto()
		{
			static constexpr wchar_t filter[] =
				L"Image files (*.png;*.jpg;*.jpeg;*.bmp;*.webp)\0"
				L"*.png;*.jpg;*.jpeg;*.bmp;*.webp\0"
				L"All files (*.*)\0*.*\0\0";
			std::wstring path;
			if (!OpenMediaFile(L"Choose a photo", filter, path))
				return;

			_videoSource.Stop();
			_urlSource.Stop();
			_wgcSource.Stop();
			_activeSource = nullptr;
			_error.clear();
			const auto hr = _imageSource.Load(path);
			if (FAILED(hr))
			{
				_error = _imageSource.GetLastError();
				if (_error.empty())
					SetError("Load photo", hr);
				return;
			}
			_activeSource = &_imageSource;
		}

		void ChooseVideo()
		{
			static constexpr wchar_t filter[] =
				L"Video files (*.mp4;*.mkv;*.mov;*.avi;*.webm)\0"
				L"*.mp4;*.mkv;*.mov;*.avi;*.webm\0"
				L"All files (*.*)\0*.*\0\0";
			std::wstring path;
			if (!OpenMediaFile(L"Choose a video", filter, path))
				return;

			_imageSource.Stop();
			_urlSource.Stop();
			_wgcSource.Stop();
			_activeSource = nullptr;
			_error.clear();
			auto hr = _videoSource.Load(path);
			if (FAILED(hr))
			{
				_error = _videoSource.GetLastError();
				if (_error.empty())
					SetError("Load video", hr);
				return;
			}
			hr = _videoSource.Start();
			if (FAILED(hr))
			{
				_error = _videoSource.GetLastError();
				if (_error.empty())
					SetError("Start video playback", hr);
				return;
			}
			_activeSource = &_videoSource;
		}

		void ClearPhoto()
		{
			_imageSource.Clear();
			if (_activeSource == &_imageSource)
				_activeSource = nullptr;
			_error.clear();
		}

		void ClearVideo()
		{
			_videoSource.Clear();
			if (_activeSource == &_videoSource)
				_activeSource = nullptr;
			_error.clear();
		}

		void SelectCaptureTarget()
		{
			_videoSource.Stop();
			_imageSource.Stop();
			_urlSource.Stop();
			_wgcSource.Stop();
			_activeSource = nullptr;
			_error.clear();
			const auto hr = _wgcSource.Select(_window);
			if (FAILED(hr))
			{
				SetError("Select screen or window", hr);
				return;
			}
			_activeSource = &_wgcSource;
		}

		void PlayUrl()
		{
			_videoSource.Stop();
			_imageSource.Stop();
			_wgcSource.Stop();
			_urlSource.Stop();
			_activeSource = nullptr;
			_error.clear();
			_urlSource.SetLoop(_urlLoop);
			const auto hr = _urlSource.Play(_urlInput.data());
			if (FAILED(hr))
			{
				_error = _urlSource.GetLastError();
				if (_error.empty())
					SetError("Play media link", hr);
				return;
			}
			_activeSource = &_urlSource;
		}

		std::string CurrentError() const
		{
			if (!_error.empty())
				return _error;
			if (_activeSource == &_videoSource)
				return _videoSource.GetLastError();
			if (_activeSource == &_imageSource)
				return _imageSource.GetLastError();
			if (_activeSource == &_wgcSource)
				return _wgcSource.GetLastError();
			if (_activeSource == &_urlSource)
				return _urlSource.GetLastError();
			return {};
		}

		static std::string FormatTimestamp(double seconds)
		{
			const auto totalSeconds = static_cast<unsigned long long>(
				std::max(0.0, std::floor(seconds)));
			char timestamp[32]{};
			std::snprintf(
				timestamp,
				sizeof(timestamp),
				"%02llu:%02llu",
				totalSeconds / 60,
				totalSeconds % 60);
			return timestamp;
		}

		void ChangeResolution(int resolutionIndex)
		{
			const int previous = _resolutionIndex;
			_resolutionIndex = resolutionIndex;
			auto hr = CreateCompositorTexture();
			if (FAILED(hr))
			{
				_resolutionIndex = previous;
				SetError("Change resolution", hr);
				return;
			}
			_error.clear();
		}

		void ToggleCamera()
		{
			if (_live)
				StopCamera(true);
			else
				StartCamera();
		}

		void StartCamera()
		{
			_error.clear();
			auto hr = _frameBuffer.Create();
			if (FAILED(hr))
			{
				SetError("Open shared frame buffer", hr);
				return;
			}

			IMFVirtualCamera* camera = nullptr;
			hr = MFCreateVirtualCamera(
				MFVirtualCameraType_SoftwareCameraSource,
				MFVirtualCameraLifetime_Session,
				MFVirtualCameraAccess_CurrentUser,
				L"WinVCam",
				CameraSourceId,
				nullptr,
				0,
				&camera);
			if (FAILED(hr))
			{
				_frameBuffer.Close();
				SetError("Create virtual camera", hr);
				return;
			}

			hr = camera->Start(nullptr);
			if (FAILED(hr))
			{
				camera->Shutdown();
				camera->Release();
				_frameBuffer.Close();
				SetError("Start virtual camera", hr);
				return;
			}

			_camera = camera;
			_live = true;
			_frameNeedsPublish = true;
			UpdateTrayIcon();
		}

		void StopCamera(bool reportFailure)
		{
			HRESULT result = S_OK;
			_frameBuffer.MarkInactive();
			if (_camera)
			{
				result = _camera->Stop();
				auto shutdownResult = _camera->Shutdown();
				if (SUCCEEDED(result) && FAILED(shutdownResult))
					result = shutdownResult;
				_camera->Release();
				_camera = nullptr;
			}
			_frameBuffer.Close();
			_live = false;
			if (reportFailure && FAILED(result))
				SetError("Stop virtual camera", result);
			if (_trayInstalled)
				UpdateTrayIcon();
		}

		void SetError(const char* operation, HRESULT hr)
		{
			char message[256]{};
			StringCchPrintfA(
				message,
				std::size(message),
				"%s failed (0x%08X)",
				operation,
				static_cast<unsigned int>(hr));
			_error = message;
		}

		HRESULT AddTrayIcon()
		{
			NOTIFYICONDATAW data{};
			data.cbSize = sizeof(data);
			data.hWnd = _window;
			data.uID = TrayIconId;
			data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
			data.uCallbackMessage = TrayCallbackMessage;
			data.hIcon = _smallIcon;
			StringCchCopyW(data.szTip, std::size(data.szTip), L"WinVCam - OFFLINE");
			if (!Shell_NotifyIconW(NIM_ADD, &data))
				return HRESULT_FROM_WIN32(GetLastError());

			data.uVersion = NOTIFYICON_VERSION_4;
			Shell_NotifyIconW(NIM_SETVERSION, &data);
			_trayInstalled = true;
			return S_OK;
		}

		void UpdateTrayIcon()
		{
			if (!_trayInstalled)
				return;
			NOTIFYICONDATAW data{};
			data.cbSize = sizeof(data);
			data.hWnd = _window;
			data.uID = TrayIconId;
			data.uFlags = NIF_ICON | NIF_TIP;
			data.hIcon = _smallIcon;
			StringCchCopyW(
				data.szTip,
				std::size(data.szTip),
				_live ? L"WinVCam - LIVE" : L"WinVCam - OFFLINE");
			if (!Shell_NotifyIconW(NIM_MODIFY, &data))
				SetError("Update system tray icon", HRESULT_FROM_WIN32(GetLastError()));
		}

		void ShowTrayMenu()
		{
			HMENU menu = CreatePopupMenu();
			if (!menu)
			{
				SetError("Create tray menu", HRESULT_FROM_WIN32(GetLastError()));
				return;
			}

			AppendMenuW(menu, MF_STRING, MenuShowHide, IsWindowVisible(_window) ? L"Hide" : L"Show");
			AppendMenuW(menu, MF_STRING, MenuToggleCamera, _live ? L"Stop Virtual Camera" : L"Start Virtual Camera");
			AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
			AppendMenuW(menu, MF_STRING, MenuExit, L"Exit");

			POINT cursor{};
			GetCursorPos(&cursor);
			SetForegroundWindow(_window);
			const auto command = TrackPopupMenu(
				menu,
				TPM_RETURNCMD | TPM_RIGHTBUTTON,
				cursor.x,
				cursor.y,
				0,
				_window,
				nullptr);
			DestroyMenu(menu);
			if (command)
				HandleMenuCommand(command);
		}

		void HandleTrayCallback(LPARAM event)
		{
			const auto code = LOWORD(event);
			if (code == WM_RBUTTONUP || code == WM_CONTEXTMENU)
				ShowTrayMenu();
			else if (code == WM_LBUTTONDBLCLK || code == NIN_SELECT)
				ShowOrHideWindow();
		}

		void HandleMenuCommand(UINT command)
		{
			switch (command)
			{
			case MenuShowHide:
				ShowOrHideWindow();
				break;
			case MenuToggleCamera:
				ToggleCamera();
				break;
			case MenuExit:
				PostQuitMessage(0);
				break;
			}
		}

		void ShowOrHideWindow()
		{
			if (IsWindowVisible(_window))
			{
				ShowWindow(_window, SW_HIDE);
				return;
			}
			ShowWindow(_window, SW_RESTORE);
			SetForegroundWindow(_window);
		}

		HINSTANCE _instance = nullptr;
		HWND _window = nullptr;
		HICON _largeIcon = nullptr;
		HICON _smallIcon = nullptr;
		ID3D11Device* _d3dDevice = nullptr;
		ID3D11DeviceContext* _d3dContext = nullptr;
		IDXGISwapChain* _swapChain = nullptr;
		ID3D11RenderTargetView* _renderTargetView = nullptr;
		ID3D11Texture2D* _compositorTexture = nullptr;
		ID3D11ShaderResourceView* _compositorView = nullptr;
		IMFVirtualCamera* _camera = nullptr;
		winvcam::SharedFrameBuffer _frameBuffer;
		ImageSource _imageSource;
		VideoFileSource _videoSource;
		WgcSource _wgcSource;
		UrlStreamSource _urlSource;
		IVideoSource* _activeSource = nullptr;
		std::vector<BYTE> _pixels;
		std::vector<BYTE> _blankRow;
		std::vector<std::uint8_t> _sourcePixels;
		std::vector<BYTE> _patternRows;
		std::array<char, 2048> _urlInput{};
		std::string _error;
		UINT _compositorWidth = 0;
		UINT _compositorHeight = 0;
		UINT _scrollOffset = 0;
		UINT _frameNumber = 0;
		int _resolutionIndex = 0;
		float _cropLeft = 0.0f;
		float _cropRight = 0.0f;
		float _cropTop = 0.0f;
		float _cropBottom = 0.0f;
		bool _urlLoop = true;
		bool _fitSource = true;
		bool _mirrorFlip = false;
		bool _live = false;
		bool _closeToTray = false;
		bool _compositorDirty = true;
		bool _hasCompositorFrame = false;
		bool _frameNeedsPublish = true;
		IVideoSource* _lastRenderedSource = nullptr;
		std::uint64_t _lastRenderedSequence = 0;
		bool _trayInstalled = false;
		bool _classRegistered = false;
		bool _comInitialized = false;
		bool _mfStarted = false;
		bool _imguiContextCreated = false;
		bool _imguiWin32Initialized = false;
		bool _imguiDx11Initialized = false;
	};
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand)
{
	HANDLE instanceMutex = CreateMutexW(
		nullptr,
		FALSE,
		L"Local\\WinVCam_SingleInstance");
	if (!instanceMutex)
	{
		MessageBoxW(
			nullptr,
			L"WinVCam could not create its single-instance guard.",
			L"WinVCam",
			MB_OK | MB_ICONERROR);
		return 1;
	}
	if (GetLastError() == ERROR_ALREADY_EXISTS)
	{
		ActivateExistingInstance();
		CloseHandle(instanceMutex);
		return 0;
	}

	WinVCamApp app;
	auto hr = app.Initialize(instance, showCommand);
	if (FAILED(hr))
	{
		wchar_t message[256]{};
		StringCchPrintfW(message, std::size(message), L"WinVCam could not start (0x%08X).",
			static_cast<unsigned int>(hr));
		MessageBoxW(nullptr, message, L"WinVCam", MB_OK | MB_ICONERROR);
		app.Shutdown();
		CloseHandle(instanceMutex);
		return static_cast<int>(hr);
	}

	const auto result = app.Run();
	app.Shutdown();
	CloseHandle(instanceMutex);
	return result;
}
