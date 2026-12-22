#include "KeyTree.hpp"

#include <algorithm>
#include <cstring>

namespace Zest {

    KeyTree::KeyTree()
        : root(std::make_unique<Leaf>()) {
        static_assert(sizeof(Leaf) <= PAGE_SIZE);
    }

    KeyTree::Leaf::Slot KeyTree::Leaf::slot(size_t i) const {
        Slot s;
        std::memcpy(&s, this->data.data() + i * sizeof(Slot), sizeof(Slot));
        return s;
    }

    std::string_view KeyTree::Leaf::key(size_t i) const {
        const Slot s = this->slot(i);
        return { this->data.data() + s.offset + LOCATION_SIZE, s.keySize };
    }

    Location KeyTree::Leaf::location(size_t i) const {
        Location loc;
        std::memcpy(&loc, this->data.data() + this->slot(i).offset, LOCATION_SIZE);
        return loc;
    }

    void KeyTree::Leaf::setLocation(size_t i, const Location& loc) {
        std::memcpy(this->data.data() + this->slot(i).offset, &loc, LOCATION_SIZE);
    }

    size_t KeyTree::Leaf::lowerBound(std::string_view key) const {
        size_t low = 0;
        size_t high = this->count;
        while (low < high) {
            const size_t mid = (low + high) / 2;
            if (this->key(mid) < key) {
                low = mid + 1;
            } else {
                high = mid;
            }
        }
        return low;
    }

    bool KeyTree::Leaf::holds(size_t i, std::string_view key) const {
        return i < this->count && this->key(i) == key;
    }

    size_t KeyTree::Leaf::room() const {
        return this->recordsStart - this->count * sizeof(Slot);
    }

    void KeyTree::Leaf::insert(size_t i, std::string_view key, const Location& loc) {
        this->recordsStart = static_cast<uint16_t>(this->recordsStart - LOCATION_SIZE - key.size());
        std::memcpy(this->data.data() + this->recordsStart + LOCATION_SIZE, key.data(), key.size());

        char* at = this->data.data() + i * sizeof(Slot);
        std::memmove(at + sizeof(Slot), at, (this->count - i) * sizeof(Slot));
        const Slot s{ this->recordsStart, static_cast<uint16_t>(key.size()) };
        std::memcpy(at, &s, sizeof(Slot));
        this->count++;
        this->lastInsert = static_cast<uint16_t>(i);
        this->setLocation(i, loc);
    }

    void KeyTree::Leaf::erase(size_t i) {
        this->deadBytes = static_cast<uint16_t>(this->deadBytes + LOCATION_SIZE + this->slot(i).keySize);
        char* at = this->data.data() + i * sizeof(Slot);
        std::memmove(at, at + sizeof(Slot), (this->count - i - 1) * sizeof(Slot));
        this->count--;
    }

    void KeyTree::Leaf::pack(size_t n) {
        const Leaf old = *this;
        this->count = 0;
        this->recordsStart = CAPACITY;
        this->deadBytes = 0;
        for (size_t i = 0; i < n; i++) {
            this->insert(i, old.key(i), old.location(i));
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

    std::pair<std::string, std::unique_ptr<KeyTree::Leaf>> KeyTree::split(Leaf& leaf, size_t at, std::string_view key) {
        // Keys that arrive in order (user:1, user:2...) are added next to each other: splitting there leaves fuller pages
        // behind them, where halves would stay half empty
        size_t mid = at;
        size_t bytes = Leaf::sizeOf(key);
        for (size_t i = at; i < leaf.count; i++) {
            bytes += Leaf::sizeOf(leaf.key(i));
        }
        const bool inOrder = at == leaf.lastInsert + 1U && bytes <= Leaf::CAPACITY / 2;
        if (!inOrder) {
            // Halves by size, not by number of keys: each then has room for the longest key
            bytes = 0;
            for (mid = 0; bytes < Leaf::CAPACITY / 2 && mid + 1 < leaf.count; mid++) {
                bytes += Leaf::sizeOf(leaf.key(mid));
            }
        }

        auto right = std::make_unique<Leaf>();
        for (size_t i = mid; i < leaf.count; i++) {
            right->insert(i - mid, leaf.key(i), leaf.location(i));
        }
        // The shortest separator: what the first key on the right shares with the last one on the left, and one more byte
        const std::string_view first = inOrder ? key : leaf.key(mid);
        const std::string_view last = leaf.key(mid - 1);
        const auto shared = static_cast<size_t>(std::ranges::mismatch(first, last).in1 - first.begin());
        std::string separator(first.substr(0, shared + 1));

        leaf.pack(mid);
        right->next = leaf.next;
        leaf.next = right.get();
        return { std::move(separator), std::move(right) };
    }

    std::optional<Location> KeyTree::put(std::string_view key, const Location& loc) {
        std::vector<std::pair<Inner*, size_t>> path;
        Leaf* leaf = this->leafOf(key, &path);
        const size_t i = leaf->lowerBound(key);
        if (leaf->holds(i, key)) {
            const Location old = leaf->location(i);
            leaf->setLocation(i, loc);
            return old;
        }

        const size_t needed = Leaf::sizeOf(key);
        this->keyCount++;
        this->usedBytes += needed;
        if (leaf->room() < needed && leaf->room() + leaf->deadBytes >= needed) {
            leaf->pack(leaf->count);
        }
        if (leaf->room() >= needed) {
            leaf->insert(i, key, loc);
            return std::nullopt;
        }

        auto [separator, newLeaf] = split(*leaf, i, key);
        this->leafCount++;
        Leaf* target = key < separator ? leaf : newLeaf.get();
        target->insert(target->lowerBound(key), key, loc);

        std::unique_ptr<Node> right = std::move(newLeaf);
        for (; !path.empty(); path.pop_back()) {
            auto [inner, child] = path.back();
            inner->separators.insert(inner->separators.begin() + static_cast<std::ptrdiff_t>(child), std::move(separator));
            inner->children.insert(inner->children.begin() + static_cast<std::ptrdiff_t>(child) + 1, std::move(right));
            if (inner->children.size() <= MAX_CHILDREN) {
                return std::nullopt;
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
        return std::nullopt;
    }

    bool KeyTree::erase(std::string_view key) {
        Leaf* leaf = this->leafOf(key);
        const size_t i = leaf->lowerBound(key);
        if (!leaf->holds(i, key)) {
            return false;
        }
        leaf->erase(i);
        this->keyCount--;
        this->usedBytes -= Leaf::sizeOf(key);
        return true;
    }

    void KeyTree::shrink() {
        if (this->leafCount == 1 || this->usedBytes * 3 >= this->leafCount * Leaf::CAPACITY) {
            return;
        }
        KeyTree dense;
        this->scan("", [&dense](std::string_view key, const Location& loc) {
            dense.put(key, loc);
            return true;
        });
        *this = std::move(dense);
    }

} // namespace Zest
