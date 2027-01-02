#include "log.hpp"
#include <chrono>
#include <debugapi.h>
#include <spdlog/spdlog.h>
#include <spdlog/sinks/msvc_sink.h>
#include <spdlog/logger.h>
#include "winrt.hpp"

#include "appinfo.hpp"
#include "shared/app_paths.hpp"
#include "error/error.hpp"
#include "error/winrt.hpp"
#include "error/std.hpp"

std::atomic<Log::InitStatus> Log::s_LogInitStatus = Log::InitStatus::NotInitialized;
std::weak_ptr<lazy_file_sink_mt> Log::s_LogSink;

std::filesystem::path Log::GetPath(const std::optional<std::filesystem::path> &storageFolder)
{
	if (storageFolder)
	{
		return *storageFolder / L"TempState" / L"zeno.log";
	}
	return zeno::shared::AppPaths::GetLogFilePath();
}

void Log::LogErrorHandler(const std::string &message)
{
	if (IsDebuggerPresent())
	{
		static std::atomic_size_t counter = 0;
		OutputDebugStringA(std::format("[*** LOG ERROR {:04} ***] {}\n", counter++, message).c_str());
	}
}

bool Log::IsInitialized() noexcept
{
	return s_LogInitStatus == InitStatus::Initialized;
}

std::shared_ptr<lazy_file_sink_mt> Log::GetSink() noexcept
{
	if (IsInitialized())
	{
		return s_LogSink.lock();
	}
	else
	{
		return nullptr;
	}
}

void Log::Initialize(const std::optional<std::filesystem::path> &storageFolder)
{
	auto expected = InitStatus::NotInitialized;
	if (s_LogInitStatus.compare_exchange_strong(expected, InitStatus::Initializing))
	{
		auto defaultLogger = std::make_shared<spdlog::logger>("", std::make_shared<spdlog::sinks::windebug_sink_st>());

		if (auto path = GetPath(storageFolder); !path.empty())
		{
			auto fileLog = std::make_shared<lazy_file_sink_mt>(std::move(path));
#ifdef _DEBUG
			fileLog->set_level(spdlog::level::debug);
#else
			// Lightweight lifecycle & error logging (zero per-frame / per-second hot-path writes)
			fileLog->set_level(spdlog::level::info);
#endif
			s_LogSink = fileLog;

			defaultLogger->sinks().push_back(std::move(fileLog));
		}

		// Local wall-clock timestamp for easy troubleshooting: [YYYY-MM-DD HH:MM:SS.mmm] [level] msg
		spdlog::set_formatter(std::make_unique<spdlog::pattern_formatter>("[%Y-%m-%d %H:%M:%S.%e] [%l] %v", spdlog::pattern_time_type::local));
#ifdef _DEBUG
		spdlog::set_level(spdlog::level::trace);
#else
		spdlog::set_level(IsDebuggerPresent() ? spdlog::level::trace : spdlog::level::info);
#endif
		// Only auto-flush on warn/err/critical; normal info lines stay buffered until warn or clean shutdown
		spdlog::flush_on(spdlog::level::warn);
		spdlog::set_error_handler(LogErrorHandler);
		spdlog::initialize_logger(defaultLogger);
		spdlog::set_default_logger(std::move(defaultLogger));

		s_LogInitStatus = InitStatus::Initialized;
	}
}

void Log::Flush() noexcept
{
	if (IsInitialized())
	{
		if (auto logger = spdlog::default_logger())
		{
			logger->flush();
		}
	}
}

void Log::Shutdown() noexcept
{
	if (IsInitialized())
	{
		Flush();
		spdlog::shutdown();
		s_LogInitStatus = InitStatus::NotInitialized;
	}
}
