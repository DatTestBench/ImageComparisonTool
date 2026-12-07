#pragma once

#include <filesystem>
#include <string>
#include <string_view>

// The app keeps paths as UTF-8 in std::string. These convert to and from std::filesystem::path, whose char8_t
// interface doesn't convert implicitly to char.

inline std::filesystem::path Utf8ToPath(std::string_view utf8)
{
	return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

inline std::string PathToUtf8(const std::filesystem::path& path)
{
	const std::u8string utf8 = path.u8string();
	return std::string(utf8.begin(), utf8.end());
}

inline std::string GenericPathToUtf8(const std::filesystem::path& path)
{
	const std::u8string utf8 = path.generic_u8string();
	return std::string(utf8.begin(), utf8.end());
}
