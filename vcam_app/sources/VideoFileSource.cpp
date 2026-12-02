#include "VideoFileSource.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <system_error>
#include <utility>
#include <vector>

namespace
{
	struct FfmpegResources
	{
		AVFormatContext* format = nullptr;
		AVCodecContext* decoder = nullptr;
		AVPacket* packet = nullptr;
		AVFrame* decodedFrame = nullptr;
		AVFrame* transferFrame = nullptr;
		AVBufferRef* hardwareDevice = nullptr;
		SwsContext* scaler = nullptr;

		~FfmpegResources()
		{
			sws_freeContext(scaler);
			av_buffer_unref(&hardwareDevice);
			av_frame_free(&transferFrame);
			av_frame_free(&decodedFrame);
			av_packet_free(&packet);
			avcodec_free_context(&decoder);
			avformat_close_input(&format);
		}
	};

	std::string FfmpegError(int error)
	{
		char text[AV_ERROR_MAX_STRING_SIZE]{};
		av_strerror(error, text, sizeof(text));
		return text;
	}

	std::string ToUtf8(std::wstring const& value)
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

	bool IsNetworkUrl(std::wstring const& value)
	{
		std::wstring lower = value;
		std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t character) {
			return static_cast<wchar_t>(std::towlower(character));
		});
		return lower.rfind(L"http://", 0) == 0 ||
			lower.rfind(L"https://", 0) == 0 ||
			lower.rfind(L"rtsp://", 0) == 0 ||
			lower.rfind(L"rtmp://", 0) == 0 ||
			lower.rfind(L"rtmps://", 0) == 0;
	}

	bool SupportsD3D11Decode(const AVCodec* codec)
	{
		for (int index = 0;; ++index)
		{
			const AVCodecHWConfig* config = avcodec_get_hw_config(codec, index);
			if (!config)
				return false;
			if (config->device_type == AV_HWDEVICE_TYPE_D3D11VA &&
				(config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0)
				return true;
		}
	}

	AVPixelFormat SelectHardwareFormat(AVCodecContext*, const AVPixelFormat* formats)
	{
		for (auto format = formats; *format != AV_PIX_FMT_NONE; ++format)
		{
			if (*format == AV_PIX_FMT_D3D11)
				return *format;
		}
		return formats[0];
	}

	bool TryOpenDecoder(
		AVFormatContext* format,
		int streamIndex,
		const AVCodec* codec,
		bool useHardware,
		FfmpegResources& resources,
		int& error)
	{
		AVCodecContext* context = avcodec_alloc_context3(codec);
		if (!context)
		{
			error = AVERROR(ENOMEM);
			return false;
		}

		error = avcodec_parameters_to_context(
			context,
			format->streams[streamIndex]->codecpar);
		if (error < 0)
		{
			avcodec_free_context(&context);
			return false;
		}

		if (useHardware)
		{
			context->hw_device_ctx = av_buffer_ref(resources.hardwareDevice);
			context->get_format = SelectHardwareFormat;
		}
		context->thread_count = 2;
		error = avcodec_open2(context, codec, nullptr);
		if (error < 0)
		{
			avcodec_free_context(&context);
			return false;
		}
		resources.decoder = context;
		return true;
	}
}

VideoFileSource::~VideoFileSource()
{
	Stop();
}

HRESULT VideoFileSource::Load(const std::wstring& path)
{
	Stop();
	const auto attributes = GetFileAttributesW(path.c_str());
	if (!IsNetworkUrl(path) &&
		(attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0))
	{
		const auto error = attributes == INVALID_FILE_ATTRIBUTES
			? ::GetLastError()
			: ERROR_DIRECTORY;
		SetError("Could not open the selected video file.");
		return HRESULT_FROM_WIN32(error == ERROR_SUCCESS ? ERROR_FILE_NOT_FOUND : error);
	}

	auto pathUtf8 = ToUtf8(path);
	if (pathUtf8.empty())
	{
		SetError("The video filename could not be converted to UTF-8.");
		return HRESULT_FROM_WIN32(ERROR_NO_UNICODE_TRANSLATION);
	}

	{
		std::lock_guard lock(_mutex);
		_path = path;
		_pathUtf8 = std::move(pathUtf8);
		_error.clear();
		_latestPixels.clear();
		_width = 0;
		_height = 0;
		_stride = 0;
		_positionSeconds = 0.0;
		_durationSeconds = 0.0;
		_seekPending = false;
		_loaded = true;
	}
	_active.store(false);
	_finished.store(false);
	return S_OK;
}

void VideoFileSource::Clear() noexcept
{
	Stop();
	std::lock_guard lock(_mutex);
	_path.clear();
	_pathUtf8.clear();
	_error.clear();
	_latestPixels.clear();
	_width = 0;
	_height = 0;
	_stride = 0;
	_positionSeconds = 0.0;
	_durationSeconds = 0.0;
	_seekPending = false;
	_loaded = false;
}

HRESULT VideoFileSource::Start()
{
	{
		std::lock_guard lock(_mutex);
		if (!_loaded)
			return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	}

	if (_worker.joinable())
	{
		if (!_finished.load())
		{
			_playing.store(true);
			_condition.notify_all();
			return S_OK;
		}
		Stop();
	}

	_stopRequested.store(false);
	_finished.store(false);
	_threadRunning.store(true);
	_playing.store(true);
	{
		std::lock_guard lock(_mutex);
		_active.store(!_latestPixels.empty());
	}
	try
	{
		_worker = std::thread(&VideoFileSource::DecodeWorker, this);
	}
	catch (std::system_error const&)
	{
		_threadRunning.store(false);
		_playing.store(false);
		SetError("Could not start the video decoder thread.");
		return E_FAIL;
	}
	return S_OK;
}

void VideoFileSource::Stop() noexcept
{
	_stopRequested.store(true);
	_playing.store(false);
	_condition.notify_all();
	if (_worker.joinable() && _worker.get_id() != std::this_thread::get_id())
		_worker.join();
	_threadRunning.store(false);
	_active.store(false);
	_stopRequested.store(false);
}

bool VideoFileSource::CopyLatestFrameBgra(
	std::vector<std::uint8_t>& pixels,
	UINT& width,
	UINT& height,
	UINT& stride)
{
	std::lock_guard lock(_mutex);
	if (!_active.load() || _latestPixels.empty())
		return false;
	pixels = _latestPixels;
	width = _width;
	height = _height;
	stride = _stride;
	return true;
}

bool VideoFileSource::IsActive() const noexcept
{
	return _active.load();
}

std::uint64_t VideoFileSource::GetFrameSequence() const noexcept
{
	std::lock_guard lock(_mutex);
	return _frameSequence;
}

UINT VideoFileSource::GetWidth() const noexcept
{
	std::lock_guard lock(_mutex);
	return _width;
}

UINT VideoFileSource::GetHeight() const noexcept
{
	std::lock_guard lock(_mutex);
	return _height;
}

std::string VideoFileSource::GetLastError() const
{
	std::lock_guard lock(_mutex);
	return _error;
}

void VideoFileSource::SetLoop(bool enabled) noexcept
{
	_loop.store(enabled);
}

bool VideoFileSource::IsLooping() const noexcept
{
	return _loop.load();
}

void VideoFileSource::SetPaused(bool paused) noexcept
{
	if (_threadRunning.load())
	{
		_playing.store(!paused);
		_condition.notify_all();
	}
}

bool VideoFileSource::IsPlaying() const noexcept
{
	return _playing.load() && !_finished.load();
}

bool VideoFileSource::IsFinished() const noexcept
{
	return _finished.load();
}

void VideoFileSource::Seek(double seconds)
{
	std::lock_guard lock(_mutex);
	if (!_loaded || _durationSeconds <= 0.0)
		return;
	_seekSeconds = std::clamp(seconds, 0.0, _durationSeconds);
	_seekPending = true;
	_condition.notify_all();
}

double VideoFileSource::GetPositionSeconds() const noexcept
{
	std::lock_guard lock(_mutex);
	return _positionSeconds;
}

double VideoFileSource::GetDurationSeconds() const noexcept
{
	std::lock_guard lock(_mutex);
	return _durationSeconds;
}

std::wstring VideoFileSource::GetPath() const
{
	std::lock_guard lock(_mutex);
	return _path;
}

bool VideoFileSource::TakeSeek(double& seconds)
{
	std::lock_guard lock(_mutex);
	if (!_seekPending)
		return false;
	seconds = _seekSeconds;
	_seekPending = false;
	return true;
}

bool VideoFileSource::HasPendingSeek() const
{
	std::lock_guard lock(_mutex);
	return _seekPending;
}

VideoFileSource::ScheduleResult VideoFileSource::WaitForPresentation(
	double positionSeconds,
	bool& resetClock,
	std::chrono::steady_clock::time_point& wallStart,
	double& firstPositionSeconds)
{
	std::unique_lock lock(_mutex);
	while (!_stopRequested.load() && !_playing.load() && !_seekPending)
		_condition.wait(lock);
	if (_stopRequested.load())
		return ScheduleResult::Stopped;
	if (_seekPending)
		return ScheduleResult::SeekRequested;

	auto now = std::chrono::steady_clock::now();
	if (resetClock)
	{
		wallStart = now;
		firstPositionSeconds = positionSeconds;
		resetClock = false;
	}

	auto target = wallStart + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
		std::chrono::duration<double>(std::max(0.0, positionSeconds - firstPositionSeconds)));
	while (!_stopRequested.load())
	{
		if (_seekPending)
			return ScheduleResult::SeekRequested;
		if (!_playing.load())
		{
			const auto pauseStart = std::chrono::steady_clock::now();
			_condition.wait(lock, [this] {
				return _stopRequested.load() || _playing.load() || _seekPending;
			});
			const auto pauseDuration = std::chrono::steady_clock::now() - pauseStart;
			wallStart += pauseDuration;
			target += pauseDuration;
			continue;
		}

		now = std::chrono::steady_clock::now();
		if (now >= target)
			return ScheduleResult::Ready;
		_condition.wait_until(lock, target, [this] {
			return _stopRequested.load() || !_playing.load() || _seekPending;
		});
	}
	return ScheduleResult::Stopped;
}

void VideoFileSource::PublishFrame(
	std::vector<std::uint8_t>&& pixels,
	UINT width,
	UINT height,
	UINT stride,
	double positionSeconds)
{
	std::lock_guard lock(_mutex);
	_latestPixels = std::move(pixels);
	_width = width;
	_height = height;
	_stride = stride;
	_positionSeconds = positionSeconds;
	++_frameSequence;
	_active.store(true);
}

void VideoFileSource::SetError(std::string message)
{
	std::lock_guard lock(_mutex);
	_error = std::move(message);
}

void VideoFileSource::DecodeWorker()
{
	FfmpegResources resources;
	std::string failure;
	int streamIndex = -1;
	const AVCodec* codec = nullptr;
	resources.format = avformat_alloc_context();
	if (!resources.format)
		failure = "Could not allocate the video input context.";
	else
	{
		resources.format->interrupt_callback.callback = [](void* context) -> int
		{
			return static_cast<VideoFileSource*>(context)->_stopRequested.load() ? 1 : 0;
		};
		resources.format->interrupt_callback.opaque = this;
	}
	int ffmpegResult = failure.empty()
		? avformat_open_input(&resources.format, _pathUtf8.c_str(), nullptr, nullptr)
		: AVERROR(ENOMEM);
	if (ffmpegResult < 0 && !_stopRequested.load())
		failure = "Could not open video: " + FfmpegError(ffmpegResult);

	if (failure.empty() && !_stopRequested.load())
	{
		ffmpegResult = avformat_find_stream_info(resources.format, nullptr);
		if (ffmpegResult < 0 && !_stopRequested.load())
			failure = "Could not inspect video: " + FfmpegError(ffmpegResult);
	}
	if (failure.empty() && !_stopRequested.load())
	{
		streamIndex = av_find_best_stream(
			resources.format,
			AVMEDIA_TYPE_VIDEO,
			-1,
			-1,
			&codec,
			0);
		if (streamIndex < 0 || !codec)
			failure = "No supported video stream was found.";
	}

	if (failure.empty() && !_stopRequested.load())
	{
		const auto* stream = resources.format->streams[streamIndex];
		const double streamDuration = stream->duration != AV_NOPTS_VALUE
			? stream->duration * av_q2d(stream->time_base)
			: resources.format->duration != AV_NOPTS_VALUE
				? static_cast<double>(resources.format->duration) / AV_TIME_BASE
				: 0.0;
		{
			std::lock_guard lock(_mutex);
			_durationSeconds = std::max(0.0, streamDuration);
		}

		bool hardwareDecoderOpened = false;
		if (SupportsD3D11Decode(codec) &&
			av_hwdevice_ctx_create(
				&resources.hardwareDevice,
				AV_HWDEVICE_TYPE_D3D11VA,
				nullptr,
				nullptr,
				0) >= 0)
		{
			TryOpenDecoder(
				resources.format,
				streamIndex,
				codec,
				true,
				resources,
				ffmpegResult);
			hardwareDecoderOpened = resources.decoder != nullptr;
			if (!hardwareDecoderOpened)
				av_buffer_unref(&resources.hardwareDevice);
		}
		if (!hardwareDecoderOpened)
		{
			TryOpenDecoder(
				resources.format,
				streamIndex,
				codec,
				false,
				resources,
				ffmpegResult);
			if (!resources.decoder)
				failure = "Could not initialize a video decoder: " + FfmpegError(ffmpegResult);
		}
	}

	if (failure.empty() && !_stopRequested.load())
	{
		resources.packet = av_packet_alloc();
		resources.decodedFrame = av_frame_alloc();
		resources.transferFrame = av_frame_alloc();
		if (!resources.packet || !resources.decodedFrame || !resources.transferFrame)
			failure = "Could not allocate video decode buffers.";
	}

	if (failure.empty() && !_stopRequested.load())
	{
		const auto* stream = resources.format->streams[streamIndex];
		const auto timeBase = stream->time_base;
		const auto startTimestamp = stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
		const double startSeconds = startTimestamp * av_q2d(timeBase);
		const double frameDuration =
			stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0
				? av_q2d(av_inv_q(stream->avg_frame_rate))
				: 1.0 / 30.0;
		double lastFrameSeconds = startSeconds - frameDuration;
		bool resetClock = true;
		auto wallStart = std::chrono::steady_clock::now();
		double firstPositionSeconds = 0.0;
		bool interruptedForSeek = false;

		auto processFrame = [&](AVFrame* decoded) -> bool
		{
			double frameSeconds = lastFrameSeconds + frameDuration;
			if (decoded->best_effort_timestamp != AV_NOPTS_VALUE)
				frameSeconds = decoded->best_effort_timestamp * av_q2d(timeBase);
			const double positionSeconds = std::max(0.0, frameSeconds - startSeconds);

			const auto schedule = WaitForPresentation(
				positionSeconds,
				resetClock,
				wallStart,
				firstPositionSeconds);
			if (schedule != ScheduleResult::Ready)
				return false;

			AVFrame* sourceFrame = decoded;
			if (decoded->format == AV_PIX_FMT_D3D11)
			{
				av_frame_unref(resources.transferFrame);
				const auto transferResult = av_hwframe_transfer_data(
					resources.transferFrame,
					decoded,
					0);
				if (transferResult < 0)
				{
					failure = "Could not transfer a D3D11VA frame: " + FfmpegError(transferResult);
					return false;
				}
				sourceFrame = resources.transferFrame;
			}

			if (sourceFrame->width <= 0 || sourceFrame->height <= 0 ||
				sourceFrame->width > 16384 || sourceFrame->height > 16384)
			{
				failure = "The decoded video frame dimensions are not supported.";
				return false;
			}

			const UINT width = static_cast<UINT>(sourceFrame->width);
			const UINT height = static_cast<UINT>(sourceFrame->height);
			const UINT stride = width * 4;
			std::vector<std::uint8_t> bgra(static_cast<size_t>(stride) * height);
			resources.scaler = sws_getCachedContext(
				resources.scaler,
				sourceFrame->width,
				sourceFrame->height,
				static_cast<AVPixelFormat>(sourceFrame->format),
				sourceFrame->width,
				sourceFrame->height,
				AV_PIX_FMT_BGRA,
				SWS_BILINEAR,
				nullptr,
				nullptr,
				nullptr);
			if (!resources.scaler)
			{
				failure = "Could not create the video color converter.";
				return false;
			}

			std::uint8_t* destination[] = { bgra.data(), nullptr, nullptr, nullptr };
			int destinationStride[] = { static_cast<int>(stride), 0, 0, 0 };
			if (sws_scale(
				resources.scaler,
				sourceFrame->data,
				sourceFrame->linesize,
				0,
				sourceFrame->height,
				destination,
				destinationStride) != sourceFrame->height)
			{
				failure = "Could not convert a video frame to BGRA.";
				return false;
			}

			PublishFrame(std::move(bgra), width, height, stride, positionSeconds);
			lastFrameSeconds = frameSeconds;
			return true;
		};

		auto drainDecoder = [&]() -> bool
		{
			while (!_stopRequested.load())
			{
				const auto receiveResult = avcodec_receive_frame(
					resources.decoder,
					resources.decodedFrame);
				if (receiveResult == AVERROR(EAGAIN) || receiveResult == AVERROR_EOF)
					return true;
				if (receiveResult < 0)
				{
					failure = "Could not decode a video frame: " + FfmpegError(receiveResult);
					return false;
				}

				const bool frameProcessed = processFrame(resources.decodedFrame);
				av_frame_unref(resources.decodedFrame);
				if (!frameProcessed)
				{
					interruptedForSeek = !_stopRequested.load() &&
						failure.empty() &&
						HasPendingSeek();
					return failure.empty();
				}
			}
			return failure.empty();
		};

		while (!_stopRequested.load() && failure.empty())
		{
			interruptedForSeek = false;
			double seekSeconds = 0.0;
			if (TakeSeek(seekSeconds))
			{
				const auto seekTimestamp = startTimestamp + av_rescale_q(
					static_cast<std::int64_t>(seekSeconds * AV_TIME_BASE),
					AV_TIME_BASE_Q,
					timeBase);
				ffmpegResult = av_seek_frame(
					resources.format,
					streamIndex,
					seekTimestamp,
					AVSEEK_FLAG_BACKWARD);
				if (ffmpegResult < 0)
				{
					failure = "Could not seek video: " + FfmpegError(ffmpegResult);
					break;
				}
				avcodec_flush_buffers(resources.decoder);
				resetClock = true;
				lastFrameSeconds = startSeconds + seekSeconds - frameDuration;
				continue;
			}

			ffmpegResult = av_read_frame(resources.format, resources.packet);
			if (ffmpegResult == AVERROR_EOF)
			{
				avcodec_send_packet(resources.decoder, nullptr);
				if (!drainDecoder() || !failure.empty())
					break;
				if (_stopRequested.load())
					break;
				if (interruptedForSeek || HasPendingSeek())
					continue;
				if (_loop.load())
				{
					ffmpegResult = av_seek_frame(
						resources.format,
						streamIndex,
						0,
						AVSEEK_FLAG_BACKWARD);
					if (ffmpegResult < 0)
					{
						failure = "Could not rewind video for looping: " + FfmpegError(ffmpegResult);
						break;
					}
					avcodec_flush_buffers(resources.decoder);
					resetClock = true;
					lastFrameSeconds = startSeconds - frameDuration;
					continue;
				}
				_playing.store(false);
				_finished.store(true);
				break;
			}
			if (ffmpegResult < 0)
			{
				if (!_stopRequested.load())
					failure = "Could not read the video stream: " + FfmpegError(ffmpegResult);
				break;
			}

			if (resources.packet->stream_index == streamIndex)
			{
				ffmpegResult = avcodec_send_packet(resources.decoder, resources.packet);
				if (ffmpegResult == AVERROR(EAGAIN))
				{
					drainDecoder();
					if (failure.empty() && !interruptedForSeek && !_stopRequested.load())
					{
						ffmpegResult = avcodec_send_packet(resources.decoder, resources.packet);
						if (ffmpegResult < 0)
							failure = "Could not submit a video packet: " + FfmpegError(ffmpegResult);
						else
							drainDecoder();
					}
				}
				else if (ffmpegResult < 0)
					failure = "Could not submit a video packet: " + FfmpegError(ffmpegResult);
				else
					drainDecoder();
			}
			av_packet_unref(resources.packet);
			if (!_stopRequested.load() && (interruptedForSeek || HasPendingSeek()))
				continue;
		}
	}

	if (!failure.empty())
		SetError(std::move(failure));
	_playing.store(false);
	_threadRunning.store(false);
	_finished.store(true);
}
