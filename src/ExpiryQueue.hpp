#pragma once

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Zest {

    /// The keys that have an expiry date (in ms), the earliest first. Not thread-safe.
    class ExpiryQueue {
    public:
        /// Gives `key` the date `expiresAt`, 0 for none. @return the one it had, 0 for none.
        uint64_t set(const std::string& key, uint64_t expiresAt) {
            const auto it = this->dates.find(key);
            const uint64_t old = it == this->dates.end() ? 0 : it->second;
            if (old == expiresAt) {
                return old;
            }
            if (old != 0) {
                this->order.erase({ old, it->first });
            }
            if (expiresAt == 0) {
                this->dates.erase(it);
            } else {
                const auto entry = this->dates.insert_or_assign(key, expiresAt).first;
                this->order.emplace(expiresAt, entry->first);
            }
            return old;
        }

        /// The date of `key`, 0 for none.
        uint64_t dateOf(const std::string& key) const {
            const auto it = this->dates.find(key);
            return it == this->dates.end() ? 0 : it->second;
        }

        /// Up to `max` keys whose date is `now` or before, the earliest first. They stay in the queue.
        std::vector<std::string> due(uint64_t now, size_t max) const {
            std::vector<std::string> keys;
            for (auto it = this->order.begin(); it != this->order.end() && it->first <= now && keys.size() < max; ++it) {
                keys.emplace_back(it->second);
            }
            return keys;
        }

        void clear() {
            this->order.clear();
            this->dates.clear();
        }

    private:
        std::unordered_map<std::string, uint64_t> dates;
        std::set<std::pair<uint64_t, std::string_view>> order; // the keys are those of `dates`, which never move
    };

} // namespace Zest
