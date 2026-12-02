#pragma once

#include "IVideoSource.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

class VideoFileSource final : public IVideoSource
{
public:
	VideoFileSource() = default;
	~VideoFileSource() override;
	VideoFileSource(VideoFileSource const&) = delete;
	VideoFileSource& operator=(VideoFileSource const&) = delete;

	HRESULT Load(const std::wstring& path);
	void Clear() noexcept;
	HRESULT Start() override;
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

	void SetLoop(bool enabled) noexcept;
	bool IsLooping() const noexcept;
	void SetPaused(bool paused) noexcept;
	bool IsPlaying() const noexcept;
	bool IsFinished() const noexcept;
	void Seek(double seconds);
	double GetPositionSeconds() const noexcept;
	double GetDurationSeconds() const noexcept;
	std::wstring GetPath() const;

private:
	enum class ScheduleResult
	{
		Ready,
		Stopped,
		SeekRequested
	};

	void DecodeWorker();
	ScheduleResult WaitForPresentation(
		double positionSeconds,
		bool& resetClock,
		std::chrono::steady_clock::time_point& wallStart,
		double& firstPositionSeconds);
	bool TakeSeek(double& seconds);
	bool HasPendingSeek() const;
	void PublishFrame(
		std::vector<std::uint8_t>&& pixels,
		UINT width,
		UINT height,
		UINT stride,
		double positionSeconds);
	void SetError(std::string message);

	mutable std::mutex _mutex;
	std::condition_variable _condition;
	std::thread _worker;
	std::wstring _path;
	std::string _pathUtf8;
	std::string _error;
	std::vector<std::uint8_t> _latestPixels;
	UINT _width = 0;
	UINT _height = 0;
	UINT _stride = 0;
	double _positionSeconds = 0.0;
	double _durationSeconds = 0.0;
	std::uint64_t _frameSequence = 0;
	double _seekSeconds = 0.0;
	bool _loaded = false;
	bool _seekPending = false;
	std::atomic<bool> _stopRequested{ false };
	std::atomic<bool> _playing{ false };
	std::atomic<bool> _loop{ true };
	std::atomic<bool> _active{ false };
	std::atomic<bool> _finished{ false };
	std::atomic<bool> _threadRunning{ false };
};
