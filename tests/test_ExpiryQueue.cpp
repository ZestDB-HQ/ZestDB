#include <catch2/catch_all.hpp>

#include "ExpiryQueue.hpp"

using namespace Zest;

TEST_CASE("ExpiryQueue gives the keys whose date has passed, the earliest first", "[expiry]") {
    ExpiryQueue queue;
    REQUIRE(queue.set("b", 20) == 0);
    REQUIRE(queue.set("a", 30) == 0);
    REQUIRE(queue.set("c", 10) == 0);
    REQUIRE(queue.due(9, 10).empty());
    REQUIRE(queue.due(20, 10) == std::vector<std::string>{ "c", "b" });
    REQUIRE(queue.due(100, 2) == std::vector<std::string>{ "c", "b" });

    REQUIRE(queue.set("c", 40) == 10);
    REQUIRE(queue.set("b", 0) == 20);
    REQUIRE(queue.set("missing", 0) == 0);
    REQUIRE(queue.dateOf("c") == 40);
    REQUIRE(queue.dateOf("b") == 0);
    REQUIRE(queue.due(100, 10) == std::vector<std::string>{ "a", "c" });

    for (int i = 0; i < 1000; i++) { // the map grows: the keys must not move
        queue.set("a long key that a string cannot hold itself " + std::to_string(i), 1000 + static_cast<uint64_t>(i));
    }
    REQUIRE(queue.due(1000, 10) == std::vector<std::string>{ "a", "c", "a long key that a string cannot hold itself 0" });
    queue.clear();
    REQUIRE(queue.due(UINT64_MAX, 10).empty());
}
