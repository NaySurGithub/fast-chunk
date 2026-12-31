#pragma once

#include <filesystem>
#include <iosfwd>

namespace fast_chunk {

enum class ArchiveKind { unknown, zip, tar };

// Recognize an archive by its content. Only Brotli needs the file name, since it has no signature.
ArchiveKind detectArchive(const std::filesystem::path& input);

// Extract the world in a tar archive, which may be compressed with GZIP or Brotli, and report the percentage of
// files. Returns false if the archive does not hold a world.
bool extractTarWorld(const std::filesystem::path& input, const std::filesystem::path& output, std::ostream& progress);

} // namespace fast_chunk
