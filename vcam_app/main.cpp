#include <windows.h>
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

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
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

				auto now = std::chrono::steady_clock::now();
				if (now >= nextFrame)
				{
					UpdateCompositor();
					RenderFrame();
					nextFrame += FrameInterval;
					if (nextFrame < now)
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
			StopCamera(false);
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

			if (_mfStarted)
			{
				MFShutdown();
				_mfStarted = false;
			}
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
				ShowWindow(_window, SW_HIDE);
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
			return S_OK;
		}

		void UpdateCompositor()
		{
			if (!_compositorTexture || !_d3dContext)
				return;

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
			for (UINT y = 0; y < _compositorHeight; ++y)
			{
				const float tone = y < _compositorHeight * 0.70f
					? 1.0f
					: (y < _compositorHeight * 0.78f ? 0.48f : 0.16f);
				for (UINT x = 0; x < _compositorWidth; ++x)
				{
					const UINT sourceX = _mirrorFlip ? _compositorWidth - x - 1 : x;
					const UINT movingX = (sourceX + _scrollOffset) % _compositorWidth;
					const UINT bar = std::min<UINT>(6, movingX * 7 / _compositorWidth);
					auto* pixel = _pixels.data() +
						(static_cast<size_t>(y) * _compositorWidth + x) * 4;
					pixel[0] = static_cast<BYTE>(bars[bar][0] * tone);
					pixel[1] = static_cast<BYTE>(bars[bar][1] * tone);
					pixel[2] = static_cast<BYTE>(bars[bar][2] * tone);
					pixel[3] = 255;

					const int dx = static_cast<int>(x) - indicatorX;
					const int dy = static_cast<int>(y) - indicatorY;
					if (dx * dx + dy * dy <= radiusSquared)
					{
						pixel[0] = 38;
						pixel[1] = _live ? pulse : 175;
						pixel[2] = _live ? 70 : 235;
					}
				}
			}
			_scrollOffset = (_scrollOffset + 4) % _compositorWidth;
			++_frameNumber;

			const UINT stride = _compositorWidth * 4;
			_d3dContext->UpdateSubresource(
				_compositorTexture,
				0,
				nullptr,
				_pixels.data(),
				stride,
				0);

			if (_live)
			{
				auto hr = _frameBuffer.WriteFrame(
					_pixels.data(),
					static_cast<LONG>(_compositorWidth),
					static_cast<LONG>(_compositorHeight),
					static_cast<LONG>(stride));
				if (FAILED(hr))
					SetError("Write shared camera frame", hr);
			}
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
			if (ImGui::Button(_fitPreview ? "Fit" : "Fill"))
				_fitPreview = !_fitPreview;
			ImGui::SameLine();
			ImGui::Checkbox("Mirror Flip", &_mirrorFlip);
			if (!_error.empty())
			{
				ImGui::SameLine();
				ImGui::TextColored(ImVec4(1.0f, 0.38f, 0.35f, 1.0f), "%s", _error.c_str());
			}

			auto available = ImGui::GetContentRegionAvail();
			const float tabsHeight = 105.0f;
			const float previewHeight = std::max(80.0f, available.y - tabsHeight);
			ImGui::BeginChild("PreviewStage", ImVec2(0, previewHeight));
			DrawPreview();
			ImGui::EndChild();

			if (ImGui::BeginTabBar("Sources"))
			{
				if (ImGui::BeginTabItem("Photo"))
				{
					ImGui::TextDisabled("Photo input controls will be connected in Stage 3.");
					ImGui::EndTabItem();
				}
				if (ImGui::BeginTabItem("Video (Loop)"))
				{
					ImGui::TextDisabled("Looping video input controls will be connected in Stage 3.");
					ImGui::EndTabItem();
				}
				if (ImGui::BeginTabItem("Screen / Window"))
				{
					ImGui::TextDisabled("Screen and window capture controls will be connected in Stage 4.");
					ImGui::EndTabItem();
				}
				if (ImGui::BeginTabItem("Media Link"))
				{
					ImGui::TextDisabled("Media URL controls will be connected in Stage 3.");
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
			if (_fitPreview)
			{
				if (area.x / std::max(area.y, 1.0f) > aspect)
					imageSize.x = area.y * aspect;
				else
					imageSize.y = area.x / aspect;
			}
			else
			{
				const float areaAspect = area.x / std::max(area.y, 1.0f);
				if (areaAspect > aspect)
				{
					const float crop = (1.0f - aspect / areaAspect) * 0.5f;
					uv0.y = crop;
					uv1.y = 1.0f - crop;
				}
				else
				{
					const float crop = (1.0f - areaAspect / aspect) * 0.5f;
					uv0.x = crop;
					uv1.x = 1.0f - crop;
				}
			}

			const ImVec2 start = ImGui::GetCursorScreenPos();
			const ImVec2 offset((area.x - imageSize.x) * 0.5f, (area.y - imageSize.y) * 0.5f);
			ImGui::SetCursorScreenPos(ImVec2(start.x + offset.x, start.y + offset.y));
			const auto textureId = reinterpret_cast<ImTextureID>(_compositorView);
			ImGui::Image(textureId, imageSize, uv0, uv1);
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
			UpdateTrayIcon();
		}

		void StopCamera(bool reportFailure)
		{
			HRESULT result = S_OK;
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
				DestroyWindow(_window);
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
		std::vector<BYTE> _pixels;
		std::string _error;
		UINT _compositorWidth = 0;
		UINT _compositorHeight = 0;
		UINT _scrollOffset = 0;
		UINT _frameNumber = 0;
		int _resolutionIndex = 0;
		bool _fitPreview = true;
		bool _mirrorFlip = false;
		bool _live = false;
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
	WinVCamApp app;
	auto hr = app.Initialize(instance, showCommand);
	if (FAILED(hr))
	{
		wchar_t message[256]{};
		StringCchPrintfW(message, std::size(message), L"WinVCam could not start (0x%08X).",
			static_cast<unsigned int>(hr));
		MessageBoxW(nullptr, message, L"WinVCam", MB_OK | MB_ICONERROR);
		app.Shutdown();
		return static_cast<int>(hr);
	}

	const auto result = app.Run();
	app.Shutdown();
	return result;
}
