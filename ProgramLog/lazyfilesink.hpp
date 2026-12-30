#pragma once
#include "arch.h"
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <spdlog/details/null_mutex.h>
#include <spdlog/sinks/base_sink.h>
#include <string_view>
#include <type_traits>
#include <wil/resource.h>

#include "api.h"

enum class lazy_sink_state {
	opened = 0,
	nothing_logged = 1,
	failed = 2
};

template<typename Mutex>
class lazy_file_sink final : public spdlog::sinks::base_sink<Mutex> {
public:
	static constexpr std::uint64_t kDefaultMaxFileBytes = 512ULL * 1024ULL; // 512 KB cap

	explicit lazy_file_sink(std::filesystem::path path, std::uint64_t maxBytes = kDefaultMaxFileBytes)
		: m_File(std::move(path)), m_MaxBytes(maxBytes), m_CurrentBytes(0), m_Tried(false)
	{
	}

	const std::filesystem::path &file() const noexcept { return m_File; }

	PROGRAMLOG_API lazy_sink_state state();

protected:
	void sink_it_(const spdlog::details::log_msg &msg) override;
	void flush_() override;

private:
	std::filesystem::path m_File;
	std::uint64_t m_MaxBytes;
	std::uint64_t m_CurrentBytes;
	bool m_Tried;
	wil::unique_hfile m_Handle;

	void open();
	void rotateIfNeeded(std::uint64_t incomingBytes);

	template<typename T>
	void write(const T &thing);
};

using lazy_file_sink_mt = lazy_file_sink<std::mutex>;
using lazy_file_sink_st = lazy_file_sink<spdlog::details::null_mutex>;
