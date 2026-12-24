#pragma once

#include <cstdint>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Zest {

    /// A cached value and its expiry date (absolute, in ms, 0 for none).
    struct CachedValue {
        std::string value;
        uint64_t expiresAt = 0;
    };

    /// Least-recently-used cache of values, one per shard, holding at most `capacity` keys and about `maxBytes` of memory.
    /// Reads fill it; writes only refresh keys already cached, so a burst of writes does not evict the hot keys.
    class LRUCache {
    public:
        /// A capacity of 0 disables the cache.
        LRUCache(unsigned int cap, uint64_t memory);

        /// The cached value of `key`, which becomes the most recently used. Nothing on a miss or if it has expired.
        std::optional<CachedValue> get(const std::string& key);

        /// Inserts or replaces `key`, evicting the least recently used keys to stay within the limits.
        /// A value that takes more than the whole cache is not kept.
        void put(const std::string& key, const std::string& value, uint64_t expiresAt = 0);

        /// put(), but while the cache is full a new key only enters it the second time it is offered: a key read once does
        /// not evict one read often, and its value is not copied.
        void offer(const std::string& key, const std::string& value, uint64_t expiresAt = 0);

        /// Replaces `key` only if it is already cached; never inserts.
        void update(const std::string& key, const std::string& value, uint64_t expiresAt = 0);

        /// Removes `key` if it is cached.
        void remove(const std::string& key);

        /// Changes the limits, evicting the least recently used keys if they shrink.
        void resize(unsigned int cap, uint64_t memory);

        /// Number of cached keys.
        size_t size();
        /// Maximum number of cached keys.
        unsigned int getCapacity();

    private:
        struct Node {
            std::string key;
            CachedValue cached;
        };

        using NodeIter = std::list<Node>::iterator;

        /// About the memory a key takes in the cache.
        static uint64_t cost(const Node& node);

        // The caller of these holds `mtx`
        void store(const std::string& key, const std::string& value, uint64_t expiresAt);
        void erase(NodeIter node);
        void evict();

        unsigned int capacity;
        uint64_t maxBytes;
        uint64_t bytes = 0;

        std::list<Node> nodes;                                // most recently used first
        std::unordered_map<std::string_view, NodeIter> index; // the keys point into `nodes`
        std::vector<uint32_t> offered;                        // hashes of the keys refused by offer(), each in the slot of its hash
        std::mutex mtx;
    };

} // namespace Zest
