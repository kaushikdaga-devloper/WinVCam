#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

class IVideoSource
{
public:
	virtual ~IVideoSource() = default;

	virtual HRESULT Start() = 0;
	virtual void Stop() noexcept = 0;
	virtual bool CopyLatestFrameBgra(
		std::vector<std::uint8_t>& pixels,
		UINT& width,
		UINT& height,
		UINT& stride) = 0;
	virtual bool IsActive() const noexcept = 0;
	virtual std::uint64_t GetFrameSequence() const noexcept = 0;
	virtual UINT GetWidth() const noexcept = 0;
	virtual UINT GetHeight() const noexcept = 0;
	virtual std::string GetLastError() const = 0;
};
