#include "LRUCache.hpp"

#include <bit>
#include <iterator>

#include "IndexManager.hpp"

namespace Zest {

    LRUCache::LRUCache(unsigned int cap, uint64_t memory)
        : capacity(cap),
          maxBytes(memory) {
    }

    std::optional<CachedValue> LRUCache::get(const std::string& key) {
        std::lock_guard<std::mutex> lock(this->mtx);

        auto it = this->index.find(key);
        if (it == this->index.end()) {
            return std::nullopt;
        }
        const NodeIter node = it->second;
        if (node->cached.expiresAt != 0 && node->cached.expiresAt <= nowMs()) {
            this->erase(node);
            return std::nullopt;
        }
        this->nodes.splice(this->nodes.begin(), this->nodes, node);
        return node->cached;
    }

    void LRUCache::put(const std::string& key, const std::string& value, uint64_t expiresAt) {
        std::lock_guard<std::mutex> lock(this->mtx);
        this->store(key, value, expiresAt);
    }

    void LRUCache::offer(const std::string& key, const std::string& value, uint64_t expiresAt) {
        std::lock_guard<std::mutex> lock(this->mtx);
        const bool full = this->index.size() >= this->capacity || this->bytes + key.size() + value.size() > this->maxBytes;
        if (full && !this->index.contains(key)) {
            if (this->offered.size() < this->index.size() || this->offered.empty()) {
                this->offered.assign(std::bit_ceil(this->index.size()) * 2, 0);
            }
            const uint64_t hash = std::hash<std::string_view>{}(key);
            uint32_t& slot = this->offered[hash & (this->offered.size() - 1)];
            if (const uint32_t mark = static_cast<uint32_t>(hash >> 32); slot != mark) {
                slot = mark;
                return;
            }
        }
        this->store(key, value, expiresAt);
    }

    void LRUCache::update(const std::string& key, const std::string& value, uint64_t expiresAt) {
        std::lock_guard<std::mutex> lock(this->mtx);
        if (this->index.contains(key)) {
            this->store(key, value, expiresAt);
        }
    }

    void LRUCache::remove(const std::string& key) {
        std::lock_guard<std::mutex> lock(this->mtx);
        if (auto it = this->index.find(key); it != this->index.end()) {
            this->erase(it->second);
        }
    }

    void LRUCache::resize(unsigned int cap, uint64_t memory) {
        std::lock_guard<std::mutex> lock(this->mtx);
        this->capacity = cap;
        this->maxBytes = memory;
        this->evict();
    }

    size_t LRUCache::size() {
        std::lock_guard<std::mutex> lock(this->mtx);
        return this->index.size();
    }

    unsigned int LRUCache::getCapacity() {
        std::lock_guard<std::mutex> lock(this->mtx);
        return this->capacity;
    }

    uint64_t LRUCache::cost(const Node& node) {
        constexpr uint64_t OVERHEAD = sizeof(Node) + 96; // the links of the list, the entry of the map and the allocator's headers
        return OVERHEAD + node.key.capacity() + node.cached.value.capacity();
    }

    void LRUCache::store(const std::string& key, const std::string& value, uint64_t expiresAt) {
        if (auto it = this->index.find(key); it != this->index.end()) {
            this->erase(it->second);
        }
        this->nodes.push_front({ key, { value, expiresAt } });
        const NodeIter node = this->nodes.begin();
        this->index.emplace(node->key, node);
        this->bytes += cost(*node);
        if (cost(*node) > this->maxBytes) {
            this->erase(node); // before evict(), which would empty the cache for it
        }
        this->evict();
    }

    void LRUCache::erase(NodeIter node) {
        this->bytes -= cost(*node);
        this->index.erase(node->key);
        this->nodes.erase(node);
    }

    void LRUCache::evict() {
        while (this->index.size() > this->capacity || this->bytes > this->maxBytes) {
            this->erase(std::prev(this->nodes.end()));
        }
    }

} // namespace Zest
