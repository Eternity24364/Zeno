#include "lazyfilesink.hpp"
#include <fileapi.h>
#include <utility>
#include <wil/safecast.h>
#include "winrt.hpp"

#include "appinfo.hpp"
#include "constants.hpp"
#include "error/error.hpp"
#include "error/std.hpp"
#include "error/win32.hpp"
#include "error/winrt.hpp"

template<typename Mutex>
lazy_sink_state lazy_file_sink<Mutex>::state()
{
	std::scoped_lock guard(this->mutex_);

	if (m_Tried)
	{
		return m_Handle
			? lazy_sink_state::opened
			: lazy_sink_state::failed;
	}
	else
	{
		return lazy_sink_state::nothing_logged;
	}
}

template<typename Mutex>
void lazy_file_sink<Mutex>::sink_it_(const spdlog::details::log_msg &msg)
{
	open();

	if (m_Handle)
	{
		spdlog::memory_buf_t formatted;
		this->formatter_->format(msg, formatted);

		rotateIfNeeded(formatted.size());
		if (m_Handle)
		{
			write(formatted);
		}
	}
}

template<typename Mutex>
void lazy_file_sink<Mutex>::flush_()
{
	if (m_Handle)
	{
		if (!FlushFileBuffers(m_Handle.get()))
		{
			LastErrorHandle(spdlog::level::trace, L"Failed to flush log file.");
		}
	}
}

template<typename Mutex>
void lazy_file_sink<Mutex>::open()
{
	if (!std::exchange(m_Tried, true))
	{
		std::error_code err;
		if (m_File.has_parent_path())
		{
			std::filesystem::create_directories(m_File.parent_path(), err);
		}

		if (!err)
		{
			// Rotate on startup if existing file already exceeded the cap
			if (m_MaxBytes > 0)
			{
				const auto existingSize = std::filesystem::file_size(m_File, err);
				if (!err && existingSize >= m_MaxBytes)
				{
					auto prevPath = m_File;
					prevPath.replace_extension(L".prev.log");
					MoveFileExW(m_File.c_str(), prevPath.c_str(), MOVEFILE_REPLACE_EXISTING);
				}
				err.clear();
			}

			m_Handle.reset(CreateFileW(
				m_File.c_str(),
				FILE_APPEND_DATA | SYNCHRONIZE,
				FILE_SHARE_READ | FILE_SHARE_WRITE,
				nullptr,
				OPEN_ALWAYS,
				FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
				nullptr));

			if (m_Handle)
			{
				LARGE_INTEGER fileSize{};
				if (GetFileSizeEx(m_Handle.get(), &fileSize) && fileSize.QuadPart >= 0)
				{
					m_CurrentBytes = static_cast<std::uint64_t>(fileSize.QuadPart);
				}
				else
				{
					m_CurrentBytes = 0;
				}

				if (m_CurrentBytes == 0)
				{
					write(UTF8_BOM);
				}
			}
			else
			{
				LastErrorHandle(spdlog::level::trace, L"Failed to open log file. Logs won't be available during this session.");
			}
		}
		else
		{
			StdErrorCodeHandle(err, spdlog::level::trace, L"Failed to create log directory. Logs won't be available during this session.");
		}
	}
}

template<typename Mutex>
void lazy_file_sink<Mutex>::rotateIfNeeded(std::uint64_t incomingBytes)
{
	if (m_MaxBytes == 0 || m_CurrentBytes + incomingBytes <= m_MaxBytes)
	{
		return;
	}

	m_Handle.reset();
	auto prevPath = m_File;
	prevPath.replace_extension(L".prev.log");
	MoveFileExW(m_File.c_str(), prevPath.c_str(), MOVEFILE_REPLACE_EXISTING);

	m_Handle.reset(CreateFileW(
		m_File.c_str(),
		FILE_APPEND_DATA | SYNCHRONIZE,
		FILE_SHARE_READ | FILE_SHARE_WRITE,
		nullptr,
		CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
		nullptr));

	m_CurrentBytes = 0;
	if (m_Handle)
	{
		write(UTF8_BOM);
	}
}

template<typename Mutex>
template<typename T>
void lazy_file_sink<Mutex>::write(const T &thing)
{
	DWORD bytesWritten = 0;
	if (WriteFile(m_Handle.get(), thing.data(), wil::safe_cast<DWORD>(thing.size()), &bytesWritten, nullptr))
	{
		m_CurrentBytes += bytesWritten;
	}
}

template class lazy_file_sink<std::mutex>;
