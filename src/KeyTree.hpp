#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Zest {

    /// Where the value of a key is stored, and when it expires.
    struct Location {
        uint64_t offset;
        uint32_t segmentId;
        uint32_t size;
        uint64_t expiresAt;
        uint32_t valueCrc;
    };

    /// The keys of one shard and their locations, sorted in byte order: a B+tree.
    ///
    /// The leaves are 2 KB pages that hold the keys and the locations themselves, with no allocation per key. What the keys
    /// of a page start with is written once, and the numbers of a location take only the bytes they need. Not thread-safe.
    class KeyTree {
    public:
        KeyTree();

        std::optional<Location> find(std::string_view key) const;

        /// Adds `key` or replaces its location. @return the location it had, if any.
        std::optional<Location> put(std::string_view key, const Location& loc);

        /// @return false if the key does not exist.
        bool erase(std::string_view key);

        /// Calls `visit(key, location)` in order from the first key >= `from`, until it returns false. `visit` must not change the tree.
        template <typename Visitor>
        void scan(std::string_view from, Visitor&& visit) const {
            const Leaf* leaf = this->leafOf(from);
            std::string key;
            for (size_t i = leaf->lowerBound(from); leaf != nullptr; leaf = leaf->next, i = 0) {
                for (; i < leaf->count; i++) {
                    leaf->readKey(i, key);
                    if (!visit(std::string_view(key), leaf->location(i))) {
                        return;
                    }
                }
            }
        }

        /// Same, in reverse order from the last key < `end`, or the last of all if it is empty.
        template <typename Visitor>
        void scanBack(std::string_view end, Visitor&& visit) const {
            this->scanBack(*this->root, this->height, end, visit);
        }

        size_t size() const {
            return this->keyCount;
        }

        /// Memory of the pages, in bytes.
        size_t memory() const {
            return this->leafCount * (PAGE_SIZE + PAGE_OVERHEAD);
        }

        /// True if `key` can be put without a new page: it exists, or its page has room for it.
        bool fits(std::string_view key) const;

        /// Deletes never free a page: rebuilds the tree once its pages are less than a third full.
        void shrink();

        /// Rebuilds the tree with full pages, unless too few keys came or went since the last time to be worth it.
        void squeeze();

    private:
        static constexpr size_t PAGE_SIZE = 2048;
        static constexpr size_t MAX_CHILDREN = 128;
        static constexpr size_t PAGE_OVERHEAD = 64; // about what the parent and the allocator add to a page

        struct Node {
            virtual ~Node() = default;
        };

        /// A location as it is written in a page: the CRC, then the other fields as varints, the expiry only if there is one.
        struct Packed {
            std::array<char, 34> data;
            size_t size;

            explicit Packed(const Location& loc);
        };

        /// `data` holds, from its start, the sorted offsets of the records (2 bytes each), and from its end the prefix that
        /// every key of the page shares, then the records: the size of the rest of the key (a varint), these bytes, the location.
        struct Leaf : Node {
            static constexpr size_t CAPACITY = PAGE_SIZE - 32;

            Leaf* next = nullptr;
            uint16_t count = 0;
            uint16_t prefixSize = 0;
            uint16_t recordsStart = CAPACITY;
            uint16_t deadBytes = 0;  // records of erased keys
            uint16_t lastInsert = 0; // where the last key was added
            std::array<char, CAPACITY> data;

            /// Bytes a key takes when `suffixSize` of its bytes are not in the prefix.
            static size_t sizeOf(size_t suffixSize, size_t locationSize);

            std::string_view prefix() const;
            /// The key without the prefix.
            std::string_view suffix(size_t i) const;
            void readKey(size_t i, std::string& out) const;
            /// `packedSize` receives the bytes the location takes in the page.
            Location location(size_t i, size_t* packedSize = nullptr) const;
            /// Index of the first key >= `key`.
            size_t lowerBound(std::string_view key) const;
            bool holds(size_t i, std::string_view key) const;
            /// Bytes left between the offsets and the records.
            size_t room() const;
            /// Size of the prefix that `key` and the keys from `first` to `last` share.
            size_t shared(size_t first, size_t last, std::string_view key) const;
            /// Adds `key` at `i`, packing the page again if it has to. @return false if it does not fit.
            bool insert(size_t i, std::string_view key, const Packed& loc);
            void erase(size_t i);
            /// Becomes a page with the keys of `from` between `first` and `last` (excluded), which share a prefix of `size` bytes.
            void take(const Leaf& from, size_t first, size_t last, size_t size);

        private:
            /// Writes a record. The key starts with the prefix, and there is room for it.
            void write(size_t i, std::string_view key, std::string_view loc);
        };

        /// children[i] holds the keys below separators[i], and the last child the others.
        struct Inner : Node {
            std::vector<std::string> separators;
            std::vector<std::unique_ptr<Node>> children;

            size_t childOf(std::string_view key) const;
        };

        /// scanBack() below `node`, which is `level` nodes above the leaves. @return false once `visit` did.
        template <typename Visitor>
        static bool scanBack(const Node& node, size_t level, std::string_view end, Visitor& visit) {
            if (level > 0) {
                const auto& inner = static_cast<const Inner&>(node);
                for (size_t i = end.empty() ? inner.children.size() : inner.childOf(end) + 1; i-- > 0;) {
                    if (!scanBack(*inner.children[i], level - 1, end, visit)) {
                        return false;
                    }
                }
                return true;
            }
            const auto& leaf = static_cast<const Leaf&>(node);
            std::string key;
            for (size_t i = end.empty() ? leaf.count : leaf.lowerBound(end); i-- > 0;) {
                leaf.readKey(i, key);
                if (!visit(std::string_view(key), leaf.location(i))) {
                    return false;
                }
            }
            return true;
        }

        std::unique_ptr<Node> root;
        size_t height = 0; // inner nodes above each leaf
        size_t leafCount = 1;
        size_t keyCount = 0;
        size_t changes = 0; // keys added or erased since the last rebuild

        void rebuild();

        /// The leaf where `key` is or belongs; `path` receives the inner nodes above it and the child taken in each.
        Leaf* leafOf(std::string_view key, std::vector<std::pair<Inner*, size_t>>* path = nullptr) const;

        /// Moves the end of a leaf that has no room for `key`, which belongs at `at`, to a new one, and adds `key` to one of the two.
        /// @return the new leaf, and the separator between the two.
        static std::pair<std::string, std::unique_ptr<Leaf>> split(Leaf& leaf, size_t at, std::string_view key, const Packed& loc);
    };

} // namespace Zest
