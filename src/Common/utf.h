#pragma once

// UTF-8 <-> wide-string conversion helpers replacing boost::nowide.
// wchar_t is UTF-16 on Windows and UTF-32 on Linux/Android; both are handled.

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace utf
{
namespace detail
{
constexpr std::uint32_t kReplacementChar = 0xFFFD;

inline void push_codepoint(std::wstring& out, std::uint32_t cp)
{
	if (sizeof(wchar_t) == 2)
	{
		if (cp >= 0x10000)
		{
			cp -= 0x10000;
			out.push_back((wchar_t)(0xD800 | (cp >> 10)));
			out.push_back((wchar_t)(0xDC00 | (cp & 0x3FF)));
		}
		else
			out.push_back((wchar_t)cp);
	}
	else
		out.push_back((wchar_t)cp);
}

inline bool decode_next(std::string_view& input, std::uint32_t& cp)
{
	if (input.empty())
		return false;
	const std::uint8_t c0 = (std::uint8_t)input[0];
	size_t len;
	std::uint32_t value;
	if (c0 < 0x80)
	{
		len = 1;
		value = c0;
	}
	else if ((c0 & 0xE0) == 0xC0)
	{
		len = 2;
		value = c0 & 0x1F;
	}
	else if ((c0 & 0xF0) == 0xE0)
	{
		len = 3;
		value = c0 & 0x0F;
	}
	else if ((c0 & 0xF8) == 0xF0)
	{
		len = 4;
		value = c0 & 0x07;
	}
	else
	{
		input.remove_prefix(1);
		cp = kReplacementChar;
		return true;
	}
	if (input.size() < len)
	{
		input.remove_prefix(input.size());
		cp = kReplacementChar;
		return true;
	}
	for (size_t i = 1; i < len; ++i)
	{
		if (((std::uint8_t)input[i] & 0xC0) != 0x80)
		{
			input.remove_prefix(i);
			cp = kReplacementChar;
			return true;
		}
		value = (value << 6) | ((std::uint8_t)input[i] & 0x3F);
	}
	input.remove_prefix(len);
	cp = value;
	return true;
}
} // namespace detail

inline std::wstring widen(std::string_view input)
{
	std::wstring result;
	result.reserve(input.size());
	std::uint32_t cp;
	while (detail::decode_next(input, cp))
		detail::push_codepoint(result, cp);
	return result;
}

inline std::string narrow(std::wstring_view input)
{
	std::string result;
	result.reserve(input.size());
	for (size_t i = 0; i < input.size(); ++i)
	{
		std::uint32_t cp = (std::uint32_t)input[i];
		if (sizeof(wchar_t) == 2)
		{
			if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < input.size() && input[i + 1] >= 0xDC00 && input[i + 1] <= 0xDFFF)
			{
				cp = 0x10000 + ((cp - 0xD800) << 10) + ((std::uint32_t)input[i + 1] - 0xDC00);
				++i;
			}
			else if (cp >= 0xD800 && cp <= 0xDFFF)
			{
				cp = detail::kReplacementChar;
			}
		}
		if (cp < 0x80)
			result.push_back((char)cp);
		else if (cp < 0x800)
		{
			result.push_back((char)(0xC0 | (cp >> 6)));
			result.push_back((char)(0x80 | (cp & 0x3F)));
		}
		else if (cp < 0x10000)
		{
			result.push_back((char)(0xE0 | (cp >> 12)));
			result.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
			result.push_back((char)(0x80 | (cp & 0x3F)));
		}
		else
		{
			result.push_back((char)(0xF0 | (cp >> 18)));
			result.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
			result.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
			result.push_back((char)(0x80 | (cp & 0x3F)));
		}
	}
	return result;
}

// boost::nowide style overload: widen from an explicit (pointer, size) pair
inline std::wstring widen(const char* data, size_t size)
{
	return widen(std::string_view(data, size));
}

// boost::nowide style overload: writes into a caller-provided buffer, returns
// dst on success and nullptr if the buffer is too small or src is null.
inline wchar_t* widen(wchar_t* dst, size_t dstSize, const char* src)
{
	if (!dst || !src)
		return nullptr;
	const std::wstring converted = widen(std::string_view(src));
	if (converted.size() + 1 > dstSize)
		return nullptr;
	std::memcpy(dst, converted.data(), converted.size() * sizeof(wchar_t));
	dst[converted.size()] = L'\0';
	return dst;
}
} // namespace utf
