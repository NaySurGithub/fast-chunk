#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace fast_chunk {

struct JavaStringHash {
    std::uint32_t operator()(std::u16string_view name) const {
        std::uint32_t hash = 0;
        for (const auto letter : name) hash = hash * 31 + letter;
        return hash;
    }
};

// Reproduces Object2ObjectOpenHashMap's iteration order for Java string keys.
// Bedrock writes block states in that order, including when two keys collide.
template <typename Value, typename Key = std::u16string, typename Hash = JavaStringHash>
class JavaStateMap {
public:
    using Entry = std::pair<Key, Value>;

    explicit JavaStateMap(std::size_t count = 16) : slots_(capacity(count)) {}

    std::size_t size() const { return size_; }

    void reserve(std::size_t count) {
        const auto requested = capacity(count);
        if (requested <= slots_.size()) return;
        std::vector<std::optional<Entry>> previous(requested);
        slots_.swap(previous);
        for (auto entry = previous.rbegin(); entry != previous.rend(); ++entry) {
            if (*entry) slots_[slot((*entry)->first)] = std::move(*entry);
        }
    }

    void put(Key key, Value value, bool replace = true) {
        auto& current = slots_[slot(key)];
        if (current) {
            if (replace) current->second = std::move(value);
            return;
        }
        current.emplace(std::move(key), std::move(value));
        const auto maxFill = std::min(slots_.size() - 1, (slots_.size() * 3 + 3) / 4);
        if (++size_ > maxFill) reserve(size_ + 1);
    }

    template <typename Lookup>
    const Value* get(const Lookup& key) const {
        const auto& entry = slots_[slot(key)];
        return entry ? &entry->second : nullptr;
    }

    void putAll(const JavaStateMap& source) {
        reserve(size_ + source.size_);
        source.forEach([&](const Entry& entry) { put(entry.first, entry.second); });
    }

    template <typename Visit>
    void forEach(const Visit& visit) const {
        for (auto entry = slots_.rbegin(); entry != slots_.rend(); ++entry) {
            if (*entry) visit(**entry);
        }
    }

private:
    static std::size_t capacity(std::size_t count) {
        std::size_t result = 2;
        while (result * 3 < count * 4) result *= 2;
        return result;
    }

    template <typename Lookup>
    std::size_t slot(const Lookup& name) const {
        const auto hash = Hash{}(name) * 0x9E3779B9u;
        const auto mask = slots_.size() - 1;
        auto index = (hash ^ (hash >> 16)) & mask;
        while (slots_[index] && slots_[index]->first != name) index = (index + 1) & mask;
        return index;
    }

    std::vector<std::optional<Entry>> slots_;
    std::size_t size_ = 0;
};

} // namespace fast_chunk
