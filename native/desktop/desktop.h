#pragma once

#include <filesystem>

namespace fast_chunk {

// Open the graphical application. The arguments may set the memory of the engine, such as -Xmx4G.
int runDesktop(int argc, std::filesystem::path::value_type** argv);
bool isDesktopLaunch(int argc, std::filesystem::path::value_type** argv);

} // namespace fast_chunk
