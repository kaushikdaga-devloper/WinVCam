#pragma once

#include <windows.h>
#include <cstdint>
#include <cstring>

namespace winvcam
{
	inline constexpr wchar_t SharedFrameBufferPath[] = L"C:\\ProgramData\\WinVCam\\frame_buffer.bin";
	inline constexpr LONG SharedFrameBufferMagic = 0x57434642;
	inline constexpr LONG SharedFrameBufferVersion = 1;
	inline constexpr LONG MaxFrameWidth = 1920;
	inline constexpr LONG MaxFrameHeight = 1080;
	inline constexpr LONG MaxFrameStride = MaxFrameWidth * 4;
	inline constexpr SIZE_T MaxFrameBytes = static_cast<SIZE_T>(MaxFrameStride) * MaxFrameHeight;
	inline constexpr LONG WriterLock = static_cast<LONG>(0x80000000u);
	inline constexpr LONG ReaderCountMask = 0x7fffffff;
	inline constexpr ULONGLONG FrameFreshnessLimitMs = 2000;

	struct SharedFrameSlot
	{
		alignas(8) volatile LONG accessState;
		LONG width;
		LONG height;
		LONG stride;
		LONG64 sequence;
		alignas(8) volatile LONG64 timestamp;
		BYTE pixels[MaxFrameBytes];
	};

	struct SharedFrameBufferLayout
	{
		alignas(8) volatile LONG magic;
		LONG version;
		volatile LONG width;
		volatile LONG height;
		volatile LONG stride;
		volatile LONG activeFlag;
		volatile LONG activeSlot;
		alignas(8) volatile LONG64 sequenceCounter;
		alignas(8) volatile LONG64 frameTimestamp;
		SharedFrameSlot slots[3];
	};

	class SharedFrameReadLease
	{
	public:
		SharedFrameReadLease() noexcept : _layout(nullptr), _slot(nullptr) {}
		SharedFrameReadLease(SharedFrameReadLease const&) = delete;
		SharedFrameReadLease& operator=(SharedFrameReadLease const&) = delete;

		SharedFrameReadLease(SharedFrameReadLease&& other) noexcept :
			_layout(other._layout),
			_slot(other._slot)
		{
			other._layout = nullptr;
			other._slot = nullptr;
		}

		SharedFrameReadLease& operator=(SharedFrameReadLease&& other) noexcept
		{
			if (this != &other)
			{
				Release();
				_layout = other._layout;
				_slot = other._slot;
				other._layout = nullptr;
				other._slot = nullptr;
			}
			return *this;
		}

		~SharedFrameReadLease()
		{
			Release();
		}

		explicit operator bool() const noexcept { return _slot != nullptr; }
		BYTE const* Pixels() const noexcept { return _slot ? _slot->pixels : nullptr; }
		LONG Width() const noexcept { return _slot ? _slot->width : 0; }
		LONG Height() const noexcept { return _slot ? _slot->height : 0; }
		LONG Stride() const noexcept { return _slot ? _slot->stride : 0; }
		LONG64 Sequence() const noexcept { return _slot ? _slot->sequence : 0; }

		bool IsFresh(ULONGLONG maxAgeMs = FrameFreshnessLimitMs) const noexcept
		{
			if (!_layout || !_slot || InterlockedCompareExchange(&_layout->activeFlag, 0, 0) == 0)
				return false;

			auto timestamp = static_cast<ULONGLONG>(InterlockedCompareExchange64(
				const_cast<volatile LONG64*>(&_slot->timestamp),
				0,
				0));
			auto now = GetTickCount64();
			return timestamp <= now && now - timestamp <= maxAgeMs;
		}

	private:
		friend class SharedFrameBuffer;

		SharedFrameReadLease(SharedFrameBufferLayout* layout, SharedFrameSlot* slot) noexcept :
			_layout(layout),
			_slot(slot)
		{
		}

		void Release() noexcept
		{
			if (_slot)
				InterlockedDecrement(&_slot->accessState);
			_layout = nullptr;
			_slot = nullptr;
		}

		SharedFrameBufferLayout* _layout;
		SharedFrameSlot* _slot;
	};

	class SharedFrameBuffer
	{
	public:
		SharedFrameBuffer() noexcept : _mapping(nullptr), _layout(nullptr), _writer(false) {}
		SharedFrameBuffer(SharedFrameBuffer const&) = delete;
		SharedFrameBuffer& operator=(SharedFrameBuffer const&) = delete;

		~SharedFrameBuffer()
		{
			Close();
		}

		HRESULT Create() noexcept
		{
			Close();

			auto file = CreateFileW(
				SharedFrameBufferPath,
				GENERIC_READ | GENERIC_WRITE,
				FILE_SHARE_READ | FILE_SHARE_WRITE,
				nullptr,
				OPEN_ALWAYS,
				FILE_ATTRIBUTE_NORMAL,
				nullptr);
			if (file == INVALID_HANDLE_VALUE)
				return HRESULT_FROM_WIN32(GetLastError());
			auto fileError = GetLastError();

			auto mapping = CreateFileMappingW(
				file,
				nullptr,
				PAGE_READWRITE,
				0,
				static_cast<DWORD>(sizeof(SharedFrameBufferLayout)),
				nullptr);
			auto createError = GetLastError();
			CloseHandle(file);

			if (!mapping)
				return HRESULT_FROM_WIN32(createError);

			_mapping = mapping;
			_layout = static_cast<SharedFrameBufferLayout*>(MapViewOfFile(
				_mapping,
				FILE_MAP_READ | FILE_MAP_WRITE,
				0,
				0,
				sizeof(SharedFrameBufferLayout)));
			if (!_layout)
			{
				auto error = GetLastError();
				Close();
				return HRESULT_FROM_WIN32(error);
			}

			if (fileError != ERROR_ALREADY_EXISTS)
			{
				std::memset(_layout, 0, sizeof(*_layout));
				_layout->version = SharedFrameBufferVersion;
				InterlockedExchange(&_layout->activeSlot, -1);
				MemoryBarrier();
				InterlockedExchange(&_layout->magic, SharedFrameBufferMagic);
			}
			else if (!IsValidLayout())
			{
				Close();
				return HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
			}

			InterlockedExchange(&_layout->activeFlag, 0);
			_writer = true;
			return S_OK;
		}

		HRESULT Open() noexcept
		{
			Close();

			auto file = CreateFileW(
				SharedFrameBufferPath,
				GENERIC_READ | GENERIC_WRITE,
				FILE_SHARE_READ | FILE_SHARE_WRITE,
				nullptr,
				OPEN_EXISTING,
				FILE_ATTRIBUTE_NORMAL,
				nullptr);
			if (file == INVALID_HANDLE_VALUE)
				return HRESULT_FROM_WIN32(GetLastError());

			_mapping = CreateFileMappingW(
				file,
				nullptr,
				PAGE_READWRITE,
				0,
				static_cast<DWORD>(sizeof(SharedFrameBufferLayout)),
				nullptr);
			auto mappingError = GetLastError();
			CloseHandle(file);
			if (!_mapping)
				return HRESULT_FROM_WIN32(mappingError);

			_layout = static_cast<SharedFrameBufferLayout*>(MapViewOfFile(
				_mapping,
				FILE_MAP_READ | FILE_MAP_WRITE,
				0,
				0,
				sizeof(SharedFrameBufferLayout)));
			if (!_layout)
			{
				auto error = GetLastError();
				Close();
				return HRESULT_FROM_WIN32(error);
			}

			if (!IsValidLayout())
			{
				Close();
				return HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
			}
			return S_OK;
		}

		HRESULT OpenOrCreate() noexcept
		{
			auto hr = Open();
			if (SUCCEEDED(hr))
				return S_OK;
			if (HRESULT_FACILITY(hr) != FACILITY_WIN32 || HRESULT_CODE(hr) != ERROR_FILE_NOT_FOUND)
				return hr;

			hr = Create();
			if (SUCCEEDED(hr))
				_writer = false;
			return hr;
		}

		void Close() noexcept
		{
			MarkInactive();

			_writer = false;
			if (_layout)
			{
				UnmapViewOfFile(_layout);
				_layout = nullptr;
			}
			if (_mapping)
			{
				CloseHandle(_mapping);
				_mapping = nullptr;
			}
		}

		void MarkInactive() noexcept
		{
			if (_writer && _layout)
				InterlockedExchange(&_layout->activeFlag, 0);
		}

		HRESULT Heartbeat() noexcept
		{
			if (!_writer || !_layout)
				return HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE);
			if (InterlockedCompareExchange(&_layout->activeFlag, 0, 0) == 0)
				return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);

			const auto index = InterlockedCompareExchange(&_layout->activeSlot, 0, 0);
			if (index < 0 || index >= 3)
				return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);

			const auto timestamp = static_cast<LONG64>(GetTickCount64());
			InterlockedExchange64(&_layout->slots[index].timestamp, timestamp);
			InterlockedExchange64(&_layout->frameTimestamp, timestamp);
			return S_OK;
		}

		HRESULT WriteFrame(BYTE const* pixels, LONG width, LONG height, LONG stride) noexcept
		{
			if (!_writer || !_layout)
				return HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE);
			if (!pixels || width <= 0 || height <= 0 || width > MaxFrameWidth || height > MaxFrameHeight ||
				stride < width * 4 || stride > MaxFrameStride)
				return E_INVALIDARG;

			auto byteCount = static_cast<SIZE_T>(stride) * static_cast<SIZE_T>(height);
			if (byteCount > MaxFrameBytes)
				return E_INVALIDARG;

			auto active = InterlockedCompareExchange(&_layout->activeSlot, 0, 0);
			if (active < -1 || active >= 3)
				return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);

			SharedFrameSlot* target = nullptr;
			LONG targetIndex = -1;
			for (LONG offset = active < 0 ? 0 : 1; offset <= 2; ++offset)
			{
				auto index = active < 0 ? offset : (active + offset) % 3;

				auto& slot = _layout->slots[index];
				if (InterlockedCompareExchange(&slot.accessState, WriterLock, 0) == 0)
				{
					target = &slot;
					targetIndex = index;
					break;
				}
			}
			if (!target)
				return HRESULT_FROM_WIN32(ERROR_BUSY);

			std::memcpy(target->pixels, pixels, byteCount);
			target->width = width;
			target->height = height;
			target->stride = stride;
			target->sequence = InterlockedIncrement64(&_layout->sequenceCounter);
			const auto timestamp = static_cast<LONG64>(GetTickCount64());
			InterlockedExchange64(&target->timestamp, timestamp);
			MemoryBarrier();
			InterlockedExchange(&target->accessState, 0);

			InterlockedExchange(&_layout->width, width);
			InterlockedExchange(&_layout->height, height);
			InterlockedExchange(&_layout->stride, stride);
			InterlockedExchange64(&_layout->frameTimestamp, timestamp);
			MemoryBarrier();
			InterlockedExchange(&_layout->activeSlot, targetIndex);
			InterlockedExchange(&_layout->activeFlag, 1);
			return S_OK;
		}

		bool TryAcquireLatestFrame(SharedFrameReadLease& lease) noexcept
		{
			lease = SharedFrameReadLease{};
			if (!_layout || InterlockedCompareExchange(&_layout->activeFlag, 0, 0) == 0)
				return false;

			auto index = InterlockedCompareExchange(&_layout->activeSlot, 0, 0);
			if (index < 0 || index >= 3)
				return false;

			auto& slot = _layout->slots[index];
			auto state = InterlockedCompareExchange(&slot.accessState, 0, 0);
			while (state >= 0 && state < ReaderCountMask)
			{
				if (InterlockedCompareExchange(&slot.accessState, state + 1, state) == state)
				{
					if (slot.width <= 0 || slot.height <= 0 ||
						slot.width > MaxFrameWidth || slot.height > MaxFrameHeight ||
						slot.stride < slot.width * 4 ||
						static_cast<SIZE_T>(slot.stride) * static_cast<SIZE_T>(slot.height) > MaxFrameBytes)
					{
						InterlockedDecrement(&slot.accessState);
						return false;
					}

					lease = SharedFrameReadLease(_layout, &slot);
					return true;
				}
				state = InterlockedCompareExchange(&slot.accessState, 0, 0);
			}
			return false;
		}

		bool IsOpen() const noexcept { return _layout != nullptr; }
		bool IsWriter() const noexcept { return _writer; }

	private:
		bool IsValidLayout() const noexcept
		{
			return _layout &&
				InterlockedCompareExchange(&_layout->magic, 0, 0) == SharedFrameBufferMagic &&
				_layout->version == SharedFrameBufferVersion;
		}

		HANDLE _mapping;
		SharedFrameBufferLayout* _layout;
		bool _writer;
	};
}
