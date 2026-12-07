#pragma once

#include <format>
#include <string>
#include <utility>
#include <vector>

// Writes to stdout and keeps recent lines for the UI's log panel.
void LogLine(std::string line);
const std::vector<std::string> & LogLines();

template <class... Args>
void Log(std::format_string<Args...> format, Args&&... args)
{
	LogLine(std::format(format, std::forward<Args>(args)...));
}
