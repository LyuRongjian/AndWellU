#pragma once

// F16 P0: transactional helpers for the ordinary log file.
// The same templates are compiled into CemuLogging.cpp and into the standalone
// fault-injection test binary, so failure handling is tested on the production
// state machine rather than on a copy of it.

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

namespace wy_log_txn
{

class RealFileOps
{
  public:
	std::ofstream* stream = nullptr;

	std::string flush()
	{
		if (!stream || !stream->is_open())
			return "stream not open";
		stream->flush();
		return stream->fail() ? "flush failed" : std::string();
	}

	std::string close()
	{
		if (!stream || !stream->is_open())
			return "stream not open";
		stream->close();
		return stream->fail() ? "close failed" : std::string();
	}

	std::string openTrunc(const std::filesystem::path& path)
	{
		if (!stream)
			return "no stream";
		stream->clear();
		stream->open(path, std::ios::out | std::ios::trunc | std::ios::binary);
		if (!stream->is_open() || stream->fail())
			return "open failed";
		return {};
	}

	std::string write(std::string_view text)
	{
		if (!stream || !stream->is_open())
			return "stream not open";
		stream->write(text.data(), (std::streamsize)text.size());
		return stream->fail() ? "write failed" : std::string();
	}

	std::string readAt(const std::filesystem::path& path, uint64_t start, uint64_t want, std::string& out, uint64_t& got)
	{
		std::ifstream in(path, std::ios::in | std::ios::binary);
		if (!in.is_open())
			return "open failed";
		in.seekg((std::streamoff)start, std::ios::beg);
		if (!in)
			return "seek failed";
		out.resize((size_t)want);
		in.read(out.data(), (std::streamsize)want);
		got = (uint64_t)in.gcount();
		if (in.bad())
			return "read error";
		out.resize((size_t)got);
		return {};
	}

	std::string exists(const std::filesystem::path& path, bool& out)
	{
		std::error_code ec;
		out = std::filesystem::exists(path, ec);
		return ec ? ec.message() : std::string();
	}

	std::string fileSize(const std::filesystem::path& path, uint64_t& out)
	{
		std::error_code ec;
		const auto sz = std::filesystem::file_size(path, ec);
		if (ec)
			return ec.message();
		out = (uint64_t)sz;
		return {};
	}

	std::string rename(const std::filesystem::path& from, const std::filesystem::path& to)
	{
		std::error_code ec;
		std::filesystem::rename(from, to, ec);
		return ec ? ec.message() : std::string();
	}

	std::string remove(const std::filesystem::path& path)
	{
		std::error_code ec;
		std::filesystem::remove(path, ec);
		return ec ? ec.message() : std::string();
	}

	std::string writeWhole(const std::filesystem::path& path, std::string_view data)
	{
		std::ofstream out(path, std::ios::out | std::ios::binary | std::ios::trunc);
		if (!out.is_open())
			return "open failed";
		out.write(data.data(), (std::streamsize)data.size());
		out.flush();
		if (!out.good())
		{
			out.close();
			return "write or flush failed";
		}
		out.close();
		if (out.fail())
			return "close failed";
		return {};
	}
};

template<typename Ops, typename Report>
bool PreserveOversizeTail(Ops& ops, const std::filesystem::path& path, const std::filesystem::path& backupPath,
	uint64_t fileSize, uint64_t maxBytes, Report&& report)
{
	const uint64_t want = std::min<uint64_t>(fileSize, maxBytes);
	const uint64_t start = fileSize > want ? fileSize - want : 0;
	std::string tail;
	uint64_t got = 0;
	std::string err = ops.readAt(path, start, want, tail, got);
	if (!err.empty() || got != want || tail.size() != (size_t)want)
		return false;

	if (start > 0)
	{
		// Drop the partial first line of the tail window so the backup starts on a line boundary.
		const size_t firstNl = tail.find('\n');
		if (firstNl == std::string::npos)
			tail.clear();
		else
			tail.erase(0, firstNl + 1);
	}
	const size_t lastNl = tail.rfind('\n');
	if (lastNl == std::string::npos)
		tail.clear();
	else
		tail.resize(lastNl + 1);
	if (tail.empty())
		tail = "[LOG] oversize tail contained no complete line\n";

	const std::filesystem::path tmpPath = backupPath.string() + ".tmp";
	const std::filesystem::path oldPath = backupPath.string() + ".old";
	bool exists = false;
	if (!ops.exists(tmpPath, exists).empty() || exists)
		return false;
	err = ops.writeWhole(tmpPath, tail);
	if (!err.empty())
	{
		(void)ops.remove(tmpPath);
		return false;
	}

	// Never clobber an unresolved older generation; leave it for explicit recovery.
	if (!ops.exists(oldPath, exists).empty() || exists)
	{
		(void)ops.remove(tmpPath);
		return false;
	}
	if (!ops.exists(backupPath, exists).empty())
	{
		(void)ops.remove(tmpPath);
		return false;
	}
	bool movedOld = false;
	if (exists)
	{
		err = ops.rename(backupPath, oldPath);
		if (!err.empty())
		{
			(void)ops.remove(tmpPath);
			return false;
		}
		movedOld = true;
	}
	err = ops.rename(tmpPath, backupPath);
	if (!err.empty())
	{
		if (movedOld)
		{
			const std::string restoreErr = ops.rename(oldPath, backupPath);
			if (!restoreErr.empty())
				report("preserve tail: previous backup restore failed; kept at " + oldPath.string() + " (" + restoreErr + ")");
		}
		(void)ops.remove(tmpPath);
		return false;
	}
	if (movedOld)
	{
		const std::string cleanErr = ops.remove(oldPath);
		if (!cleanErr.empty())
			report("preserve tail: failed to clean old backup " + oldPath.string() + " (" + cleanErr + ")");
	}
	return true;
}

template<typename Ops, typename Report>
bool RotateLogFile(Ops& ops, const std::filesystem::path& path, uint64_t prevBytes, uint64_t& bytesWritten,
	std::string& error, Report&& report)
{
	error.clear();
	std::string err = ops.flush();
	if (!err.empty())
	{
		error = "rotate pre-flush failed: " + err;
		return false;
	}
	err = ops.close();
	if (!err.empty())
	{
		error = "rotate pre-close failed: " + err;
		return false;
	}

	const std::filesystem::path backupPath = path.string() + ".1";
	const std::filesystem::path oldPath = backupPath.string() + ".old";
	bool exists = false;
	if (!ops.exists(oldPath, exists).empty() || exists)
	{
		error = "rotate refused: residual backup exists at " + oldPath.string();
		return false;
	}
	if (!ops.exists(backupPath, exists).empty())
	{
		error = "rotate failed: cannot query backup path";
		return false;
	}
	bool movedOld = false;
	if (exists)
	{
		err = ops.rename(backupPath, oldPath);
		if (!err.empty())
		{
			error = "rotate failed: cannot move previous backup aside: " + err;
			return false;
		}
		movedOld = true;
	}
	err = ops.rename(path, backupPath);
	if (!err.empty())
	{
		if (movedOld)
		{
			const std::string restoreErr = ops.rename(oldPath, backupPath);
			if (!restoreErr.empty())
				report("rotate: failed to restore previous backup from " + oldPath.string() + " (" + restoreErr + ")");
		}
		error = "rotate rename failed: " + err;
		return false;
	}

	err = ops.openTrunc(path);
	if (!err.empty())
	{
		// Only remove a zero-byte placeholder created by the failed open; never overwrite useful data.
		bool pathExists = false;
		bool canRestore = ops.exists(path, pathExists).empty();
		if (canRestore && pathExists)
		{
			uint64_t size = 0;
			canRestore = ops.fileSize(path, size).empty() && size == 0 && ops.remove(path).empty();
		}
		if (canRestore)
		{
			const std::string restoreErr = ops.rename(backupPath, path);
			if (restoreErr.empty())
			{
				if (movedOld)
				{
					const std::string oldErr = ops.rename(oldPath, backupPath);
					if (!oldErr.empty())
						report("rotate: previous log restored, but older backup kept at " + oldPath.string() + " (" + oldErr + ")");
				}
				error = "reopen after rotate failed: " + err + "; previous log restored";
				return false;
			}
			report("rotate: reopen failed and restore failed; backup kept at " + backupPath.string() + " (" + restoreErr + ")");
			error = "reopen after rotate failed: " + err + "; restore failed; backup kept at " + backupPath.string();
			return false;
		}
		report("rotate: reopen failed and automatic restore was unsafe; backup kept at " + backupPath.string());
		error = "reopen after rotate failed: " + err + "; backup kept at " + backupPath.string();
		return false;
	}

	const std::string marker = "[LOG] rotated previous_size=" + std::to_string(prevBytes) + "\n";
	err = ops.write(marker);
	if (!err.empty())
	{
		error = "rotate marker write failed: " + err + "; backup kept at " + backupPath.string();
		return false;
	}
	err = ops.flush();
	if (!err.empty())
	{
		error = "rotate marker flush failed: " + err + "; backup kept at " + backupPath.string();
		return false;
	}
	bytesWritten = (uint64_t)marker.size();
	if (movedOld)
	{
		const std::string cleanErr = ops.remove(oldPath);
		if (!cleanErr.empty())
			report("rotate: failed to clean old backup " + oldPath.string() + " (" + cleanErr + ")");
	}
	return true;
}

} // namespace wy_log_txn
