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

    /// The location of the i-th write: small and large numbers, with or without an expiry.
    Location at(uint64_t i) {
        return { i % 7 == 0 ? UINT64_MAX - i : i * 1000, static_cast<uint32_t>(i % 11 == 0 ? UINT32_MAX : i % 300), static_cast<uint32_t>(i % 13 == 0 ? UINT32_MAX : i % 200), i % 3 == 0 ? 1'700'000'000'000 + i : 0,
                 static_cast<uint32_t>(i * 2654435761U) };
    }

    bool isAt(const Location& loc, uint64_t i) {
        const Location expected = at(i);
        return loc.offset == expected.offset && loc.segmentId == expected.segmentId && loc.size == expected.size && loc.expiresAt == expected.expiresAt && loc.valueCrc == expected.valueCrc;
    }

    bool sameFrom(const KeyTree& tree, const Reference& expected, const std::string& from) {
        auto it = expected.lower_bound(from);
        bool same = true;
        tree.scan(from, [&](std::string_view key, const Location& loc) {
            same = it != expected.end() && it->first == key && isAt(loc, it->second);
            ++it;
            return same;
        });
        return same && it == expected.end();
    }

    bool sameBackFrom(const KeyTree& tree, const Reference& expected, const std::string& end) {
        auto it = end.empty() ? expected.end() : expected.lower_bound(end);
        bool same = true;
        tree.scanBack(end, [&](std::string_view key, const Location& loc) {
            same = it != expected.begin() && (--it)->first == key && isAt(loc, it->second);
            return same;
        });
        return same && it == expected.begin();
    }

    /// Few different bytes, among them the smallest and the largest, so that keys share prefixes and collide.
    /// Some belong to a family that shares a short or a very long prefix.
    std::string randomKey(std::mt19937& rng) {
        if (rng() % 3 == 0) {
            const std::string id = std::to_string(rng() % 3000);
            return rng() % 2 == 0 ? "session:customer:" + id : std::string(250, 'b') + id;
        }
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
    bool grewWithRoom = false;
    for (uint64_t i = 0; i < 60000 && same; i++) {
        const std::string key = randomKey(rng);
        // Grows, then shrinks
        if (rng() % 10 < (i < 40000 ? 8U : 2U)) {
            const auto it = expected.find(key);
            const size_t memory = tree.memory();
            const bool fits = tree.fits(key);
            const auto old = tree.put(key, at(i));
            grewWithRoom = grewWithRoom || (!old && fits && tree.memory() > memory);
            same = same && (!old || fits);
            same = same && old.has_value() == (it != expected.end()) && (!old || isAt(*old, it->second));
            expected[key] = i;
        } else {
            same = tree.erase(key) == (expected.erase(key) == 1);
        }
        const std::string probe = randomKey(rng);
        const auto found = tree.find(probe);
        const auto it = expected.find(probe);
        same = same && tree.size() == expected.size() && found.has_value() == (it != expected.end()) && (!found || isAt(*found, it->second));
        if (i % 5000 == 0) {
            i % 10000 == 0 ? tree.shrink() : tree.squeeze();
            same = same && sameFrom(tree, expected, "") && sameFrom(tree, expected, probe) && sameBackFrom(tree, expected, "") && sameBackFrom(tree, expected, probe);
        }
    }
    REQUIRE(same);
    REQUIRE_FALSE(grewWithRoom);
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
