#include "JsonIndex.hpp"

#include <functional>

#include "JsonPointer.hpp"
#include "lib/json.hpp"

namespace Zest {

    using json = nlohmann::json;

    static uint64_t hashOf(std::string_view value) {
        return std::hash<std::string_view>{}(value);
    }

    JsonIndex::JsonIndex(JsonIndexSettings def)
        : settings(std::move(def)),
          path(parseJsonPointer(this->settings.pointer).value_or(std::vector<std::string>{})) { // checked when config.yaml was read
    }

    std::optional<std::string> JsonIndex::normalize(std::string_view text) {
        const json value = json::parse(text, nullptr, false);
        return value.is_discarded() || value.is_structured() ? std::nullopt : std::optional(value.dump());
    }

    std::optional<std::string> JsonIndex::fieldOf(std::string_view document, const std::vector<std::string>& path) {
        if (!json::accept(document)) {
            return std::nullopt;
        }
        const std::optional<std::string> field = jsonGet(document, path);
        return field ? normalize(*field) : std::nullopt;
    }

    void JsonIndex::put(const std::string& key, std::string_view document) {
        if (!key.starts_with(this->settings.prefix)) {
            return;
        }
        const std::optional<std::string> field = fieldOf(document, this->path);
        if (!field) {
            this->erase(key);
            return;
        }
        const uint64_t hash = hashOf(*field);
        const auto [it, added] = this->hashes.try_emplace(key, hash);
        if (!added) {
            if (it->second == hash) {
                return;
            }
            this->byHash.erase({ it->second, it->first });
            it->second = hash;
        }
        this->byHash.emplace(hash, it->first);
    }

    void JsonIndex::erase(const std::string& key) {
        if (const auto it = this->hashes.find(key); it != this->hashes.end()) {
            this->byHash.erase({ it->second, it->first });
            this->hashes.erase(it);
        }
    }

    std::vector<std::string> JsonIndex::find(std::string_view value, const ValidationRule& rule) const {
        const uint64_t hash = hashOf(value);
        std::vector<std::string> found;
        const auto first = this->byHash.lower_bound({ hash, rule.from });
        // Adds the key if it matches. False past the last one to visit
        const auto add = [&](std::string_view key) {
            if (found.size() >= rule.limit) {
                return false;
            }
            if (rule.matches(key)) {
                found.emplace_back(key);
            }
            return true;
        };
        const auto isPast = [&](const auto& entry) { return entry.first != hash || rule.isPast(entry.second); };
        if (!rule.reverse) {
            for (auto it = first; it != this->byHash.end() && !isPast(*it) && add(it->second); ++it) {
            }
            return found;
        }
        auto it = !rule.to.empty() ? this->byHash.lower_bound({ hash, rule.to }) : hash == UINT64_MAX ? this->byHash.end() : this->byHash.lower_bound({ hash + 1, "" });
        if (rule.to.empty() || rule.from < rule.to) { // an empty range would go past `first`
            while (it != first) {
                --it;
                if (!add(it->second)) {
                    break;
                }
            }
        }
        return found;
    }

    std::vector<std::string> JsonIndex::keys() const {
        std::vector<std::string> all;
        all.reserve(this->hashes.size());
        for (const auto& [key, hash] : this->hashes) {
            all.push_back(key);
        }
        return all;
    }

} // namespace Zest
