#pragma once

// F16 P0: bounded trace sink state machine.
// Compiled into LattePerformanceMonitor.cpp and the standalone fault test binary.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace wy_trace
{

struct State
{
	std::mutex mutex;
	FILE* file = nullptr;
	uint64_t bytes = 0;
	bool openFailed = false;
	bool finalized = false; // capped or I/O error: no further trace writes
	bool capped = false;
	bool ioError = false;
};

struct StopReport
{
	bool report = false;
	bool capped = false;
	std::string detail;
	uint64_t bytes = 0;
};

class RealFileOps
{
  public:
	size_t write(FILE* file, const void* data, size_t size)
	{
		return fwrite(data, 1, size, file);
	}
	long tell(FILE* file)
	{
		return ftell(file);
	}
	bool flush(FILE* file)
	{
		return fflush(file) == 0;
	}
	bool truncate(FILE* file, long pos)
	{
#if defined(_WIN32)
		return _chsize_s(_fileno(file), pos) == 0;
#else
		return ftruncate(fileno(file), pos) == 0;
#endif
	}
};

template<typename Ops>
static bool TryRollback(Ops& io, FILE* file, long pos, std::string& detail)
{
	if (pos < 0)
	{
		detail += "; rollback failed (position unavailable)";
		return false;
	}
	if (!io.flush(file))
	{
		detail += "; rollback flush failed";
		return false;
	}
	if (!io.truncate(file, pos))
	{
		detail += "; rollback truncate failed";
		return false;
	}
	return true;
}

template<typename Ops>
StopReport EmitLine(State& st, const std::string& line, uint64_t maxBytes, std::atomic<bool>& stopped, Ops& io)
{
	StopReport l;
	if (line.empty() || stopped.load(std::memory_order_relaxed))
		return l;
	{
		std::lock_guard<std::mutex> lk(st.mutex);
		if (!st.file || st.finalized)
			return l;
		if (line.size() > maxBytes || st.bytes + line.size() > maxBytes)
		{
			// Leave room for one complete, newline-terminated marker if it fits.
			const std::string marker = "[TRUNC] trace capped at " + std::to_string(maxBytes) + " bytes\n";
			if (st.bytes + marker.size() <= maxBytes)
			{
				const long markerPos = io.tell(st.file);
				const size_t written = io.write(st.file, marker.data(), marker.size());
				if (written == marker.size())
					st.bytes += written;
				else
				{
					std::string detail = "short write";
					TryRollback(io, st.file, markerPos, detail);
					st.ioError = true;
					st.finalized = true;
					stopped.store(true, std::memory_order_relaxed);
					l.report = true;
					l.detail = detail;
					l.bytes = st.bytes;
				}
			}
			if (!st.finalized)
			{
				if (!io.flush(st.file))
				{
					st.ioError = true;
					st.finalized = true;
					stopped.store(true, std::memory_order_relaxed);
					l.report = true;
					l.detail = "flush failed at cap";
					l.bytes = st.bytes;
				}
				else
				{
					st.capped = true;
					st.finalized = true;
					stopped.store(true, std::memory_order_relaxed);
					l.report = true;
					l.capped = true;
					l.bytes = st.bytes;
				}
			}
		}
		else
		{
			const long pos = io.tell(st.file);
			const size_t written = io.write(st.file, line.data(), line.size());
			if (written != line.size())
			{
				std::string detail = "short write";
				TryRollback(io, st.file, pos, detail);
				st.ioError = true;
				st.finalized = true;
				stopped.store(true, std::memory_order_relaxed);
				l.report = true;
				l.detail = detail;
				l.bytes = st.bytes;
			}
			else
			{
				st.bytes += written;
			}
		}
	}
	return l;
}

template<typename Ops>
StopReport Flush(State& st, std::atomic<bool>& stopped, Ops& io)
{
	StopReport l;
	{
		std::lock_guard<std::mutex> lk(st.mutex);
		if (!st.file || st.finalized)
			return l;
		if (!io.flush(st.file))
		{
			st.ioError = true;
			st.finalized = true;
			stopped.store(true, std::memory_order_relaxed);
			l.report = true;
			l.bytes = st.bytes;
		}
	}
	return l;
}

} // namespace wy_trace
