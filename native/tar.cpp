#include "tar.h"

#include <brotli/decode.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace fast_chunk {
namespace {

namespace fs = std::filesystem;
constexpr std::size_t blockSize = 512;
constexpr std::size_t bufferSize = 256 * 1024;

std::string lowerName(const fs::path& path) {
    const auto text = path.filename().u8string();
    std::string name(text.begin(), text.end());
    for (auto& ch : name) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    return name;
}

std::vector<std::uint8_t> readStart(const fs::path& path, std::size_t size) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Cannot open the archive");
    std::vector<std::uint8_t> bytes(size);
    file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
    bytes.resize(static_cast<std::size_t>(file.gcount()));
    return bytes;
}

bool isGzip(const std::vector<std::uint8_t>& start) {
    return start.size() >= 2 && start[0] == 0x1F && start[1] == 0x8B;
}

// The uncompressed content of an archive.
class Stream {
public:
    explicit Stream(const fs::path& path) : file_(path, std::ios::binary), input_(bufferSize), output_(bufferSize) {
        const auto name = lowerName(path);
        if (isGzip(readStart(path, 2))) {
            if (inflateInit2(&gzip_, 15 + 16) != Z_OK) throw std::runtime_error("Cannot start GZIP decompression");
            kind_ = Kind::gzip;
        } else if (name.ends_with(".br") || name.ends_with(".tbr")) {
            brotli_.reset(BrotliDecoderCreateInstance(nullptr, nullptr, nullptr));
            if (!brotli_) throw std::runtime_error("Cannot start Brotli decompression");
            kind_ = Kind::brotli;
        }
    }

    ~Stream() {
        if (kind_ == Kind::gzip) inflateEnd(&gzip_);
    }

    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    // Returns fewer bytes only at the end of the archive.
    std::size_t read(std::uint8_t* target, std::size_t size) {
        std::size_t copied = 0;
        while (copied < size) {
            if (position_ == available_ && !fill()) break;
            const auto count = std::min(size - copied, available_ - position_);
            std::copy_n(output_.begin() + static_cast<std::ptrdiff_t>(position_), count, target + copied);
            position_ += count;
            copied += count;
        }
        return copied;
    }

private:
    enum class Kind { plain, gzip, brotli };

    std::size_t readFile(std::vector<std::uint8_t>& target) {
        file_.read(reinterpret_cast<char*>(target.data()), static_cast<std::streamsize>(target.size()));
        return static_cast<std::size_t>(file_.gcount());
    }

    bool fill() {
        position_ = available_ = 0;
        if (kind_ == Kind::plain) {
            available_ = readFile(output_);
        } else if (kind_ == Kind::gzip) {
            while (available_ == 0) {
                if (gzip_.avail_in == 0) {
                    gzip_.next_in = input_.data();
                    gzip_.avail_in = static_cast<uInt>(readFile(input_));
                    if (gzip_.avail_in == 0) break;
                }
                gzip_.next_out = output_.data();
                gzip_.avail_out = static_cast<uInt>(output_.size());
                const auto status = inflate(&gzip_, Z_NO_FLUSH);
                available_ = output_.size() - gzip_.avail_out;
                if (status == Z_STREAM_END) inflateReset(&gzip_);
                else if (status != Z_OK) throw std::runtime_error("The archive holds damaged GZIP data");
            }
        } else {
            while (available_ == 0 && !BrotliDecoderIsFinished(brotli_.get())) {
                if (inputSize_ == 0) {
                    inputPosition_ = input_.data();
                    inputSize_ = readFile(input_);
                }
                const bool ended = inputSize_ == 0;
                auto* next = output_.data();
                auto space = output_.size();
                const auto status = BrotliDecoderDecompressStream(brotli_.get(), &inputSize_, &inputPosition_, &space, &next, nullptr);
                available_ = output_.size() - space;
                if (status == BROTLI_DECODER_RESULT_ERROR || (ended && available_ == 0)) {
                    throw std::runtime_error("The archive holds damaged Brotli data");
                }
            }
        }
        return available_ > 0;
    }

    std::ifstream file_;
    std::vector<std::uint8_t> input_, output_;
    std::size_t position_ = 0, available_ = 0;
    Kind kind_ = Kind::plain;
    z_stream gzip_{};
    std::unique_ptr<BrotliDecoderState, decltype(&BrotliDecoderDestroyInstance)> brotli_{nullptr, &BrotliDecoderDestroyInstance};
    const std::uint8_t* inputPosition_ = nullptr;
    std::size_t inputSize_ = 0;
};

struct Entry {
    std::string name;
    bool directory = false;
    bool file = false;
    std::uint64_t size = 0;
};

std::uint64_t number(const std::uint8_t* field, std::size_t size) {
    std::uint64_t value = 0;
    if (field[0] & 0x80) {
        // Large sizes are binary.
        for (std::size_t i = 0; i < size; ++i) value = value << 8 | (i == 0 ? field[i] & 0x7F : field[i]);
        return value;
    }
    for (std::size_t i = 0; i < size; ++i) {
        if (field[i] >= '0' && field[i] <= '7') value = value << 3 | static_cast<std::uint64_t>(field[i] - '0');
        else if (field[i] != ' ' || value != 0) break;
    }
    return value;
}

std::string text(const std::uint8_t* field, std::size_t size) {
    return {field, std::find(field, field + size, 0)};
}

// Visits every entry. The visitor receives the content of the files it asks for, and an empty view at the end.
using Content = std::function<void(const std::uint8_t*, std::size_t)>;
void visitEntries(const fs::path& path, const std::function<Content(const Entry&)>& visit) {
    Stream stream(path);
    std::array<std::uint8_t, blockSize> header;
    std::vector<std::uint8_t> buffer(bufferSize);
    std::map<std::string, std::string, std::less<>> extended, global;
    std::string longName;
    for (;;) {
        const auto count = stream.read(header.data(), header.size());
        if (count == 0 || std::ranges::all_of(header, [](auto byte) { return byte == 0; })) return;
        if (count != header.size()) throw std::runtime_error("The archive is truncated");
        std::uint64_t sum = 0;
        for (std::size_t i = 0; i < header.size(); ++i) sum += i >= 148 && i < 156 ? ' ' : header[i];
        if (number(&header[148], 8) != sum) throw std::runtime_error("The archive holds a damaged header");

        const auto kind = header[156];
        Entry entry{text(&header[0], 100), kind == '5', kind == '0' || kind == 0 || kind == '7', number(&header[124], 12)};
        if (text(&header[257], 5) == "ustar" && header[345] != 0 && header[263] == '0') entry.name = text(&header[345], 155) + "/" + entry.name;
        const bool describesNext = kind == 'x' || kind == 'g' || kind == 'L' || kind == 'K';
        Content content;
        std::string description;
        if (describesNext) {
            if (entry.size > 1024 * 1024) throw std::runtime_error("The archive holds an invalid description");
            content = [&](const std::uint8_t* bytes, std::size_t size) { description.append(bytes, bytes + size); };
        } else {
            if (!longName.empty()) entry.name = longName;
            for (const auto* values : {&global, &extended}) {
                if (const auto name = values->find("path"); name != values->end()) entry.name = name->second;
                if (const auto size = values->find("size"); size != values->end()) entry.size = std::stoull(size->second);
            }
            longName.clear();
            extended.clear();
            content = visit(entry);
        }
        for (auto remaining = entry.size; remaining > 0;) {
            const auto wanted = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buffer.size()));
            if (stream.read(buffer.data(), wanted) != wanted) throw std::runtime_error("The archive is truncated");
            if (content) content(buffer.data(), wanted);
            remaining -= wanted;
        }
        if (const auto padding = static_cast<std::size_t>((blockSize - entry.size % blockSize) % blockSize); padding != 0) {
            stream.read(buffer.data(), padding);
        }
        if (kind == 'L') {
            longName = description.c_str();
        } else if (kind == 'x' || kind == 'g') {
            // Each record is "<length> <key>=<value>\n".
            auto& values = kind == 'g' ? global : extended;
            for (std::string_view records = description; !records.empty();) {
                const auto space = records.find(' ');
                const auto length = space == records.npos ? 0 : std::stoull(std::string(records.substr(0, space)));
                if (length <= space + 1 || length > records.size()) throw std::runtime_error("The archive holds an invalid description");
                const auto record = records.substr(space + 1, length - space - 2);
                if (const auto equals = record.find('='); equals != record.npos) {
                    values.insert_or_assign(std::string(record.substr(0, equals)), std::string(record.substr(equals + 1)));
                }
                records.remove_prefix(length);
            }
        } else if (content) {
            content(nullptr, 0);
        }
    }
}

// Returns nothing for names which lead outside of the world.
std::optional<fs::path> safePath(std::string_view name) {
    fs::path path;
    while (!name.empty()) {
        const auto part = name.substr(0, name.find('/'));
        name.remove_prefix(std::min(part.size() + 1, name.size()));
        if (part.empty() || part == ".") continue;
        if (part == ".." || part.find_first_of(":\\") != part.npos || part.find('\0') != part.npos) return std::nullopt;
        path /= fs::path(std::u8string(part.begin(), part.end()));
    }
    return path.empty() ? std::nullopt : std::optional(path);
}

} // namespace

ArchiveKind detectArchive(const fs::path& input) {
    const auto start = readStart(input, blockSize);
    if (start.size() >= 2 && start[0] == 'P' && start[1] == 'K') return ArchiveKind::zip;
    if (isGzip(start) || (start.size() >= 262 && text(&start[257], 5) == "ustar")) return ArchiveKind::tar;
    const auto name = lowerName(input);
    constexpr std::array<std::string_view, 5> extensions{".tar", ".tar.gz", ".tgz", ".tar.br", ".tbr"};
    const bool named = std::ranges::any_of(extensions, [&](auto extension) { return name.ends_with(extension); });
    return named ? ArchiveKind::tar : ArchiveKind::unknown;
}

bool extractTarWorld(const fs::path& input, const fs::path& output, std::ostream& progress) {
    // The world starts at the level.dat closest to the root of the archive.
    std::optional<std::string> level;
    std::vector<std::string> files;
    visitEntries(input, [&](const Entry& entry) -> Content {
        if (!entry.file) return {};
        files.push_back(entry.name);
        const auto name = std::string_view(entry.name).substr(entry.name.find_last_of('/') + 1);
        if (name == "level.dat" && (!level || entry.name.size() < level->size())) level = entry.name;
        return {};
    });
    if (!level) return false;
    const auto prefix = level->substr(0, level->find_last_of('/') + 1);
    const auto total = static_cast<std::size_t>(std::ranges::count_if(files, [&](const auto& name) { return name.starts_with(prefix); }));

    std::size_t extracted = 0, shown = 0;
    std::ofstream file;
    visitEntries(input, [&](const Entry& entry) -> Content {
        if (!(entry.file || entry.directory) || !entry.name.starts_with(prefix)) return {};
        const auto relative = safePath(std::string_view(entry.name).substr(prefix.size()));
        if (!relative) return {};
        const auto target = output / *relative;
        if (entry.directory) {
            fs::create_directories(target);
            return {};
        }
        fs::create_directories(target.parent_path());
        file.open(target, std::ios::binary | std::ios::trunc);
        if (!file) throw std::runtime_error("Cannot write a file of the world");
        return [&](const std::uint8_t* bytes, std::size_t size) {
            if (bytes) {
                file.write(reinterpret_cast<const char*>(bytes), static_cast<std::streamsize>(size));
                return;
            }
            file.close();
            if (!file) throw std::runtime_error("Cannot write a file of the world");
            const auto percentage = ++extracted * 100 / total;
            if (percentage != shown) progress << (shown = percentage) << std::endl;
        };
    });
    return true;
}

} // namespace fast_chunk
