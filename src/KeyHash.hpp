#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string_view>

namespace Zest {

    // The hashes that give a key its shard. `std::hash` did it before, and each compiler has its own: they are written here so
    // that a database can be read on another system. Changing one loses the keys of the databases that use it.

    /// The `std::hash` of GCC (MurmurHash64A), the one of a new database.
    inline uint64_t murmurHash(std::string_view key) {
        constexpr uint64_t MUL = 0xc6a4a7935bd1e995;
        const auto mix = [](uint64_t v) { return v ^ (v >> 47); };

        uint64_t hash = 0xc70f6907 ^ (key.size() * MUL);
        for (; key.size() >= 8; key.remove_prefix(8)) {
            uint64_t block = 0;
            std::memcpy(&block, key.data(), 8);
            hash = (hash ^ (mix(block * MUL) * MUL)) * MUL;
        }
        if (!key.empty()) {
            uint64_t tail = 0;
            std::memcpy(&tail, key.data(), key.size());
            hash = (hash ^ tail) * MUL;
        }
        return mix(mix(hash) * MUL);
    }

    /// The `std::hash` of MSVC (FNV-1a), the one of the databases created on Windows before.
    inline uint64_t fnv1aHash(std::string_view key) {
        uint64_t hash = 0xcbf29ce484222325;
        for (const char c : key) {
            hash = (hash ^ static_cast<unsigned char>(c)) * 0x100000001b3;
        }
        return hash;
    }

    /// The one of this compiler, for the databases created before by another one, such as Clang on macOS.
    inline uint64_t compilerHash(std::string_view key) {
        return std::hash<std::string_view>{}(key);
    }

    using KeyHash = uint64_t (*)(std::string_view);
    inline constexpr std::array<KeyHash, 3> KEY_HASHES = { &murmurHash, &fnv1aHash, &compilerHash };

} // namespace Zest
