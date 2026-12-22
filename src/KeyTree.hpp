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
    /// The leaves are 2 KB pages that hold the keys and the locations themselves, with no allocation per key: it takes
    /// less memory than a hash table, and reading a range walks through contiguous memory. Not thread-safe.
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
            for (size_t i = leaf->lowerBound(from); leaf != nullptr; leaf = leaf->next, i = 0) {
                for (; i < leaf->count; i++) {
                    if (!visit(leaf->key(i), leaf->location(i))) {
                        return;
                    }
                }
            }
        }

        size_t size() const {
            return this->keyCount;
        }

        /// Deletes never free a page: rebuilds the tree once its pages are less than a third full.
        void shrink();

    private:
        static constexpr size_t PAGE_SIZE = 2048;
        static constexpr size_t MAX_CHILDREN = 128;

        struct Node {
            virtual ~Node() = default;
        };

        /// `data` holds the sorted slots from its start, and the records (location, then key) they point to from its end.
        struct Leaf : Node {
            struct Slot {
                uint16_t offset;
                uint16_t keySize;
            };

            static constexpr size_t LOCATION_SIZE = offsetof(Location, valueCrc) + sizeof(Location::valueCrc); // without the padding
            static constexpr size_t CAPACITY = PAGE_SIZE - 32;

            Leaf* next = nullptr;
            uint16_t count = 0;
            uint16_t recordsStart = CAPACITY;
            uint16_t deadBytes = 0;  // records of erased keys
            uint16_t lastInsert = 0; // where the last key was added
            std::array<char, CAPACITY> data;

            static size_t sizeOf(std::string_view key) {
                return sizeof(Slot) + LOCATION_SIZE + key.size();
            }

            Slot slot(size_t i) const;
            std::string_view key(size_t i) const;
            Location location(size_t i) const;
            void setLocation(size_t i, const Location& loc);
            /// Index of the first key >= `key`.
            size_t lowerBound(std::string_view key) const;
            bool holds(size_t i, std::string_view key) const;
            /// Bytes left between the slots and the records.
            size_t room() const;
            void insert(size_t i, std::string_view key, const Location& loc);
            void erase(size_t i);
            /// Keeps the first `n` keys and drops the dead records.
            void pack(size_t n);
        };

        /// children[i] holds the keys below separators[i], and the last child the others.
        struct Inner : Node {
            std::vector<std::string> separators;
            std::vector<std::unique_ptr<Node>> children;

            size_t childOf(std::string_view key) const;
        };

        std::unique_ptr<Node> root;
        size_t height = 0; // inner nodes above each leaf
        size_t leafCount = 1;
        size_t keyCount = 0;
        size_t usedBytes = 0; // of the leaves, by live keys

        /// The leaf where `key` is or belongs; `path` receives the inner nodes above it and the child taken in each.
        Leaf* leafOf(std::string_view key, std::vector<std::pair<Inner*, size_t>>* path = nullptr) const;

        /// Moves the end of a leaf that has no room for `key`, which belongs at `at`, to a new one.
        /// @return the new leaf, and the separator between the two.
        static std::pair<std::string, std::unique_ptr<Leaf>> split(Leaf& leaf, size_t at, std::string_view key);
    };

} // namespace Zest
