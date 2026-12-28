#include "KeyTree.hpp"

#include <algorithm>
#include <cstring>

namespace Zest {

    namespace {
        using Slot = uint16_t;

        /// Writes `value` 7 bits per byte, the lowest first; the high bit says that another byte follows. @return the end.
        char* writeVarint(char* out, uint64_t value) {
            for (; value >= 0x80; value >>= 7) {
                *out++ = static_cast<char>(value | 0x80);
            }
            *out++ = static_cast<char>(value);
            return out;
        }

        uint64_t readVarint(const char*& in) {
            uint64_t value = 0;
            for (int shift = 0;; shift += 7) {
                const auto byte = static_cast<unsigned char>(*in++);
                value |= static_cast<uint64_t>(byte & 0x7F) << shift;
                if (byte < 0x80) {
                    return value;
                }
            }
        }

        size_t commonPrefix(std::string_view a, std::string_view b) {
            return static_cast<size_t>(std::ranges::mismatch(a, b).in1 - a.begin());
        }
    } // namespace

    KeyTree::KeyTree()
        : root(std::make_unique<Leaf>()) {
        static_assert(sizeof(Leaf) <= PAGE_SIZE);
    }

    KeyTree::Packed::Packed(const Location& loc) {
        std::memcpy(this->data.data(), &loc.valueCrc, sizeof(loc.valueCrc));
        char* end = writeVarint(this->data.data() + sizeof(loc.valueCrc), loc.offset);
        end = writeVarint(end, loc.segmentId);
        end = writeVarint(end, uint64_t{ loc.size } << 1 | (loc.expiresAt != 0 ? 1 : 0));
        if (loc.expiresAt != 0) {
            end = writeVarint(end, loc.expiresAt);
        }
        this->size = static_cast<size_t>(end - this->data.data());
    }

    size_t KeyTree::Leaf::sizeOf(size_t suffixSize, size_t locationSize) {
        return sizeof(Slot) + (suffixSize < 0x80 ? 1 : 2) + suffixSize + locationSize;
    }

    std::string_view KeyTree::Leaf::prefix() const {
        return { this->data.data() + CAPACITY - this->prefixSize, this->prefixSize };
    }

    std::string_view KeyTree::Leaf::suffix(size_t i) const {
        Slot offset;
        std::memcpy(&offset, this->data.data() + i * sizeof(Slot), sizeof(Slot));
        const char* in = this->data.data() + offset;
        const uint64_t size = readVarint(in);
        return { in, static_cast<size_t>(size) };
    }

    void KeyTree::Leaf::readKey(size_t i, std::string& out) const {
        out.assign(this->prefix());
        out.append(this->suffix(i));
    }

    Location KeyTree::Leaf::location(size_t i, size_t* packedSize) const {
        const std::string_view key = this->suffix(i);
        const char* const start = key.data() + key.size();
        const char* in = start;
        Location loc{};
        std::memcpy(&loc.valueCrc, in, sizeof(loc.valueCrc));
        in += sizeof(loc.valueCrc);
        loc.offset = readVarint(in);
        loc.segmentId = static_cast<uint32_t>(readVarint(in));
        const uint64_t size = readVarint(in);
        loc.size = static_cast<uint32_t>(size >> 1);
        loc.expiresAt = (size & 1) != 0 ? readVarint(in) : 0;
        if (packedSize != nullptr) {
            *packedSize = static_cast<size_t>(in - start);
        }
        return loc;
    }

    size_t KeyTree::Leaf::lowerBound(std::string_view key) const {
        const int order = key.substr(0, this->prefixSize).compare(this->prefix());
        if (order != 0) {
            return order < 0 ? 0 : this->count;
        }
        key.remove_prefix(this->prefixSize);
        size_t low = 0;
        size_t high = this->count;
        while (low < high) {
            const size_t mid = (low + high) / 2;
            if (this->suffix(mid) < key) {
                low = mid + 1;
            } else {
                high = mid;
            }
        }
        return low;
    }

    bool KeyTree::Leaf::holds(size_t i, std::string_view key) const {
        return i < this->count && key.starts_with(this->prefix()) && key.substr(this->prefixSize) == this->suffix(i);
    }

    size_t KeyTree::Leaf::room() const {
        return this->recordsStart - this->count * sizeof(Slot);
    }

    size_t KeyTree::Leaf::shared(size_t first, size_t last, std::string_view key) const {
        const size_t inPrefix = commonPrefix(this->prefix(), key);
        if (inPrefix < this->prefixSize) {
            return inPrefix;
        }
        // Sorted: what the first and the last share, all the keys between them share too
        const std::string_view start = this->suffix(first);
        return this->prefixSize + std::min(commonPrefix(start, this->suffix(last)), commonPrefix(start, key.substr(this->prefixSize)));
    }

    void KeyTree::Leaf::write(size_t i, std::string_view key, std::string_view loc) {
        key.remove_prefix(this->prefixSize);
        char* const slots = this->data.data();
        this->recordsStart = static_cast<uint16_t>(this->recordsStart - (sizeOf(key.size(), loc.size()) - sizeof(Slot)));
        char* out = writeVarint(slots + this->recordsStart, key.size());
        out = std::ranges::copy(key, out).out;
        std::ranges::copy(loc, out);

        char* const at = slots + i * sizeof(Slot);
        std::memmove(at + sizeof(Slot), at, (this->count - i) * sizeof(Slot));
        std::memcpy(at, &this->recordsStart, sizeof(Slot));
        this->count++;
    }

    bool KeyTree::Leaf::insert(size_t i, std::string_view key, const Packed& loc) {
        if (!key.starts_with(this->prefix()) || this->room() < sizeOf(key.size() - this->prefixSize, loc.size)) {
            // Packing drops the dead records, and changes the prefix to the longest one that fits every key
            const size_t size = this->count == 0 ? 0 : this->shared(0, this->count - 1U, key);
            size_t needed = CAPACITY - this->room() - this->deadBytes - this->prefixSize + size + sizeOf(key.size() - size, loc.size);
            for (size_t k = 0; k < this->count; k++) {
                const size_t old = this->suffix(k).size();
                needed += sizeOf(old + this->prefixSize - size, 0) - sizeOf(old, 0);
            }
            if (needed > CAPACITY) {
                return false;
            }
            this->take(Leaf(*this), 0, this->count, size);
        }
        this->write(i, key, { loc.data.data(), loc.size });
        this->lastInsert = static_cast<uint16_t>(i);
        return true;
    }

    void KeyTree::Leaf::erase(size_t i) {
        size_t locationSize = 0;
        this->location(i, &locationSize);
        this->deadBytes = static_cast<uint16_t>(this->deadBytes + sizeOf(this->suffix(i).size(), locationSize) - sizeof(Slot));
        char* at = this->data.data() + i * sizeof(Slot);
        std::memmove(at, at + sizeof(Slot), (this->count - i - 1) * sizeof(Slot));
        this->count--;
    }

    void KeyTree::Leaf::take(const Leaf& from, size_t first, size_t last, size_t size) {
        this->count = 0;
        this->deadBytes = 0;
        this->prefixSize = static_cast<uint16_t>(size);
        this->recordsStart = static_cast<uint16_t>(CAPACITY - size);
        std::string key;
        for (size_t i = first; i < last; i++) {
            from.readKey(i, key);
            if (i == first) {
                std::memcpy(this->data.data() + this->recordsStart, key.data(), size);
            }
            size_t locationSize = 0;
            from.location(i, &locationSize);
            const std::string_view rest = from.suffix(i);
            this->write(i - first, key, { rest.data() + rest.size(), locationSize });
        }
    }

    size_t KeyTree::Inner::childOf(std::string_view key) const {
        const auto it = std::ranges::upper_bound(this->separators, key, {}, [](const std::string& s) { return std::string_view(s); });
        return static_cast<size_t>(it - this->separators.begin());
    }

    KeyTree::Leaf* KeyTree::leafOf(std::string_view key, std::vector<std::pair<Inner*, size_t>>* path) const {
        Node* node = this->root.get();
        for (size_t level = 0; level < this->height; level++) {
            auto* inner = static_cast<Inner*>(node);
            const size_t child = inner->childOf(key);
            if (path != nullptr) {
                path->emplace_back(inner, child);
            }
            node = inner->children[child].get();
        }
        return static_cast<Leaf*>(node);
    }

    std::optional<Location> KeyTree::find(std::string_view key) const {
        const Leaf* leaf = this->leafOf(key);
        const size_t i = leaf->lowerBound(key);
        return leaf->holds(i, key) ? std::optional(leaf->location(i)) : std::nullopt;
    }

    bool KeyTree::fits(std::string_view key) const {
        const Leaf* leaf = this->leafOf(key);
        if (leaf->holds(leaf->lowerBound(key), key)) {
            return true;
        }
        return key.starts_with(leaf->prefix()) && leaf->room() + leaf->deadBytes >= Leaf::sizeOf(key.size() - leaf->prefixSize, sizeof(Packed::data));
    }

    std::pair<std::string, std::unique_ptr<KeyTree::Leaf>> KeyTree::split(Leaf& leaf, size_t at, std::string_view key, const Packed& loc) {
        const Leaf old = leaf;
        const auto keyAt = [&old](size_t i) {
            std::string out;
            old.readKey(i, out);
            return out;
        };
        const auto bytesOf = [&old](size_t i) {
            size_t locationSize = 0;
            old.location(i, &locationSize);
            return Leaf::sizeOf(old.suffix(i).size(), locationSize);
        };

        size_t mid = at;
        std::string last;  // of the left leaf
        std::string first; // of the right leaf
        size_t bytes = 0;
        for (size_t i = at; i < old.count; i++) {
            bytes += bytesOf(i);
        }
        if (old.shared(0, old.count - 1U, key) < old.shared(0, old.count - 1U, keyAt(0))) {
            // The key comes before or after all the others, and would cost them a part of their prefix: it gets its own leaf
            last = at == 0 ? key : keyAt(at - 1);
            first = at == 0 ? keyAt(0) : key;
        } else if (at == old.lastInsert + 1U && bytes <= Leaf::CAPACITY / 2) {
            // Keys that arrive in order (user:1, user:2...) are added next to each other: splitting there leaves fuller pages
            // behind them, where halves would stay half empty
            last = keyAt(at - 1);
            first = key;
        } else {
            // Halves by size, not by number of keys: each then has room for the longest key
            bytes = 0;
            for (mid = 0; bytes < Leaf::CAPACITY / 2 && mid + 1 < old.count; mid++) {
                bytes += bytesOf(mid);
            }
            last = keyAt(mid - 1);
            first = keyAt(mid);
        }

        const auto fill = [&](Leaf& to, size_t begin, size_t end) { to.take(old, begin, end, begin == end ? 0 : old.shared(begin, end - 1, keyAt(begin))); };
        auto right = std::make_unique<Leaf>();
        fill(*right, mid, old.count);
        fill(leaf, 0, mid);
        right->next = old.next;
        leaf.next = right.get();

        // The shortest separator: what the two keys around it share, and one more byte
        std::string separator = first.substr(0, commonPrefix(first, last) + 1);
        Leaf& target = key < separator ? leaf : *right;
        target.insert(target.lowerBound(key), key, loc);
        return { std::move(separator), std::move(right) };
    }

    std::optional<Location> KeyTree::put(std::string_view key, const Location& loc) {
        std::vector<std::pair<Inner*, size_t>> path;
        Leaf* leaf = this->leafOf(key, &path);
        const Packed packed(loc);
        const size_t i = leaf->lowerBound(key);
        std::optional<Location> old;
        if (leaf->holds(i, key)) {
            size_t oldSize = 0;
            old = leaf->location(i, &oldSize);
            if (oldSize == packed.size) {
                const std::string_view suffix = leaf->suffix(i);
                std::memcpy(leaf->data.data() + (suffix.data() + suffix.size() - leaf->data.data()), packed.data.data(), packed.size);
                return old;
            }
            leaf->erase(i);
        } else {
            this->keyCount++;
            this->changes++;
        }
        if (leaf->insert(i, key, packed)) {
            return old;
        }
        auto [separator, newLeaf] = split(*leaf, i, key, packed);
        this->leafCount++;

        std::unique_ptr<Node> right = std::move(newLeaf);
        for (; !path.empty(); path.pop_back()) {
            auto [inner, child] = path.back();
            inner->separators.insert(inner->separators.begin() + static_cast<std::ptrdiff_t>(child), std::move(separator));
            inner->children.insert(inner->children.begin() + static_cast<std::ptrdiff_t>(child) + 1, std::move(right));
            if (inner->children.size() <= MAX_CHILDREN) {
                return old;
            }
            const auto mid = static_cast<std::ptrdiff_t>(inner->separators.size() / 2);
            auto sibling = std::make_unique<Inner>();
            separator = std::move(inner->separators[static_cast<size_t>(mid)]);
            sibling->separators.assign(std::make_move_iterator(inner->separators.begin() + mid + 1), std::make_move_iterator(inner->separators.end()));
            sibling->children.assign(std::make_move_iterator(inner->children.begin() + mid + 1), std::make_move_iterator(inner->children.end()));
            inner->separators.resize(static_cast<size_t>(mid));
            inner->children.resize(static_cast<size_t>(mid) + 1);
            right = std::move(sibling);
        }

        auto newRoot = std::make_unique<Inner>();
        newRoot->separators.push_back(std::move(separator));
        newRoot->children.push_back(std::move(this->root));
        newRoot->children.push_back(std::move(right));
        this->root = std::move(newRoot);
        this->height++;
        return old;
    }

    bool KeyTree::erase(std::string_view key) {
        Leaf* leaf = this->leafOf(key);
        const size_t i = leaf->lowerBound(key);
        if (!leaf->holds(i, key)) {
            return false;
        }
        leaf->erase(i);
        this->keyCount--;
        this->changes++;
        return true;
    }

    void KeyTree::shrink() {
        size_t used = 0;
        for (const Leaf* leaf = this->leafOf(""); leaf != nullptr; leaf = leaf->next) {
            used += Leaf::CAPACITY - leaf->room() - leaf->deadBytes;
        }
        if (this->leafCount > 1 && used * 3 < this->leafCount * Leaf::CAPACITY) {
            this->rebuild();
        }
    }

    void KeyTree::squeeze() {
        if (this->changes * 8 >= this->keyCount) {
            this->rebuild();
        }
    }

    void KeyTree::rebuild() {
        KeyTree dense;
        this->scan("", [&dense](std::string_view key, const Location& loc) {
            dense.put(key, loc);
            return true;
        });
        *this = std::move(dense);
        this->changes = 0;
    }

} // namespace Zest
