#pragma once

#include "IVideoSource.h"

#include <winrt/Windows.Graphics.Capture.h>

#include <atomic>
#include <memory>

class WgcSource final : public IVideoSource
{
public:
	WgcSource() = default;
	~WgcSource() override;
	WgcSource(WgcSource const&) = delete;
	WgcSource& operator=(WgcSource const&) = delete;

	HRESULT Select(HWND parentWindow);
	void Stop() noexcept override;
	bool CopyLatestFrameBgra(
		std::vector<std::uint8_t>& pixels,
		UINT& width,
		UINT& height,
		UINT& stride) override;
	bool IsActive() const noexcept override;
	std::uint64_t GetFrameSequence() const noexcept override;
	UINT GetWidth() const noexcept override;
	UINT GetHeight() const noexcept override;
	std::string GetLastError() const override;

	void SetShowCursor(bool enabled) noexcept;
	bool IsCursorCaptureEnabled() const noexcept;
	void SetCrop(float left, float right, float top, float bottom) noexcept;
	bool IsSelecting() const noexcept;
	std::wstring GetTargetName() const;

	HRESULT Start() override;

private:
	struct State;
	static HRESULT CreateCaptureDevice(const std::shared_ptr<State>& state);
	static void StartCapture(
		const std::shared_ptr<State>& state,
		const winrt::Windows::Graphics::Capture::GraphicsCaptureItem& item);
	static void OnFrameArrived(
		const std::shared_ptr<State>& state,
		const winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool& sender);
	static void SetStateError(const std::shared_ptr<State>& state, std::string error);

	std::shared_ptr<State> _state;
	std::atomic<bool> _showCursor{ true };
	std::atomic<float> _cropLeft{ 0.0f };
	std::atomic<float> _cropRight{ 0.0f };
	std::atomic<float> _cropTop{ 0.0f };
	std::atomic<float> _cropBottom{ 0.0f };
	std::uint64_t _frameSequenceBase = 0;
};
