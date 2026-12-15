#pragma once

#include <filesystem>

namespace fast_chunk {

int runPortableCli(int argc, std::filesystem::path::value_type** argv);

} // namespace fast_chunk
