#include <catch2/catch_all.hpp>
#include <string>

#include "LRUCache.hpp"

using namespace Zest;

static constexpr uint64_t NO_LIMIT = UINT64_MAX;

TEST_CASE("LRUCache constructor creates empty cache", "[lru]") {
    LRUCache cache(10, NO_LIMIT);
    auto result = cache.get("nonexistent");
    REQUIRE_FALSE(result);
}

TEST_CASE("LRUCache get hit promotes to front", "[lru]") {
    LRUCache cache(10, NO_LIMIT);
    cache.put("key1", "val1");
    auto result = cache.get("key1");
    REQUIRE(result);
    REQUIRE(result->value == "val1");
}

TEST_CASE("LRUCache update replaces cached keys and never inserts", "[lru]") {
    LRUCache cache(10, NO_LIMIT);
    cache.update("absent", "v");
    REQUIRE_FALSE(cache.get("absent"));

    cache.put("key1", "old");
    cache.update("key1", "new", UINT64_MAX);
    auto result = cache.get("key1");
    REQUIRE(result->value == "new");
    REQUIRE(result->expiresAt == UINT64_MAX);
}

TEST_CASE("LRUCache get miss returns sentinel", "[lru]") {
    LRUCache cache(10, NO_LIMIT);
    auto result = cache.get("missing");
    REQUIRE_FALSE(result);
}

TEST_CASE("LRUCache put new key not full", "[lru]") {
    LRUCache cache(5, NO_LIMIT);
    cache.put("a", "1");
    cache.put("b", "2");
    REQUIRE(cache.get("a")->value == "1");
    REQUIRE(cache.get("b")->value == "2");
}

TEST_CASE("LRUCache put full evicts LRU", "[lru]") {
    LRUCache cache(2, NO_LIMIT);
    cache.put("a", "1");
    cache.put("b", "2");
    cache.put("c", "3");
    auto old = cache.get("a");
    REQUIRE_FALSE(old);
    REQUIRE(cache.get("b")->value == "2");
    REQUIRE(cache.get("c")->value == "3");
}

TEST_CASE("LRUCache put existing key no eviction", "[lru]") {
    LRUCache cache(2, NO_LIMIT);
    cache.put("a", "1");
    cache.put("a", "2");
    REQUIRE(cache.get("a")->value == "2");
    cache.put("b", "3");
    REQUIRE(cache.get("a")->value == "2");
    REQUIRE(cache.get("b")->value == "3");
}

TEST_CASE("LRUCache remove existing key", "[lru]") {
    LRUCache cache(5, NO_LIMIT);
    cache.put("a", "1");
    cache.remove("a");
    REQUIRE_FALSE(cache.get("a"));
}

TEST_CASE("LRUCache remove nonexistent key no-op", "[lru]") {
    LRUCache cache(5, NO_LIMIT);
    REQUIRE_NOTHROW(cache.remove("ghost"));
}

TEST_CASE("LRUCache LRU ordering after get/put", "[lru]") {
    LRUCache cache(3, NO_LIMIT);
    cache.put("a", "1");
    cache.put("b", "2");
    cache.put("c", "3");
    cache.get("a");
    cache.put("d", "4");
    REQUIRE(cache.get("a")->value == "1");
    REQUIRE_FALSE(cache.get("b"));
}

TEST_CASE("LRUCache capacity 1", "[lru]") {
    LRUCache cache(1, NO_LIMIT);
    cache.put("a", "1");
    REQUIRE(cache.get("a")->value == "1");
    cache.put("b", "2");
    REQUIRE_FALSE(cache.get("a"));
    REQUIRE(cache.get("b")->value == "2");
}

TEST_CASE("LRUCache with capacity 0 caches nothing", "[lru]") {
    LRUCache cache(0, NO_LIMIT);
    REQUIRE_NOTHROW(cache.put("a", "1"));
    REQUIRE_FALSE(cache.get("a"));
}

TEST_CASE("LRUCache resize evicts least recently used entries", "[lru]") {
    LRUCache cache(5, NO_LIMIT);
    for (const char* k : { "a", "b", "c", "d" }) {
        cache.put(k, k);
    }
    cache.get("a");
    cache.resize(2, NO_LIMIT);
    REQUIRE(cache.get("a")->value == "a");
    REQUIRE(cache.get("d")->value == "d");
    REQUIRE_FALSE(cache.get("b"));
    REQUIRE_FALSE(cache.get("c"));
}

TEST_CASE("LRUCache keeps its values within the memory limit", "[lru]") {
    const std::string kilobyte(1024, 'x');
    LRUCache cache(1000, 10 * 1024);
    for (int i = 0; i < 100; i++) {
        cache.put("key" + std::to_string(i), kilobyte);
    }
    // 10 values would fit without the keys and the bookkeeping
    REQUIRE(cache.size() >= 7);
    REQUIRE(cache.size() < 10);
    REQUIRE(cache.get("key99"));
    REQUIRE_FALSE(cache.get("key0"));

    // A value larger than the whole cache is not kept, and evicts nothing
    const size_t before = cache.size();
    cache.put("huge", std::string(20 * 1024, 'x'));
    REQUIRE_FALSE(cache.get("huge"));
    REQUIRE(cache.size() == before);
    // ... nor is the value it replaces
    cache.update("key99", std::string(20 * 1024, 'x'));
    REQUIRE_FALSE(cache.get("key99"));

    // Replacing or removing a key gives its memory back
    for (int i = 0; i < 100; i++) {
        cache.put("same", kilobyte);
    }
    REQUIRE(cache.size() >= 7);
    for (int i = 0; i < 100; i++) {
        cache.remove("key" + std::to_string(i));
    }
    REQUIRE(cache.size() == 1);

    cache.resize(1000, 512);
    REQUIRE(cache.size() == 0);
}

TEST_CASE("LRUCache drops an expired value", "[lru]") {
    LRUCache cache(5, NO_LIMIT);
    cache.put("old", "v", 1);
    REQUIRE_FALSE(cache.get("old"));
    REQUIRE(cache.size() == 0);
}
