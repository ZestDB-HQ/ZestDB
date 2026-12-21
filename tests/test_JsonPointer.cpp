#include <catch2/catch_all.hpp>
#include <random>

#include "JsonPointer.hpp"
#include "lib/json.hpp"

using namespace Zest;
using json = nlohmann::json;

static std::vector<std::string> path(std::string_view pointer) {
    const auto tokens = parseJsonPointer(pointer);
    REQUIRE(tokens);
    return *tokens;
}

TEST_CASE("parseJsonPointer follows RFC 6901", "[json]") {
    REQUIRE(path("").empty());
    REQUIRE(path("/") == std::vector<std::string>{ "" });
    REQUIRE(path("/a/0//b c") == std::vector<std::string>{ "a", "0", "", "b c" });
    REQUIRE(path("/a~1b/m~0n/~01") == std::vector<std::string>{ "a/b", "m~n", "~1" });
    for (const char* bad : { "a", "a/b", "/a~", "/a~2", "/~/" }) {
        INFO(bad);
        REQUIRE_FALSE(parseJsonPointer(bad));
    }
}

TEST_CASE("jsonGet returns the text at the pointer", "[json]") {
    const std::string text = " {\"a\" : {\"b\":[10, {\"c\":\"x,]}\\\"\"} ,[]]}, \"\":1, \"a/b\":2, \"\\u00e9\":3, \"n\":12345678901234567890.10, \"d\":1, \"d\":2, \"o\":{ }} ";
    REQUIRE(json::accept(text));
    REQUIRE(jsonGet(text, path("")) == text.substr(1, text.size() - 2));
    REQUIRE(jsonGet(text, path("/a/b/0")) == "10");
    REQUIRE(jsonGet(text, path("/a/b/1/c")) == R"("x,]}\"")");
    REQUIRE(jsonGet(text, path("/a/b/2")) == "[]");
    REQUIRE(jsonGet(text, path("/")) == "1");
    REQUIRE(jsonGet(text, path("/a~1b")) == "2");
    REQUIRE(jsonGet(text, path("/\xC3\xA9")) == "3");
    REQUIRE(jsonGet(text, path("/n")) == "12345678901234567890.10");
    REQUIRE(jsonGet(text, path("/d")) == "2");
    REQUIRE(jsonGet(text, path("/o")) == "{ }");
    REQUIRE(jsonGet("42", path("")) == "42");
    REQUIRE(jsonGet("\xEF\xBB\xBF[1]", path("/0")) == "1");
    for (const char* missing : { "/x", "/a/b/3", "/a/b/-", "/a/b/00", "/a/b/x", "/a/b/0/z", "/o/x", "/n/0", "/x/y/z" }) {
        INFO(missing);
        REQUIRE_FALSE(jsonGet(text, path(missing)));
    }
}

TEST_CASE("jsonSet and jsonRemove change nothing else", "[json]") {
    const std::string text = R"({"z": 1.50, "a": [1, 2 ,3], "e": {}, "f": []})";
    REQUIRE(jsonSet(text, path("/z"), "\"x\"") == R"({"z": "x", "a": [1, 2 ,3], "e": {}, "f": []})");
    REQUIRE(jsonSet(text, path("/a/1"), "{}") == R"({"z": 1.50, "a": [1, {} ,3], "e": {}, "f": []})");
    REQUIRE(jsonSet(text, path("/a/-"), "4") == R"({"z": 1.50, "a": [1, 2 ,3,4], "e": {}, "f": []})");
    REQUIRE(jsonSet(text, path("/a/3"), "4") == R"({"z": 1.50, "a": [1, 2 ,3,4], "e": {}, "f": []})");
    REQUIRE(jsonSet(text, path("/f/0"), "4") == R"({"z": 1.50, "a": [1, 2 ,3], "e": {}, "f": [4]})");
    REQUIRE(jsonSet(text, path("/e/q\""), "4") == R"({"z": 1.50, "a": [1, 2 ,3], "e": {"q\"":4}, "f": []})");
    REQUIRE(jsonSet(text, path("/n"), "null") == R"({"z": 1.50, "a": [1, 2 ,3], "e": {}, "f": [],"n":null})");
    REQUIRE(jsonSet(text, path(""), "7") == "7");
    for (const char* refused : { "/a/4", "/a/x", "/a/01", "/x/y", "/z/y" }) {
        INFO(refused);
        REQUIRE_FALSE(jsonSet(text, path(refused), "1"));
    }

    REQUIRE(jsonRemove(text, path("/z")) == R"({"a": [1, 2 ,3], "e": {}, "f": []})");
    REQUIRE(jsonRemove(text, path("/f")) == R"({"z": 1.50, "a": [1, 2 ,3], "e": {}})");
    REQUIRE(jsonRemove(text, path("/a/1")) == R"({"z": 1.50, "a": [1, 3], "e": {}, "f": []})");
    REQUIRE(jsonRemove(text, path("/a/2")) == R"({"z": 1.50, "a": [1, 2 ], "e": {}, "f": []})");
    REQUIRE(jsonRemove(R"({ "a" : 1 })", path("/a")) == "{  }");
    REQUIRE_FALSE(jsonRemove(text, path("/a/3")));
    REQUIRE_FALSE(jsonRemove(text, path("/x/y")));
}

/// A random document with names and strings that look like syntax.
static json randomJson(std::mt19937& rng, int depth) {
    static const std::vector<std::string> words = { "a", "b", "", "/", "~", "0", "1", "a\"b", "x\\", "}", "],", "\n", "\xC3\xA9", ":" };
    const auto word = [&] { return words[rng() % words.size()]; };
    switch (rng() % (depth > 0 ? 7 : 4)) {
    case 0:
        return word();
    case 1:
        return static_cast<int>(rng() % 1000) - 500;
    case 2:
        return rng() % 2 == 0;
    case 3:
        return nullptr;
    case 4: {
        json array = json::array();
        for (size_t i = rng() % 5; i > 0; i--) {
            array.push_back(randomJson(rng, depth - 1));
        }
        return array;
    }
    default: {
        json object = json::object();
        for (size_t i = rng() % 5; i > 0; i--) {
            object[word()] = randomJson(rng, depth - 1);
        }
        return object;
    }
    }
}

TEST_CASE("The JSON pointer functions agree with a real parser on random documents", "[json]") {
    std::mt19937 rng(42);
    for (int i = 0; i < 3000; i++) {
        json doc = randomJson(rng, 4);
        const std::string text = doc.dump(i % 3 == 0 ? 2 : -1, ' ', i % 2 == 0);
        const json leaves = doc.flatten();
        for (auto leaf = leaves.begin(); leaf != leaves.end(); ++leaf) {
            // Every prefix of a leaf's pointer is a value of the document
            for (json::json_pointer at(leaf.key());; at = at.parent_pointer()) {
                INFO(text << " at " << at.to_string());
                const auto tokens = path(at.to_string());
                const auto got = jsonGet(text, tokens);
                REQUIRE(got);
                REQUIRE(json::parse(*got) == doc.at(at));

                json changed = doc;
                changed.at(at) = json{ { "new", 1 } };
                REQUIRE(json::parse(*jsonSet(text, tokens, R"({"new":1})")) == changed);
                if (at.empty()) {
                    break;
                }

                json removed = doc;
                json& parent = removed.at(at.parent_pointer());
                if (parent.is_array()) {
                    parent.erase(std::stoul(at.back()));
                } else {
                    parent.erase(at.back());
                }
                REQUIRE(json::parse(*jsonRemove(text, tokens)) == removed);
            }
        }
    }
}
