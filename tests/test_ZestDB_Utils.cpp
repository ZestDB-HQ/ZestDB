#include <catch2/catch_all.hpp>

#include "ZestDB.hpp"
#include "lib/json.hpp"

using namespace Zest;

TEST_CASE("sha256 produces 64 hex characters", "[sha256]") {
    auto hash = sha256("hello");
    REQUIRE(hash.size() == 64);
    for (char c : hash) {
        REQUIRE((std::isxdigit(static_cast<unsigned char>(c))));
    }
}

TEST_CASE("sha256 empty string", "[sha256]") {
    auto hash = sha256("");
    REQUIRE(hash.size() == 64);
}

TEST_CASE("sha256 known value", "[sha256]") {
    auto hash = sha256("hello");
    REQUIRE(hash == "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824");
}

TEST_CASE("sha256 long string", "[sha256]") {
    std::string longStr(10000, 'a');
    auto hash = sha256(longStr);
    REQUIRE(hash.size() == 64);
}

TEST_CASE("responseToJson plain string", "[utils]") {
    ResultType r{ ResultType::Code::Success, "hello", 0 };
    auto json = ZestDB::responseToJson(r);
    REQUIRE(json.find("\"code\":0") != std::string::npos);
    REQUIRE(json.find("\"response\":\"hello\"") != std::string::npos);
}

TEST_CASE("responseToJson JSON array", "[utils]") {
    ResultType r{ ResultType::Code::Success, "[{\"k\":\"v\"}]", 1 };
    auto json = ZestDB::responseToJson(r);
    REQUIRE(json.find("\"affectedRows\":1") != std::string::npos);
}

TEST_CASE("responseToJson JSON object", "[utils]") {
    ResultType r{ ResultType::Code::Success, "{\"key\":\"val\"}", 0 };
    auto json = ZestDB::responseToJson(r);
    REQUIRE(json.find("\"code\":0") != std::string::npos);
}

TEST_CASE("responseToJson writes the numeric code", "[utils]") {
    auto json = ZestDB::responseToJson({ ResultType::Code::KeyNotFound });
    REQUIRE(json == "{\"affectedRows\":0,\"code\":200,\"response\":\"\"}");
}

TEST_CASE("responseToJson empty response", "[utils]") {
    ResultType r{ ResultType::Code::InternalError, "", 0 };
    auto json = ZestDB::responseToJson(r);
    REQUIRE(json.find("\"response\":\"\"") != std::string::npos);
}

TEST_CASE("responseToJson affectedRows", "[utils]") {
    ResultType r{ ResultType::Code::Success, "ok", 42 };
    auto json = ZestDB::responseToJson(r);
    REQUIRE(json.find("\"affectedRows\":42") != std::string::npos);
}

TEST_CASE("responseToJson writes every byte like the JSON library", "[utils]") {
    const auto expected = [](const std::string& text) { return R"({"affectedRows":1,"code":0,"response":)" + nlohmann::json(text).dump() + "}"; };
    for (int byte = 0; byte < 128; byte++) {
        INFO("byte " << byte);
        for (const std::string& text : { std::string(1, static_cast<char>(byte)), "ab" + std::string(1, static_cast<char>(byte)) + "cd" }) {
            REQUIRE(ZestDB::responseToJson({ ResultType::Code::Success, text, 1 }) == expected(text));
        }
    }
    for (const char* text : { "caf\xc3\xa9", "\xf0\x9f\x8d\x8b", "[1, 2", "{" }) {
        REQUIRE(ZestDB::responseToJson({ ResultType::Code::Success, text, 1 }) == expected(text));
    }
}

TEST_CASE("responseToJson sends a value that is not UTF-8 in base64, and an error message as text", "[utils]") {
    REQUIRE(ZestDB::responseToJson({ ResultType::Code::Success, "\xff", 1 }) == R"({"affectedRows":1,"code":0,"response":"/w==","encoding":"base64"})");
    REQUIRE(ZestDB::responseToJson({ ResultType::Code::Success, std::string("\x00\xfe\"", 3), 1 }) == R"({"affectedRows":1,"code":0,"response":"AP4i","encoding":"base64"})");
    REQUIRE(ZestDB::responseToJson({ ResultType::Code::ScriptError, "bad \xff", 0 }).find("encoding") == std::string::npos);
}

TEST_CASE("responseToJson value that only looks like JSON", "[utils]") {
    ResultType r{ ResultType::Code::Success, "{not json", 1 };
    std::string json;
    REQUIRE_NOTHROW(json = ZestDB::responseToJson(r));
    REQUIRE(json.find("\"response\":\"{not json\"") != std::string::npos);
}
