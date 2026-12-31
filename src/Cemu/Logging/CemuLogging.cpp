#include "CemuLogging.h"
#include "WyLogTxn.h"
#include "Common/precompiled.h"
#include "util/helpers/helpers.h"
#include "config/CemuConfig.h"
#include "config/ActiveSettings.h"
#include "config/LaunchSettings.h"

#include <mutex>
#include <condition_variable>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <system_error>
#include <algorithm>
#include <string>
#include <fstream>
#include <exception>
#if BOOST_PLAT_ANDROID
#include <sys/system_properties.h>
#endif

#include <fmt/printf.h>

uint64 s_loggingFlagMask = cemuLog_getFlag(LogType::Force);

class LoggingDispatcher
{
  private:
	static inline class DefaultLoggingCallbacks : public LoggingCallbacks
	{
	} s_defaultCallbacks;

	LoggingCallbacks* m_loggingCallbacks = &s_defaultCallbacks;
	std::shared_mutex m_mutex;

  public:
	void Log(std::string_view filter, std::string_view message)
	{
		std::shared_lock lock(m_mutex);
		m_loggingCallbacks->Log(filter, message);
	}

	void Log(std::string_view message)
	{
		Log("", message);
	}

	void Log(std::string_view filter, std::wstring_view message)
	{
		std::shared_lock lock(m_mutex);
		m_loggingCallbacks->Log(filter, message);
	}

	void Log(std::wstring_view message)
	{
		Log("", message);
	}

	void setCallbacks(LoggingCallbacks* loggingCallbacks)
	{
		std::unique_lock lock(m_mutex);
		cemu_assert_debug(m_loggingCallbacks == &s_defaultCallbacks);
		m_loggingCallbacks = loggingCallbacks;
	}

	void clearCallbacks()
	{
		std::unique_lock lock(m_mutex);
		cemu_assert_debug(m_loggingCallbacks != &s_defaultCallbacks);
		m_loggingCallbacks = &s_defaultCallbacks;
	}
} s_loggingDispatcher;

void cemuLog_setCallbacks(LoggingCallbacks* loggingCallbacks)
{
	s_loggingDispatcher.setCallbacks(loggingCallbacks);
}

void cemuLog_clearCallbacks()
{
	s_loggingDispatcher.clearCallbacks();
}

struct _LogContext
{
	std::condition_variable_any log_condition;
	std::recursive_mutex log_mutex;
	std::ofstream file_stream;
	std::vector<std::string> text_cache;
	std::thread log_writer;
	std::atomic<bool> threadRunning = false;
	// Guarded by log_mutex. Once writerStarted is true, only the writer thread touches file_stream / rotation state.
	bool writerStarted = false;
	bool degraded = false;
	uint64 bytesWritten = 0;

	~_LogContext()
	{
		// safely shut down the log writer thread
		threadRunning.store(false);
		if (log_writer.joinable())
		{
			log_condition.notify_one();
			log_writer.join();
		}
	}
}LogContext;

static constexpr uint64 kWyMaxLogFileBytes = 8ull * 1024ull * 1024ull;
static constexpr uint64 kWyMaxLogLineBytes = kWyMaxLogFileBytes - 256ull; // reserve room for rotation marker

static void cemuLog_reportStderr(const std::string& text)
{
	// Rate limited so a persistent filesystem error cannot flood stderr.
	static auto s_last = std::chrono::steady_clock::time_point{};
	static uint32 s_suppressed = 0;
	const auto now = std::chrono::steady_clock::now();
	if (s_last.time_since_epoch().count() == 0 || (now - s_last) >= std::chrono::seconds(60))
	{
		if (s_suppressed != 0)
			std::fprintf(stderr, "[CemuLog] (%u similar errors suppressed)\n", s_suppressed);
		std::fprintf(stderr, "[CemuLog] %s\n", text.c_str());
		s_last = now;
		s_suppressed = 0;
	}
	else
	{
		s_suppressed++;
	}
}

static bool cemuLog_preserveOversizeTail(const fs::path& path, const fs::path& backupPath, uint64 fileSize)
{
	wy_log_txn::RealFileOps ops;
	return wy_log_txn::PreserveOversizeTail(ops, path, backupPath, fileSize, kWyMaxLogFileBytes,
		[](const std::string& text) { cemuLog_reportStderr(text); });
}

// Must only be called by the single writer thread, or by cemuLog_createLogFile before the writer starts.
// On failure the writer is marked degraded; any failure notification is logged by the caller.
static bool cemuLog_rotateLogFile(uint64 prevBytes)
{
	wy_log_txn::RealFileOps ops;
	ops.stream = &LogContext.file_stream;
	std::string error;
	const bool ok = wy_log_txn::RotateLogFile(ops, cemuLog_GetLogFilePath(), prevBytes, LogContext.bytesWritten, error,
		[](const std::string& text) { cemuLog_reportStderr(text); });
	if (!ok)
	{
		LogContext.degraded = true;
		cemuLog_reportStderr(error);
	}
	return ok;
}

static void cemuLog_writeCompleteLine(const std::string& rawLine)
{
	if (LogContext.degraded)
		return;
	std::string line = rawLine;
	if (line.size() > kWyMaxLogLineBytes)
	{
		const std::string suffix = "...[TRUNCATED]\n";
		line.resize((size_t)(kWyMaxLogLineBytes - suffix.size()));
		line += suffix;
	}
	if (LogContext.bytesWritten + line.size() > kWyMaxLogFileBytes)
	{
		if (!cemuLog_rotateLogFile(LogContext.bytesWritten))
			return;
	}
	LogContext.file_stream.write(line.data(), (std::streamsize)line.size());
	if (LogContext.file_stream.fail())
	{
		LogContext.degraded = true;
		cemuLog_reportStderr("log write failed");
		return;
	}
	LogContext.bytesWritten += (uint64)line.size();
}

std::atomic<uint32> cemuLog_spamEnabled{ 0 }; // OE350c: default off, see CemuLogging.h

const std::map<LogType, std::string> g_logging_window_mapping
{
	{LogType::UnsupportedAPI,     "Unsupported API calls"},
	{LogType::APIErrors, 		  "Invalid API usage"},
	{LogType::CoreinitLogging,    "Coreinit Logging"},
	{LogType::CoreinitFile,       "Coreinit File-Access"},
	{LogType::CoreinitThreadSync, "Coreinit Thread-Synchronization"},
	{LogType::CoreinitMem,        "Coreinit Memory"},
	{LogType::CoreinitMP,         "Coreinit MP"},
	{LogType::CoreinitThread,     "Coreinit Thread"},
	{LogType::NN_NFP,             "nn::nfp"},
	{LogType::NN_FP,              "nn::fp"},
	{LogType::NN_BOSS,            "nn::boss"},
	{LogType::GX2,                "GX2"},
	{LogType::SoundAPI,           "Audio"},
	{LogType::InputAPI,           "Input"},
	{LogType::Socket,             "Socket"},
	{LogType::Save,               "Save"},
	{LogType::H264,               "H264"},
	{LogType::NFC,                "NFC"},
	{LogType::NTAG,               "NTAG"},
	{LogType::PRUDP,              "PRUDP"},
	{LogType::SWKBD,              "SWKBD"},
	{LogType::DSUProvider,        "DSU client"},
	{LogType::Patches,            "Graphic pack patches"},
	{LogType::TextureCache,       "Texture cache"},
	{LogType::TextureReadback,    "Texture readback"},
	{LogType::OpenGLLogging,      "OpenGL debug output"},
	{LogType::VulkanValidation,   "Vulkan validation layer"},
};

bool cemuLog_advancedPPCLoggingEnabled()
{
	return GetConfig().advanced_ppc_logging;
}

void cemuLog_thread()
{
	SetThreadName("cemuLog_thread");
	std::string pendingLine;
	bool pendingDropped = false;
	auto flushPendingLine = [&]() {
		if (!pendingLine.empty())
		{
			if (pendingDropped)
			{
				cemuLog_writeCompleteLine("[LOG] dropped oversize record\n");
				pendingDropped = false;
			}
			else
			{
				if (pendingLine.back() != '\n')
					pendingLine.push_back('\n');
				cemuLog_writeCompleteLine(pendingLine);
			}
			pendingLine.clear();
		}
	};
	while (true)
	{
		std::unique_lock lock(LogContext.log_mutex);
		while (LogContext.text_cache.empty())
		{
			LogContext.log_condition.wait(lock);
			if (!LogContext.threadRunning.load(std::memory_order::relaxed))
			{
				lock.unlock();
				flushPendingLine();
				return;
			}
		}

		std::vector<std::string> cache_copy;
		cache_copy.swap(LogContext.text_cache); // fast copy & clear
		lock.unlock();

		if (LogContext.degraded)
		{
			// Disk output is stopped for this run; drain the queue without formatting, writing or flushing.
			cemuLog_reportStderr("log writer degraded: dropping queued log records");
			continue;
		}

		for (const auto& entry : cache_copy)
		{
			if (LogContext.degraded)
				break;
			size_t offset = 0;
			while (offset < entry.size())
			{
				const size_t nl = entry.find('\n', offset);
				if (nl == std::string::npos)
				{
					if (!pendingDropped)
					{
						const size_t remaining = (size_t)(kWyMaxLogLineBytes - std::min<uint64>(pendingLine.size(), kWyMaxLogLineBytes));
						const size_t chunk = entry.size() - offset;
						if (chunk > remaining)
						{
							pendingLine.clear();
							pendingDropped = true;
						}
						else
						{
							pendingLine.append(entry, offset, chunk);
						}
					}
					break;
				}
				if (!pendingDropped)
				{
					const size_t chunk = nl - offset + 1;
					if (pendingLine.size() + chunk > kWyMaxLogLineBytes)
					{
						pendingLine.clear();
						pendingDropped = true;
					}
					else
					{
						pendingLine.append(entry, offset, chunk);
					}
				}
				if (pendingDropped)
				{
					pendingLine.clear();
					cemuLog_writeCompleteLine("[LOG] dropped oversize record\n");
					pendingDropped = false;
				}
				else
				{
					cemuLog_writeCompleteLine(pendingLine);
					pendingLine.clear();
				}
				offset = nl + 1;
			}
		}

		if (!LogContext.degraded)
		{
			LogContext.file_stream.flush();
			if (LogContext.file_stream.fail())
			{
				LogContext.degraded = true;
				cemuLog_reportStderr("log flush failed");
			}
		}
	}
}

fs::path cemuLog_GetLogFilePath()
{
    return ActiveSettings::GetUserDataPath("log.txt");
}

void cemuLog_createLogFile(bool triggeredByCrash)
{
	std::unique_lock lock(LogContext.log_mutex);
	if (LogContext.writerStarted)
		return; // single owner: once writer is published, never touch file_stream/thread from callers

#if BOOST_PLAT_ANDROID
	// OE350c: debug.andwellu.logspam=1 re-enables the high-frequency OE349 debug logs
	{
		char spamProp[PROP_VALUE_MAX] = { 0 };
		if (__system_property_get("debug.andwellu.logspam", spamProp) > 0)
			cemuLog_spamEnabled.store((uint32)atoi(spamProp), std::memory_order::relaxed);
	}
#endif

	const auto path = cemuLog_GetLogFilePath();
	fs::path backupPath = path;
	backupPath += ".1";
	bool startupRotated = false;
	bool startupTailFailed = false;
	uint64 previousSize = 0;
	uint64 backupTailSize = 0;
	bool truncateCurrent = false;
	{
		std::error_code ec;
		const auto existingSize = fs::file_size(path, ec);
		if (!ec && existingSize >= kWyMaxLogFileBytes)
		{
			previousSize = (uint64)existingSize;
			startupRotated = true;
			if (cemuLog_preserveOversizeTail(path, backupPath, previousSize))
			{
				std::error_code ecBackup;
				const auto bsz = fs::file_size(backupPath, ecBackup);
				if (!ecBackup)
					backupTailSize = (uint64)bsz;
				truncateCurrent = true;
			}
			else
			{
				// Never move the oversize original into .1 or append to it. Leave it untouched and stop disk output.
				startupTailFailed = true;
			}
		}
	}

	bool openOk = false;
	if (!startupTailFailed)
	{
		LogContext.file_stream.clear();
		LogContext.file_stream.open(path, std::ios::out | std::ios::binary |
			(truncateCurrent ? std::ios::trunc : std::ios::app));
		if (!LogContext.file_stream.is_open() || LogContext.file_stream.fail())
		{
			cemuLog_reportStderr("startup: cannot open log file " + path.string() + "; logging disabled for this run");
			LogContext.degraded = true;
			LogContext.file_stream.close();
		}
		else
		{
			openOk = true;
			LogContext.bytesWritten = 0;
			std::error_code ec;
			const auto existingSize = fs::file_size(path, ec);
			if (!ec)
				LogContext.bytesWritten = (uint64)existingSize;
		}
	}
	else
	{
		LogContext.degraded = true;
		cemuLog_reportStderr("startup: oversize log preserved untouched at " + path.string() + " (tail preservation failed); logging disabled for this run");
	}

	if (openOk && startupRotated && truncateCurrent)
	{
		const std::string marker = "[LOG] startup rotated previous_size=" + std::to_string(previousSize) +
			" backup_size=" + std::to_string(backupTailSize) + "\n";
		LogContext.file_stream.write(marker.data(), (std::streamsize)marker.size());
		if (LogContext.file_stream.fail())
		{
			cemuLog_reportStderr("startup rotation marker write failed; logging disabled for this run");
			LogContext.degraded = true;
		}
		else
		{
			LogContext.bytesWritten += (uint64)marker.size();
			LogContext.file_stream.flush();
			if (LogContext.file_stream.fail())
			{
				cemuLog_reportStderr("startup rotation marker flush failed; logging disabled for this run");
				LogContext.degraded = true;
			}
		}
	}

	// Always start the single writer so the queue is drained even when disk output is degraded.
	LogContext.threadRunning.store(true);
	try
	{
		LogContext.log_writer = std::thread(cemuLog_thread);
		LogContext.writerStarted = true;
	}
	catch (const std::exception& e)
	{
		cemuLog_reportStderr(std::string("failed to start log writer: ") + e.what());
		LogContext.threadRunning.store(false);
		LogContext.file_stream.close();
	}
	lock.unlock();
}

void cemuLog_writeLineToLog(std::string_view text, bool date, bool new_line)
{
	std::unique_lock lock(LogContext.log_mutex);

	if (date)
	{
		const auto now = std::chrono::system_clock::now();
		const auto temp_time = std::chrono::system_clock::to_time_t(now);
		const auto& time = *std::localtime(&temp_time);

		auto time_str = fmt::format("[{:02d}:{:02d}:{:02d}.{:03d}] ", time.tm_hour, time.tm_min, time.tm_sec,
			std::chrono::duration_cast<std::chrono::milliseconds>(now - std::chrono::time_point_cast<std::chrono::seconds>(now)).count());

		LogContext.text_cache.emplace_back(std::move(time_str));
	}

	LogContext.text_cache.emplace_back(text);

	if (new_line)
		LogContext.text_cache.emplace_back("\n");

	lock.unlock();
	LogContext.log_condition.notify_one();
}

bool cemuLog_log(LogType type, std::string_view text)
{
	if (!cemuLog_isLoggingEnabled(type))
		return false;

	if (LaunchSettings::Verbose())
		std::cout << text << std::endl;

	cemuLog_writeLineToLog(text);

	const auto it = std::find_if(g_logging_window_mapping.cbegin(), g_logging_window_mapping.cend(),
		[type](const auto& entry) { return entry.first == type; });
	if (it == g_logging_window_mapping.cend())
		s_loggingDispatcher.Log(text);
	else
		s_loggingDispatcher.Log(it->second, text);

	return true;
}

bool cemuLog_log(LogType type, std::u8string_view text)
{
	std::basic_string_view<char> s((char*)text.data(), text.size());
	return cemuLog_log(type, s);
}

void cemuLog_logHexDump(LogType type, const void* data, size_t size, size_t lineSize)
{
	const uint8* dataU8 = static_cast<const uint8*>(data);
	std::vector<char> hexLine;
	hexLine.resize(6 + lineSize * 3 + 1, ' ');
	for (size_t i = 0; i < size; i += lineSize)
	{
		sprintf(hexLine.data(), "%04X: ", (int)i);
		size_t remainingSize = std::min<size_t>(lineSize, size - i);
		for (size_t j=0; j<remainingSize; j++)
			sprintf(hexLine.data() + 6 + j * 3, "%02X ", dataU8[j]);
		dataU8 += remainingSize;
		if (remainingSize == lineSize)
			hexLine.resize(6 + remainingSize * 3 + 1);
		cemuLog_log(type, hexLine.data());
	}
}

void cemuLog_waitForFlush()
{
	cemuLog_createLogFile(false);
	std::unique_lock lock(LogContext.log_mutex);
	while(!LogContext.text_cache.empty())
	{
		lock.unlock();
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
		std::this_thread::yield();
		lock.lock();
	}
}

// used to atomically write multiple lines to the log
std::unique_lock<decltype(LogContext.log_mutex)> cemuLog_acquire()
{
	return std::unique_lock(LogContext.log_mutex);
}

void cemuLog_setActiveLoggingFlags(uint64 flagMask)
{
	s_loggingFlagMask = flagMask | cemuLog_getFlag(LogType::Force);
}
