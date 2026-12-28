#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iostream>
#include <libzippp/libzippp.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <regex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>

#include "IndexManager.hpp"
#include "Logger.hpp"
#include "ZestDB.hpp"

namespace Zest {

    namespace fs = std::filesystem;

    static std::string toHex(std::span<const unsigned char> bytes) {
        std::string hex;
        for (const unsigned char byte : bytes) {
            hex += std::format("{:02x}", byte);
        }
        return hex;
    }

    std::string sha256(const std::string& str) {
        EVP_MD_CTX* context = EVP_MD_CTX_new();
        const EVP_MD* md = EVP_sha256();
        unsigned char hash[EVP_MAX_MD_SIZE];
        unsigned int lengthOfHash = 0;

        EVP_DigestInit_ex(context, md, nullptr);
        EVP_DigestUpdate(context, str.c_str(), str.size());
        EVP_DigestFinal_ex(context, hash, &lengthOfHash);

        EVP_MD_CTX_free(context);

        return toHex({ hash, lengthOfHash });
    }

    std::string slowHash(const std::string& tokenHash, const std::string& saved) {
        std::array<unsigned char, 32> bytes{};
        std::string salt;
        if (!saved.empty()) {
            salt = saved.substr(SLOW_HASH.size(), 32);
        } else if (RAND_bytes(bytes.data(), 16) == 1) {
            salt = toHex(std::span(bytes).first(16));
        }
        // N, r and p as OWASP advises them for 16 MB: about 0.2 s
        if (salt.empty() || EVP_PBE_scrypt(tokenHash.data(), tokenHash.size(), reinterpret_cast<const unsigned char*>(salt.data()), salt.size(), 16384, 8, 5, 0, bytes.data(), bytes.size()) != 1) {
            throw std::runtime_error("cannot hash a password");
        }
        return std::format("{}{}-{}", SLOW_HASH, salt, toHex(bytes));
    }

    static bool sameHash(const std::string& a, const std::string& b) {
        return a.size() == b.size() && CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
    }

    bool ZestDB::validateToken(const std::string& username, const std::string& token) {
        return this->authenticate(username, token).has_value();
    }

    std::optional<Role> ZestDB::authenticate(const std::string& username, const std::string& token) {
        const std::string actual = sha256(token);
        std::string saved;
        {
            std::shared_lock<std::shared_mutex> lock(this->usersMtx);
            auto it = this->users.find(username);
            if (it == this->users.end()) {
                return std::nullopt;
            }
            const UserEntry& user = it->second;
            if (!user.tokenHash.empty() || !user.savedHash.starts_with(SLOW_HASH)) {
                return sameHash(actual, user.tokenHash) ? std::optional<Role>(user.role) : std::nullopt;
            }
            saved = user.savedHash;
        }
        // An unknown name got its answer sooner, which gives it away. Hashing for it too would let anyone keep the CPU busy: only
        // the failures of the known names are counted.
        if (!sameHash(slowHash(actual, saved), saved)) {
            return std::nullopt;
        }
        std::unique_lock<std::shared_mutex> lock(this->usersMtx);
        auto it = this->users.find(username);
        if (it == this->users.end() || it->second.savedHash != saved) {
            return std::nullopt; // changed meanwhile
        }
        it->second.tokenHash = actual;
        return it->second.role;
    }

    std::optional<Role> ZestDB::roleOf(const std::string& username) const {
        std::shared_lock<std::shared_mutex> lock(this->usersMtx);
        auto it = this->users.find(username);
        if (it == this->users.end()) {
            return std::nullopt;
        }
        return it->second.role;
    }

    std::optional<UserRights> ZestDB::rightsOf(const std::string& username, const std::string& tokenHash) const {
        std::shared_lock<std::shared_mutex> lock(this->usersMtx);
        auto it = this->users.find(username);
        if (it == this->users.end() || it->second.tokenHash != tokenHash) {
            return std::nullopt;
        }
        return UserRights{ it->second.role, it->second.keyPrefix };
    }

    std::shared_ptr<UserLimiter> ZestDB::limiterOf(const std::string& username) const {
        std::shared_lock<std::shared_mutex> lock(this->usersMtx);
        auto it = this->limiters.find(username);
        return it == this->limiters.end() ? nullptr : it->second;
    }

    void ZestDB::rebuildLimiters() {
        std::unordered_map<std::string, std::shared_ptr<UserLimiter>> rebuilt;
        for (const auto& [name, user] : this->users) {
            if (user.limits.unlimited()) {
                continue;
            }
            auto it = this->limiters.find(name);
            if (it != this->limiters.end()) {
                it->second->reconfigure(user.limits);
                rebuilt.emplace(name, it->second);
            } else {
                rebuilt.emplace(name, std::make_shared<UserLimiter>(user.limits));
            }
        }
        this->limiters = std::move(rebuilt);
    }

    static constexpr unsigned int MAX_AUTH_FAILURES = 5;
    static constexpr std::chrono::seconds AUTH_LOCKOUT{ 60 };

    /// The address the failures of `ip` are counted for: an IPv6 client usually owns a whole /64 network, and could take
    /// a new address for each attempt, so its last 64 bits are left out.
    static std::string lockoutAddress(const std::string& ip) {
        std::error_code ec;
        const auto address = asio::ip::make_address_v6(ip, ec);
        if (ec) {
            return ip; // IPv4
        }
        auto bytes = address.to_bytes();
        std::fill(bytes.begin() + 8, bytes.end(), static_cast<unsigned char>(0));
        return asio::ip::address_v6(bytes).to_string();
    }

    bool ZestDB::authAllowed(const std::string& username, const std::string& ip) {
        std::lock_guard<std::mutex> lock(this->authFailuresMtx);
        auto it = this->authFailures.find({ username, lockoutAddress(ip) });
        return it == this->authFailures.end() || it->second.first < MAX_AUTH_FAILURES || std::chrono::steady_clock::now() >= it->second.second;
    }

    void ZestDB::recordAuthResult(const std::string& username, const std::string& ip, bool success) {
        const std::pair key(username, lockoutAddress(ip));
        const bool known = this->roleOf(username).has_value(); // only those are kept: anyone can send any name, of any size
        std::lock_guard<std::mutex> lock(this->authFailuresMtx);
        if (success) {
            this->authFailures.erase(key);
            return;
        }
        if (!known) {
            return;
        }

        const auto now = std::chrono::steady_clock::now();
        if (this->authFailures.size() > 10000) {
            std::erase_if(this->authFailures, [now](const auto& entry) { return now >= entry.second.second; });
        }
        auto& [failures, until] = this->authFailures[key];
        if (now >= until) {
            failures = 0;
        }
        failures++;
        until = now + AUTH_LOCKOUT;
    }

    bool ZestDB::isAddressAllowed(const std::string& ip) {
        std::shared_lock<std::shared_mutex> lock(this->writeMtx);
        return std::regex_match(ip, this->settings.NetworkValidation);
    }

} // namespace Zest
