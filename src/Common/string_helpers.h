#pragma once

// Minimal replacements for the boost::algorithm string helpers that were used
// by the engine (iequals/iends_with/...). All comparisons are ASCII
// case-insensitive, which matches how the engine used them.

#include <string>
#include <string_view>

namespace str
{
inline char ascii_lower(char c)
{
	return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

inline bool equals(std::string_view a, std::string_view b)
{
	return a == b;
}

inline bool iequals(std::string_view a, std::string_view b)
{
	if (a.size() != b.size())
		return false;
	for (size_t i = 0; i < a.size(); ++i)
	{
		if (ascii_lower(a[i]) != ascii_lower(b[i]))
			return false;
	}
	return true;
}

inline bool starts_with(std::string_view input, std::string_view test)
{
	return input.starts_with(test);
}

inline bool istarts_with(std::string_view input, std::string_view test)
{
	if (input.size() < test.size())
		return false;
	return iequals(input.substr(0, test.size()), test);
}

inline bool ends_with(std::string_view input, std::string_view test)
{
	return input.ends_with(test);
}

inline bool iends_with(std::string_view input, std::string_view test)
{
	if (input.size() < test.size())
		return false;
	return iequals(input.substr(input.size() - test.size()), test);
}

inline bool contains(std::string_view input, std::string_view test)
{
	return input.find(test) != std::string_view::npos;
}

inline bool icontains(std::string_view input, std::string_view test)
{
	if (test.empty())
		return true;
	if (input.size() < test.size())
		return false;
	for (size_t i = 0; i + test.size() <= input.size(); ++i)
	{
		if (iequals(input.substr(i, test.size()), test))
			return true;
	}
	return false;
}
} // namespace str
