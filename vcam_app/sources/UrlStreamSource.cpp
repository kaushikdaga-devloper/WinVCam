#include "UrlStreamSource.h"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <string>
#include <system_error>
#include <vector>

namespace
{
	constexpr size_t MaxToolOutputBytes = 2 * 1024 * 1024;
	constexpr wchar_t YtDlpFormat[] =
		L"best[height<=1080][ext=mp4]/best[height<=1080]/best";

	class UniqueHandle
	{
	public:
		explicit UniqueHandle(HANDLE value = nullptr) noexcept : _value(value) {}
		~UniqueHandle()
		{
			if (_value && _value != INVALID_HANDLE_VALUE)
				CloseHandle(_value);
		}
		UniqueHandle(UniqueHandle const&) = delete;
		UniqueHandle& operator=(UniqueHandle const&) = delete;
		HANDLE Get() const noexcept { return _value; }
		HANDLE Release() noexcept
		{
			const auto value = _value;
			_value = nullptr;
			return value;
		}

	private:
		HANDLE _value;
	};

	std::wstring QuoteArgument(const std::wstring& argument)
	{
		std::wstring quoted = L"\"";
		size_t backslashes = 0;
		for (const wchar_t character : argument)
		{
			if (character == L'\\')
			{
				++backslashes;
				continue;
			}
			if (character == L'"')
			{
				quoted.append(backslashes * 2 + 1, L'\\');
				quoted.push_back(character);
				backslashes = 0;
				continue;
			}
			quoted.append(backslashes, L'\\');
			backslashes = 0;
			quoted.push_back(character);
		}
		quoted.append(backslashes * 2, L'\\');
		quoted.push_back(L'"');
		return quoted;
	}

	std::wstring FromUtf8(const std::string& value)
	{
		const int required = MultiByteToWideChar(
			CP_UTF8,
			MB_ERR_INVALID_CHARS,
			value.data(),
			static_cast<int>(value.size()),
			nullptr,
			0);
		if (required <= 0)
			return {};
		std::wstring result(static_cast<size_t>(required), L'\0');
		if (MultiByteToWideChar(
			CP_UTF8,
			MB_ERR_INVALID_CHARS,
			value.data(),
			static_cast<int>(value.size()),
			result.data(),
			required) == 0)
			return {};
		return result;
	}

	std::string TrimOutput(std::string value)
	{
		const auto first = value.find_first_not_of(" \t\r\n");
		if (first == std::string::npos)
			return {};
		const auto last = value.find_last_not_of(" \t\r\n");
		return value.substr(first, last - first + 1);
	}

	bool HasMultipleOutputLines(const std::string& value)
	{
		const auto firstLineEnd = value.find_first_of("\r\n");
		if (firstLineEnd == std::string::npos)
			return false;
		return value.find_first_not_of(" \t\r\n", firstLineEnd) != std::string::npos;
	}
}

UrlStreamSource::~UrlStreamSource()
{
	Stop();
}

HRESULT UrlStreamSource::Play(const std::string& urlUtf8)
{
	Stop();
	if (urlUtf8.empty() || urlUtf8.size() > 8192)
	{
		SetError("Enter a valid media URL.");
		return E_INVALIDARG;
	}

	auto url = FromUtf8(urlUtf8);
	if (url.empty())
	{
		SetError("The media URL is not valid UTF-8.");
		return HRESULT_FROM_WIN32(ERROR_NO_UNICODE_TRANSLATION);
	}

	{
		std::lock_guard lock(_mutex);
		_url = url;
		_error.clear();
		_status = IsDirectMediaUrl(url) ? "Connecting to media stream..." : "Resolving media link...";
	}
	_stopRequested.store(false);
	_resolving.store(true);
	try
	{
		_worker = std::thread(&UrlStreamSource::ResolveWorker, this, std::move(url));
	}
	catch (std::system_error const&)
	{
		_resolving.store(false);
		SetError("Could not start the media-link worker thread.");
		return E_FAIL;
	}
	return S_OK;
}

void UrlStreamSource::Clear() noexcept
{
	Stop();
	std::lock_guard lock(_mutex);
	_url.clear();
	_error.clear();
	_status = "No link playing.";
}

HRESULT UrlStreamSource::Start()
{
	return _video.Start();
}

void UrlStreamSource::Stop() noexcept
{
	_stopRequested.store(true);
	_condition.notify_all();
	{
		std::lock_guard lock(_mutex);
		if (_job)
			TerminateJobObject(_job, ERROR_CANCELLED);
		else if (_process)
			TerminateProcess(_process, ERROR_CANCELLED);
	}
	if (_worker.joinable() && _worker.get_id() != std::this_thread::get_id())
		_worker.join();
	_video.Stop();
	_resolving.store(false);
	_stopRequested.store(false);
	{
		std::lock_guard lock(_mutex);
		_process = nullptr;
		_error.clear();
		_status = _url.empty() ? "No link playing." : "Stopped.";
	}
}

bool UrlStreamSource::CopyLatestFrameBgra(
	std::vector<std::uint8_t>& pixels,
	UINT& width,
	UINT& height,
	UINT& stride)
{
	return _video.CopyLatestFrameBgra(pixels, width, height, stride);
}

bool UrlStreamSource::IsActive() const noexcept
{
	return _video.IsActive();
}

std::uint64_t UrlStreamSource::GetFrameSequence() const noexcept
{
	return _video.GetFrameSequence();
}

UINT UrlStreamSource::GetWidth() const noexcept
{
	return _video.GetWidth();
}

UINT UrlStreamSource::GetHeight() const noexcept
{
	return _video.GetHeight();
}

std::string UrlStreamSource::GetLastError() const
{
	{
		std::lock_guard lock(_mutex);
		if (!_error.empty())
			return _error;
	}
	return _video.GetLastError();
}

void UrlStreamSource::SetLoop(bool enabled) noexcept
{
	_loop.store(enabled);
}

bool UrlStreamSource::IsLooping() const noexcept
{
	return _loop.load();
}

void UrlStreamSource::SetPaused(bool paused) noexcept
{
	_video.SetPaused(paused);
}

bool UrlStreamSource::IsPlaying() const noexcept
{
	return _video.IsPlaying();
}

bool UrlStreamSource::IsResolving() const noexcept
{
	return _resolving.load();
}

std::string UrlStreamSource::GetStatus() const
{
	std::lock_guard lock(_mutex);
	return _status;
}

void UrlStreamSource::ResolveWorker(std::wstring url)
{
	const bool directUrl = IsDirectMediaUrl(url);
	const std::wstring ytDlp = directUrl ? std::wstring{} : FindYtDlp();
	if (!directUrl && ytDlp.empty())
	{
		_resolving.store(false);
		SetError("yt-dlp.exe is missing. Place it next to WinVCam.exe or in assets\\yt-dlp.exe.");
		return;
	}

	while (!_stopRequested.load())
	{
		std::wstring mediaUrl;
		if (directUrl)
			mediaUrl = url;
		else
		{
			_resolving.store(true);
			SetStatus("Resolving media link...");
			std::string error;
			const auto hr = RunYtDlp(ytDlp, url, mediaUrl, error);
			if (FAILED(hr))
			{
				if (_stopRequested.load())
					break;
				_resolving.store(false);
				SetError(error.empty() ? "yt-dlp.exe could not resolve this media link." : std::move(error));
				if (!_loop.load() || WaitForStop(std::chrono::seconds(2)))
					break;
				continue;
			}
		}

		if (_stopRequested.load())
			break;
		_resolving.store(true);
		SetStatus("Opening media stream...");
		_video.SetLoop(false);
		auto hr = _video.Load(mediaUrl);
		if (SUCCEEDED(hr))
			hr = _video.Start();
		if (FAILED(hr))
		{
			if (_stopRequested.load())
				break;
			const auto error = _video.GetLastError();
			_resolving.store(false);
			SetError(error.empty() ? "Could not open the resolved media stream." : error);
			if (!_loop.load() || WaitForStop(std::chrono::seconds(2)))
				break;
			continue;
		}

		_resolving.store(false);
		SetStatus("Playing.");
		while (!_stopRequested.load() && !_video.IsFinished())
			if (WaitForStop(std::chrono::milliseconds(200)))
				return;

		if (_stopRequested.load())
			break;
		if (!_loop.load())
		{
			SetStatus("Playback ended.");
			return;
		}

		_resolving.store(false);
		SetStatus("Reconnecting...");
		if (WaitForStop(std::chrono::seconds(1)))
			return;
	}
	_resolving.store(false);
}

HRESULT UrlStreamSource::RunYtDlp(
	const std::wstring& executable,
	const std::wstring& url,
	std::wstring& mediaUrl,
	std::string& error)
{
	SECURITY_ATTRIBUTES security{};
	security.nLength = sizeof(security);
	security.bInheritHandle = TRUE;
	HANDLE readPipeRaw = nullptr;
	HANDLE writePipeRaw = nullptr;
	if (!CreatePipe(&readPipeRaw, &writePipeRaw, &security, 0))
	{
		error = "Could not create the yt-dlp output pipe.";
		return HRESULT_FROM_WIN32(::GetLastError());
	}
	UniqueHandle readPipe(readPipeRaw);
	UniqueHandle writePipe(writePipeRaw);
	if (!SetHandleInformation(readPipe.Get(), HANDLE_FLAG_INHERIT, 0))
	{
		error = "Could not configure the yt-dlp output pipe.";
		return HRESULT_FROM_WIN32(::GetLastError());
	}

	UniqueHandle nullInput(CreateFileW(
		L"NUL",
		GENERIC_READ,
		FILE_SHARE_READ | FILE_SHARE_WRITE,
		&security,
		OPEN_EXISTING,
		FILE_ATTRIBUTE_NORMAL,
		nullptr));
	if (nullInput.Get() == INVALID_HANDLE_VALUE)
	{
		error = "Could not prepare hidden yt-dlp input.";
		return HRESULT_FROM_WIN32(::GetLastError());
	}

	UniqueHandle job(CreateJobObjectW(nullptr, nullptr));
	if (!job.Get())
	{
		error = "Could not create a yt-dlp process job.";
		return HRESULT_FROM_WIN32(::GetLastError());
	}
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION jobInfo{};
	jobInfo.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!SetInformationJobObject(
		job.Get(),
		JobObjectExtendedLimitInformation,
		&jobInfo,
		sizeof(jobInfo)))
	{
		error = "Could not configure yt-dlp process cleanup.";
		return HRESULT_FROM_WIN32(::GetLastError());
	}

	STARTUPINFOW startup{};
	startup.cb = sizeof(startup);
	startup.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
	startup.wShowWindow = SW_HIDE;
	startup.hStdInput = nullInput.Get();
	startup.hStdOutput = writePipe.Get();
	startup.hStdError = writePipe.Get();
	PROCESS_INFORMATION processInfo{};

	std::wstring commandLine =
		QuoteArgument(executable) +
		L" -g -f " + QuoteArgument(YtDlpFormat) +
		L" --no-warnings --no-playlist -- " + QuoteArgument(url);
	std::vector<wchar_t> mutableCommandLine(commandLine.begin(), commandLine.end());
	mutableCommandLine.push_back(L'\0');
	if (!CreateProcessW(
		executable.c_str(),
		mutableCommandLine.data(),
		nullptr,
		nullptr,
		TRUE,
		CREATE_NO_WINDOW | CREATE_SUSPENDED,
		nullptr,
		nullptr,
		&startup,
		&processInfo))
	{
		error = "Could not start yt-dlp.exe.";
		return HRESULT_FROM_WIN32(::GetLastError());
	}
	UniqueHandle process(processInfo.hProcess);
	UniqueHandle processThread(processInfo.hThread);
	CloseHandle(writePipe.Release());
	if (!AssignProcessToJobObject(job.Get(), process.Get()))
	{
		const DWORD assignmentError = ::GetLastError();
		error = "Could not attach yt-dlp.exe to its cleanup job.";
		TerminateProcess(process.Get(), ERROR_ACCESS_DENIED);
		WaitForSingleObject(process.Get(), INFINITE);
		return HRESULT_FROM_WIN32(assignmentError);
	}

	bool cancelled = false;
	{
		std::lock_guard lock(_mutex);
		if (_stopRequested.load())
		{
			TerminateJobObject(job.Get(), ERROR_CANCELLED);
			cancelled = true;
		}
		else
		{
			_process = process.Get();
			_job = job.Get();
		}
	}
	if (cancelled)
	{
		WaitForSingleObject(process.Get(), INFINITE);
		return HRESULT_FROM_WIN32(ERROR_CANCELLED);
	}

	if (ResumeThread(processThread.Get()) == static_cast<DWORD>(-1))
	{
		const DWORD resumeError = ::GetLastError();
		TerminateJobObject(job.Get(), ERROR_CANCELLED);
		WaitForSingleObject(process.Get(), INFINITE);
		{
			std::lock_guard lock(_mutex);
			_process = nullptr;
			_job = nullptr;
		}
		error = "Could not resume yt-dlp.exe.";
		return HRESULT_FROM_WIN32(resumeError);
	}

	std::string output;
	char buffer[4096]{};
	HRESULT pipeResult = S_OK;
	for (;;)
	{
		DWORD bytesRead = 0;
		if (!ReadFile(readPipe.Get(), buffer, sizeof(buffer), &bytesRead, nullptr))
		{
			const DWORD readError = ::GetLastError();
			if (readError != ERROR_BROKEN_PIPE && !_stopRequested.load())
			{
				error = "Could not read yt-dlp.exe output.";
				pipeResult = HRESULT_FROM_WIN32(readError);
				TerminateJobObject(job.Get(), ERROR_READ_FAULT);
			}
			break;
		}
		if (bytesRead == 0)
			break;
		if (output.size() + bytesRead > MaxToolOutputBytes)
		{
			TerminateJobObject(job.Get(), ERROR_BUFFER_OVERFLOW);
			error = "yt-dlp.exe produced too much output.";
			pipeResult = HRESULT_FROM_WIN32(ERROR_BUFFER_OVERFLOW);
			break;
		}
		output.append(buffer, bytesRead);
	}

	const DWORD waitResult = WaitForSingleObject(process.Get(), INFINITE);
	DWORD exitCode = 0;
	if (waitResult != WAIT_OBJECT_0 || !GetExitCodeProcess(process.Get(), &exitCode))
	{
		if (SUCCEEDED(pipeResult))
			pipeResult = HRESULT_FROM_WIN32(::GetLastError());
	}
	{
		std::lock_guard lock(_mutex);
		if (_process == process.Get())
			_process = nullptr;
		if (_job == job.Get())
			_job = nullptr;
	}
	if (_stopRequested.load())
		return HRESULT_FROM_WIN32(ERROR_CANCELLED);
	if (FAILED(pipeResult))
		return pipeResult;
	if (exitCode != 0)
	{
		error = TrimOutput(std::move(output));
		if (error.empty())
			error = "yt-dlp.exe could not resolve this media link.";
		return E_FAIL;
	}
	output = TrimOutput(std::move(output));
	if (output.empty() || HasMultipleOutputLines(output))
	{
		error = output.empty()
			? "yt-dlp.exe did not return a media URL."
			: "yt-dlp.exe returned multiple stream URLs; choose a single-file format.";
		return E_FAIL;
	}
	mediaUrl = FromUtf8(output);
	if (mediaUrl.empty())
	{
		error = "yt-dlp.exe returned a URL that is not valid UTF-8.";
		return HRESULT_FROM_WIN32(ERROR_NO_UNICODE_TRANSLATION);
	}
	return S_OK;
}

bool UrlStreamSource::IsDirectMediaUrl(const std::wstring& url)
{
	std::wstring lower = url;
	std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t character) {
		return static_cast<wchar_t>(std::towlower(character));
	});
	if (lower.rfind(L"rtsp://", 0) == 0 ||
		lower.rfind(L"rtmp://", 0) == 0 ||
		lower.rfind(L"rtmps://", 0) == 0)
		return true;

	const auto queryOrFragment = lower.find_first_of(L"?#");
	const auto path = lower.substr(0, queryOrFragment);
	return (path.size() >= 4 &&
		(path.compare(path.size() - 4, 4, L".mp4") == 0 ||
			path.compare(path.size() - 4, 4, L".mkv") == 0)) ||
		(path.size() >= 5 &&
			(path.compare(path.size() - 5, 5, L".webm") == 0 ||
				path.compare(path.size() - 5, 5, L".m3u8") == 0));
}

std::wstring UrlStreamSource::FindYtDlp()
{
	std::vector<wchar_t> modulePath(32768);
	const DWORD length = GetModuleFileNameW(
		nullptr,
		modulePath.data(),
		static_cast<DWORD>(modulePath.size()));
	if (length == 0 || length >= modulePath.size())
		return {};

	std::wstring directory(modulePath.data(), length);
	const auto separator = directory.find_last_of(L"\\/");
	if (separator == std::wstring::npos)
		return {};
	directory.resize(separator);

	for (const auto& candidate : {
		directory + L"\\yt-dlp.exe",
		directory + L"\\assets\\yt-dlp.exe" })
	{
		const auto attributes = GetFileAttributesW(candidate.c_str());
		if (attributes != INVALID_FILE_ATTRIBUTES &&
			(attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
			return candidate;
	}
	return {};
}

void UrlStreamSource::SetStatus(std::string status)
{
	std::lock_guard lock(_mutex);
	_error.clear();
	_status = std::move(status);
}

void UrlStreamSource::SetError(std::string error)
{
	std::lock_guard lock(_mutex);
	_error = std::move(error);
	_status = _error;
}

bool UrlStreamSource::WaitForStop(std::chrono::milliseconds duration)
{
	std::unique_lock lock(_mutex);
	_condition.wait_for(lock, duration, [this] { return _stopRequested.load(); });
	return _stopRequested.load();
}
