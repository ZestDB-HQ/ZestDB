#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Settings.hpp"

namespace Zest {

    /// The keys of one shard by the value of a JSON field, for one entry of `JsonIndexes`. In memory only: it is built from the
    /// values when the shard opens. Not thread-safe.
    ///
    /// It keeps a hash of each value, so find() may return a key whose field holds another one: the caller reads the document.
    class JsonIndex {
    public:
        explicit JsonIndex(JsonIndexSettings def);
        // Moved only: `byHash` points into `hashes`
        JsonIndex(JsonIndex&&) = default;
        JsonIndex& operator=(JsonIndex&&) = default;

        const JsonIndexSettings& definition() const {
            return this->settings;
        }

        /// Records the value that `key` just got. Does nothing for a key without the prefix.
        void put(const std::string& key, std::string_view document);
        void erase(const std::string& key);

        /// The first `rule.limit` keys that match `rule` and whose field probably holds `value` (see normalize()), in order.
        std::vector<std::string> find(std::string_view value, const ValidationRule& rule) const;
        std::vector<std::string> keys() const;

        /// The same text for two equal strings, whatever their escapes, or numbers. Nothing for an object, an array or what is not JSON.
        static std::optional<std::string> normalize(std::string_view json);
        /// The normalized value at `path` in `document`, if there is one.
        static std::optional<std::string> fieldOf(std::string_view document, const std::vector<std::string>& path);

    private:
        JsonIndexSettings settings;
        std::vector<std::string> path;
        std::unordered_map<std::string, uint64_t> hashes;
        std::set<std::pair<uint64_t, std::string_view>> byHash; // the keys are those of `hashes`, which never move
    };

} // namespace Zest
