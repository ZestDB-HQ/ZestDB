#include <catch2/catch_all.hpp>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "KeyTree.hpp"
#include "Settings.hpp"

using namespace Zest;

namespace {
    using Reference = std::map<std::string, uint64_t>;

    Location at(uint64_t offset) {
        return { offset, 1, 2, 3, 4 };
    }

    bool sameFrom(const KeyTree& tree, const Reference& expected, const std::string& from) {
        auto it = expected.lower_bound(from);
        bool same = true;
        tree.scan(from, [&](std::string_view key, const Location& loc) {
            same = it != expected.end() && it->first == key && it->second == loc.offset && loc.valueCrc == 4;
            ++it;
            return same;
        });
        return same && it == expected.end();
    }

    /// Few different bytes, among them the smallest and the largest, so that keys share prefixes and collide.
    std::string randomKey(std::mt19937& rng) {
        const size_t length = rng() % 4 == 0 ? 200 + rng() % 57 : 1 + rng() % 8;
        std::string key(length, 'a');
        for (size_t i = 0; i < std::min<size_t>(length, 8); i++) {
            key[i] = std::string_view("\x00\x01\x7F\x80\xFF:a", 7)[rng() % 7];
        }
        return key;
    }
} // namespace

TEST_CASE("KeyTree does the same as std::map", "[keytree]") {
    std::mt19937 rng(1);
    KeyTree tree;
    Reference expected;
    bool same = true;
    for (uint64_t i = 0; i < 60000 && same; i++) {
        const std::string key = randomKey(rng);
        // Grows, then shrinks
        if (rng() % 10 < (i < 40000 ? 8U : 2U)) {
            const auto old = tree.put(key, at(i));
            const auto it = expected.find(key);
            same = old.has_value() == (it != expected.end()) && (!old || old->offset == it->second);
            expected[key] = i;
        } else {
            same = tree.erase(key) == (expected.erase(key) == 1);
        }
        const std::string probe = randomKey(rng);
        const auto found = tree.find(probe);
        const auto it = expected.find(probe);
        same = same && tree.size() == expected.size() && found.has_value() == (it != expected.end()) && (!found || found->offset == it->second);
        if (i % 5000 == 0) {
            tree.shrink();
            same = same && sameFrom(tree, expected, "") && sameFrom(tree, expected, probe);
        }
    }
    REQUIRE(same);
    REQUIRE(sameFrom(tree, expected, ""));
}

TEST_CASE("KeyTree keeps keys that arrive in order, and shrinks once most are gone", "[keytree]") {
    const bool ascending = GENERATE(true, false);
    KeyTree tree;
    Reference expected;
    for (uint64_t i = 0; i < 50000; i++) {
        const std::string key = std::to_string(100000 + (ascending ? i : 50000 - i));
        tree.put(key, at(i));
        expected[key] = i;
    }
    REQUIRE(sameFrom(tree, expected, ""));
    std::erase_if(expected, [&tree](const auto& item) { return item.second % 50 != 0 && tree.erase(item.first); });
    REQUIRE(expected.size() == 1000);
    REQUIRE(sameFrom(tree, expected, ""));
    tree.shrink();
    REQUIRE(tree.size() == 1000);
    REQUIRE(sameFrom(tree, expected, ""));
    tree.put("new", at(7));
    expected["new"] = 7;
    REQUIRE(sameFrom(tree, expected, "1"));
}

TEST_CASE("ValidationRule turns prefixes, a key and a start into one range", "[keytree][validation]") {
    std::mt19937 rng(2);
    const auto shortKey = [&rng](size_t min) { return randomKey(rng).substr(0, min + rng() % 3); };
    bool same = true;
    for (int i = 0; i < 20000 && same; i++) {
        const std::string key = shortKey(1);
        const std::string first = shortKey(0);
        const std::string second = shortKey(0);
        const std::string after = shortKey(1);
        ValidationRule prefixes;
        prefixes.restrictTo(first);
        prefixes.restrictTo(second);
        prefixes.startAfter(after);
        ValidationRule one;
        one.restrictToKey(after);
        one.restrictTo(first);
        same = prefixes.matches(key) == (key.starts_with(first) && key.starts_with(second) && key > after) && one.matches(key) == (key == after && key.starts_with(first));
    }
    REQUIRE(same);
}
