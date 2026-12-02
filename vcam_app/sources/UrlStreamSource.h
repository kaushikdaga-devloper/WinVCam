#pragma once

#include "IVideoSource.h"
#include "VideoFileSource.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

class UrlStreamSource final : public IVideoSource
{
public:
	UrlStreamSource() = default;
	~UrlStreamSource() override;
	UrlStreamSource(UrlStreamSource const&) = delete;
	UrlStreamSource& operator=(UrlStreamSource const&) = delete;

	HRESULT Play(const std::string& urlUtf8);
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
	bool IsResolving() const noexcept;
	std::string GetStatus() const;

private:
	void ResolveWorker(std::wstring url);
	HRESULT RunYtDlp(
		const std::wstring& executable,
		const std::wstring& url,
		std::wstring& mediaUrl,
		std::string& error);
	static bool IsDirectMediaUrl(const std::wstring& url);
	static std::wstring FindYtDlp();
	void SetStatus(std::string status);
	void SetError(std::string error);
	bool WaitForStop(std::chrono::milliseconds duration);

	VideoFileSource _video;
	mutable std::mutex _mutex;
	std::condition_variable _condition;
	std::thread _worker;
	std::wstring _url;
	std::string _error;
	std::string _status = "No link playing.";
	HANDLE _process = nullptr;
	HANDLE _job = nullptr;
	std::atomic<bool> _stopRequested{ false };
	std::atomic<bool> _loop{ true };
	std::atomic<bool> _resolving{ false };
};
