#pragma once

#include <istream>
#include <streambuf>
#include <unistd.h>

// Minimal istream over a POSIX file descriptor, replacing the
// boost::iostreams file_descriptor_source stream that was used before.
class FdStreamBuf : public std::streambuf
{
  public:
	explicit FdStreamBuf(int fd, bool closeOnDestruct = true)
		: m_fd(fd), m_close(closeOnDestruct) {}

	~FdStreamBuf() override
	{
		if (m_close && m_fd >= 0)
			close(m_fd);
	}

	bool IsOpen() const { return m_fd >= 0; }

  protected:
	int_type underflow() override
	{
		if (m_fd < 0)
			return traits_type::eof();
		ssize_t bytesRead = read(m_fd, m_buffer, sizeof(m_buffer));
		if (bytesRead <= 0)
			return traits_type::eof();
		setg(m_buffer, m_buffer, m_buffer + bytesRead);
		return traits_type::to_int_type(*gptr());
	}

  private:
	static constexpr size_t kBufferSize = 4096;
	char m_buffer[kBufferSize];
	int m_fd;
	bool m_close;
};

class FdStream : private FdStreamBuf, public std::istream
{
  public:
	explicit FdStream(int fd)
		: FdStreamBuf(fd), std::istream(this) {}

	bool IsValid()
	{
		return IsOpen();
	}
};
