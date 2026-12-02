#define STBI_FAILURE_USERMSG
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#include "ImageSource.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <climits>
#include <cwctype>
#include <cstdint>
#include <string>
#include <vector>

namespace
{
	constexpr std::uint64_t MaxEncodedImageBytes = 256ull * 1024 * 1024;
	constexpr UINT MaxDecodedImageDimension = 16384;

	class FileHandle
	{
	public:
		explicit FileHandle(HANDLE value) noexcept : _value(value) {}
		~FileHandle()
		{
			if (_value != INVALID_HANDLE_VALUE)
				CloseHandle(_value);
		}
		FileHandle(FileHandle const&) = delete;
		FileHandle& operator=(FileHandle const&) = delete;
		HANDLE Get() const noexcept { return _value; }

	private:
		HANDLE _value;
	};

	HRESULT ReadFileBytes(std::wstring const& path, std::vector<std::uint8_t>& bytes)
	{
		FileHandle file(CreateFileW(
			path.c_str(),
			GENERIC_READ,
			FILE_SHARE_READ,
			nullptr,
			OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL,
			nullptr));
		if (file.Get() == INVALID_HANDLE_VALUE)
			return HRESULT_FROM_WIN32(GetLastError());

		LARGE_INTEGER size{};
		if (!GetFileSizeEx(file.Get(), &size))
			return HRESULT_FROM_WIN32(GetLastError());
		if (size.QuadPart <= 0 || static_cast<std::uint64_t>(size.QuadPart) > MaxEncodedImageBytes ||
			size.QuadPart > INT_MAX)
			return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);

		bytes.resize(static_cast<size_t>(size.QuadPart));
		DWORD totalRead = 0;
		while (totalRead < bytes.size())
		{
			DWORD bytesRead = 0;
			const auto remaining = static_cast<DWORD>(bytes.size() - totalRead);
			if (!ReadFile(file.Get(), bytes.data() + totalRead, remaining, &bytesRead, nullptr))
				return HRESULT_FROM_WIN32(GetLastError());
			if (bytesRead == 0)
				return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
			totalRead += bytesRead;
		}
		return S_OK;
	}

	std::string FfmpegError(int error)
	{
		char text[AV_ERROR_MAX_STRING_SIZE]{};
		av_strerror(error, text, sizeof(text));
		return text;
	}

	HRESULT DecodeWithFfmpeg(
		std::string const& filename,
		std::vector<std::uint8_t>& pixels,
		UINT& width,
		UINT& height,
		UINT& stride,
		std::string& error)
	{
		AVFormatContext* format = nullptr;
		AVCodecContext* decoderContext = nullptr;
		AVFrame* frame = nullptr;
		AVPacket* packet = nullptr;
		SwsContext* scaler = nullptr;
		const AVCodec* decoder = nullptr;
		int streamIndex = -1;
		std::uint8_t* destination[] = { nullptr, nullptr, nullptr, nullptr };
		int destinationStride[] = { 0, 0, 0, 0 };
		HRESULT result = E_FAIL;

		auto ffmpegResult = avformat_open_input(&format, filename.c_str(), nullptr, nullptr);
		if (ffmpegResult < 0)
		{
			error = "FFmpeg could not open the WebP image: " + FfmpegError(ffmpegResult);
			goto cleanup;
		}
		ffmpegResult = avformat_find_stream_info(format, nullptr);
		if (ffmpegResult < 0)
		{
			error = "FFmpeg could not inspect the WebP image: " + FfmpegError(ffmpegResult);
			goto cleanup;
		}

		streamIndex = av_find_best_stream(
			format,
			AVMEDIA_TYPE_VIDEO,
			-1,
			-1,
			&decoder,
			0);
		if (streamIndex < 0 || !decoder)
		{
			error = "FFmpeg found no WebP image decoder.";
			goto cleanup;
		}

		decoderContext = avcodec_alloc_context3(decoder);
		if (!decoderContext)
		{
			error = "FFmpeg could not allocate an image decoder.";
			result = E_OUTOFMEMORY;
			goto cleanup;
		}
		ffmpegResult = avcodec_parameters_to_context(
			decoderContext,
			format->streams[streamIndex]->codecpar);
		if (ffmpegResult < 0 || (ffmpegResult = avcodec_open2(decoderContext, decoder, nullptr)) < 0)
		{
			error = "FFmpeg could not initialize the WebP decoder: " + FfmpegError(ffmpegResult);
			goto cleanup;
		}

		frame = av_frame_alloc();
		packet = av_packet_alloc();
		if (!frame || !packet)
		{
			error = "FFmpeg could not allocate image decode buffers.";
			result = E_OUTOFMEMORY;
			goto cleanup;
		}

		while ((ffmpegResult = av_read_frame(format, packet)) >= 0)
		{
			if (packet->stream_index == streamIndex)
			{
				ffmpegResult = avcodec_send_packet(decoderContext, packet);
				if (ffmpegResult >= 0)
				{
					ffmpegResult = avcodec_receive_frame(decoderContext, frame);
					if (ffmpegResult >= 0)
						break;
				}
			}
			av_packet_unref(packet);
		}
		if (ffmpegResult < 0)
		{
			error = "FFmpeg could not decode the WebP image: " + FfmpegError(ffmpegResult);
			goto cleanup;
		}
		if (frame->width <= 0 || frame->height <= 0 ||
			frame->width > static_cast<int>(MaxDecodedImageDimension) ||
			frame->height > static_cast<int>(MaxDecodedImageDimension))
		{
			error = "The decoded image dimensions are not supported.";
			result = HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
			goto cleanup;
		}

		width = static_cast<UINT>(frame->width);
		height = static_cast<UINT>(frame->height);
		stride = width * 4;
		pixels.resize(static_cast<size_t>(stride) * height);
		scaler = sws_getContext(
			frame->width,
			frame->height,
			static_cast<AVPixelFormat>(frame->format),
			frame->width,
			frame->height,
			AV_PIX_FMT_BGRA,
			SWS_BILINEAR,
			nullptr,
			nullptr,
			nullptr);
		if (!scaler)
		{
			error = "FFmpeg could not create the WebP color converter.";
			result = E_OUTOFMEMORY;
			goto cleanup;
		}

		destination[0] = pixels.data();
		destinationStride[0] = static_cast<int>(stride);
		if (sws_scale(
			scaler,
			frame->data,
			frame->linesize,
			0,
			frame->height,
			destination,
			destinationStride) != frame->height)
		{
			error = "FFmpeg could not convert the WebP image to BGRA.";
			result = E_FAIL;
			goto cleanup;
		}
		result = S_OK;

	cleanup:
		sws_freeContext(scaler);
		av_packet_free(&packet);
		av_frame_free(&frame);
		avcodec_free_context(&decoderContext);
		avformat_close_input(&format);
		return result;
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
}

HRESULT ImageSource::Load(const std::wstring& path)
{
	Stop();
	_path.clear();
	_pixels.clear();
	_width = 0;
	_height = 0;
	_stride = 0;
	_error.clear();

	std::vector<std::uint8_t> encoded;
	auto hr = ReadFileBytes(path, encoded);
	if (FAILED(hr))
	{
		_error = "Could not read the image file.";
		return hr;
	}

	if (encoded.size() > INT_MAX)
	{
		_error = "The image file is too large to decode.";
		return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
	}

	int imageWidth = 0;
	int imageHeight = 0;
	int channels = 0;
	auto* rgba = stbi_load_from_memory(
		encoded.data(),
		static_cast<int>(encoded.size()),
		&imageWidth,
		&imageHeight,
		&channels,
		STBI_rgb_alpha);
	if (rgba &&
		imageWidth > 0 &&
		imageHeight > 0 &&
		imageWidth <= static_cast<int>(MaxDecodedImageDimension) &&
		imageHeight <= static_cast<int>(MaxDecodedImageDimension))
	{
		_width = static_cast<UINT>(imageWidth);
		_height = static_cast<UINT>(imageHeight);
		_stride = _width * 4;
		_pixels.resize(static_cast<size_t>(_stride) * _height);
		for (size_t i = 0; i < _pixels.size(); i += 4)
		{
			_pixels[i] = rgba[i + 2];
			_pixels[i + 1] = rgba[i + 1];
			_pixels[i + 2] = rgba[i];
			_pixels[i + 3] = rgba[i + 3];
		}
		stbi_image_free(rgba);
		_path = path;
		return Start();
	}

	if (rgba)
		stbi_image_free(rgba);

	const auto extensionPosition = path.find_last_of(L'.');
	auto extension = extensionPosition == std::wstring::npos
		? std::wstring{}
		: path.substr(extensionPosition);
	std::transform(extension.begin(), extension.end(), extension.begin(), [](wchar_t value) {
		return static_cast<wchar_t>(std::towlower(value));
	});
	if (extension == L".webp")
	{
		auto filename = ToUtf8(path);
		hr = filename.empty()
			? HRESULT_FROM_WIN32(ERROR_NO_UNICODE_TRANSLATION)
			: DecodeWithFfmpeg(filename, _pixels, _width, _height, _stride, _error);
		if (SUCCEEDED(hr))
		{
			_path = path;
			return Start();
		}
		return hr;
	}

	const auto* reason = stbi_failure_reason();
	_error = reason ? reason : "The image format is not supported or the file is invalid.";
	return HRESULT_FROM_WIN32(ERROR_BAD_FORMAT);
}

void ImageSource::Clear() noexcept
{
	Stop();
	_path.clear();
	_pixels.clear();
	_error.clear();
	_width = 0;
	_height = 0;
	_stride = 0;
}

HRESULT ImageSource::Start()
{
	if (_pixels.empty())
		return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
	_active = true;
	++_frameSequence;
	return S_OK;
}

void ImageSource::Stop() noexcept
{
	_active = false;
}

bool ImageSource::CopyLatestFrameBgra(
	std::vector<std::uint8_t>& pixels,
	UINT& width,
	UINT& height,
	UINT& stride)
{
	if (!_active || _pixels.empty())
		return false;
	pixels = _pixels;
	width = _width;
	height = _height;
	stride = _stride;
	return true;
}

bool ImageSource::IsActive() const noexcept
{
	return _active && !_pixels.empty();
}

std::uint64_t ImageSource::GetFrameSequence() const noexcept
{
	return _frameSequence;
}

UINT ImageSource::GetWidth() const noexcept
{
	return _width;
}

UINT ImageSource::GetHeight() const noexcept
{
	return _height;
}

std::string ImageSource::GetLastError() const
{
	return _error;
}
