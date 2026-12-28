#pragma once

#include <asio.hpp>
#include <random>

/// A port (the next one is free too) of this process only: ctest runs several tests at once, each in its own process.
/// A port that a single test uses can stay a constant, outside 20000-28999.
inline unsigned short testPort() {
    // The UDP port of the same number, held until the process exits, keeps the other tests away: the server only uses TCP
    static asio::io_context io;
    static asio::ip::udp::socket held(io, asio::ip::udp::v4());
    static const unsigned short port = [] {
        std::random_device random;
        std::error_code ec;
        unsigned short candidate = 0;
        do {
            candidate = static_cast<unsigned short>(20000 + random() % 4500 * 2);
            static_cast<void>(held.bind({ asio::ip::address_v4::loopback(), candidate }, ec));
        } while (ec == asio::error::address_in_use);
        return candidate;
    }();
    return port;
}
