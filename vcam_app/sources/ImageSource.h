#pragma once

#include "IVideoSource.h"

class ImageSource final : public IVideoSource
{
public:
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
	const std::wstring& GetPath() const noexcept { return _path; }

private:
	std::wstring _path;
	std::vector<std::uint8_t> _pixels;
	std::string _error;
	UINT _width = 0;
	UINT _height = 0;
	UINT _stride = 0;
	std::uint64_t _frameSequence = 0;
	bool _active = false;
};
