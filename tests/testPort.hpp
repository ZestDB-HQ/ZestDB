#pragma once

#include <asio.hpp>
#include <random>

/// A port (the next one is free too) of this process only: ctest runs several tests at once, each in its own process.
/// A port that a single test uses can stay a constant, outside 20000-28999.
/// The fixtures also name their folder after it: the address of an object can be the same in every process (always with TSan).
inline unsigned short testPort() {
    // The UDP port of the same number, held until the process exits, keeps the other tests away: the server only uses TCP
    static asio::io_context io;
    static asio::ip::udp::socket held(io);
    static const unsigned short port = [] {
        std::random_device random;
        while (true) {
            const auto candidate = static_cast<unsigned short>(20000 + random() % 4500 * 2);
            std::error_code taken;
            held = asio::ip::udp::socket(io, asio::ip::udp::v4());
            static_cast<void>(held.bind({ asio::ip::address_v4::loopback(), candidate }, taken));
            for (int i = 0; i < 2 && !taken; i++) { // another program may use the TCP one, or Windows may have reserved it
                static_cast<void>(asio::ip::tcp::socket(io, asio::ip::tcp::v4()).bind({ asio::ip::tcp::v4(), static_cast<unsigned short>(candidate + i) }, taken));
            }
            if (!taken) {
                return candidate;
            }
        }
    }();
    return port;
}
