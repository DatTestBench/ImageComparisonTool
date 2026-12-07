#include "Core/Log.h"

#include <cstdio>
#include <print>

namespace
{

std::vector<std::string> & Lines()
{
	static std::vector<std::string> lines;
	return lines;
}

}  // namespace

void LogLine(std::string line)
{
	std::println("{}", line);
	fflush(stdout);

	auto& lines = Lines();
	if (lines.size() >= 500)
		lines.erase(lines.begin(), lines.begin() + 100);
	lines.push_back(std::move(line));
}

const std::vector<std::string> & LogLines() { return Lines(); }
