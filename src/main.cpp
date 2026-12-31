#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <algorithm>
#include <climits>
#include <sys/resource.h>
#endif

#include "Logger.hpp"
#include "ZestDB.hpp"

/// Demo load started by `zestdb pop`: writes one million keys (`key_<i>` = `val_<i>`) and logs how long it took.
void populate(Zest::ZestDB* db) {
    auto start = std::chrono::high_resolution_clock::now();

    for (int i = 0; i < 1000000 && db->isRunning(); ++i) {
        db->execCmd(std::format("s key_{} \"val_{}\"", i, i));
    }

    auto end = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> diff = end - start;

    Zest::ZestLog(Zest::LogLevel::Info, std::format("1 Million keys in : {} seconds", std::to_string(diff.count())));
}

static void stop(Zest::ZestDB& db) {
    db.waitForHttp(); // the HTTP server ignores a stop that comes before it listens
    db.stop();
}

/// Held by the console while it uses the database, then by run() for good once the database closes.
static std::mutex consoleMutex;

/// The interactive console: reads commands from stdin and runs them as the admin user `ZestLocalAdmin`.
/// `q` / `quit` stops the database; end of input (Ctrl+D, a closed pipe) leaves the loop.
void cmd(Zest::ZestDB* db) {
    std::string line;
    while (true) {
        std::cout << "zestdb> ";
        if (!std::getline(std::cin, line)) {
            break;
        }

        if (line.empty()) {
            continue;
        }

        std::lock_guard<std::mutex> lock(consoleMutex);
        std::istringstream iss(line);
        std::string cmd;
        iss >> cmd;

        if (cmd == "q" || cmd == "quit") {
            std::cout << "Goodbye!\n" << std::flush;
            asio::post(db->ioContext(), [db] { stop(*db); });
            break;
        } else if (Zest::ZestDB::isObserve(line)) {
            Zest::ZestLog(Zest::LogLevel::Warning, "observe needs a client connection: it cannot run in the console");
        } else {
            try {
                std::cout << Zest::ZestDB::responseToJson(db->execCmd(line, Zest::Role::Admin, true, "ZestLocalAdmin")) << '\n' << std::flush;
            } catch (const std::exception& e) {
                Zest::ZestLog(Zest::LogLevel::Error, std::format("Command failed with an exception: {}", e.what()));
            }
        }
    }
}

/// Lets the process open as many files as the system allows it: each segment takes one, and so does each connection.
static void raiseFileLimit() {
#ifndef _WIN32
    rlimit files{};
    if (getrlimit(RLIMIT_NOFILE, &files) == 0) {
        files.rlim_cur = files.rlim_max;
#ifdef __APPLE__
        files.rlim_cur = std::min<rlim_t>(OPEN_MAX, files.rlim_max); // it refuses more
#endif
        setrlimit(RLIMIT_NOFILE, &files);
    }
#endif
}

/// Starts the database, the console, the signal handler and the HTTP stats server.
/// Threads: the console reads stdin, `ioThread` runs the signal handler and stop(), and the main thread serves HTTP
/// until stop().
static int run(int argc, char** argv) {
    Zest::ZestDB db;

    asio::signal_set signals(db.ioContext(), SIGINT, SIGTERM);

    signals.async_wait([&](const asio::error_code& error, int) {
        if (!error) {
            Zest::ZestLog(Zest::LogLevel::Warning, "Interrupt signal detected, exiting...");
            stop(db);
        }
    });

    std::thread popThread;
    if (argc > 1 && std::string(argv[1]) == "pop") {
        popThread = std::thread(populate, &db);
    }

    // Detached: nothing portable interrupts a read of stdin, so it may still be waiting for a line at exit
    std::thread(cmd, &db).detach();

    std::thread ioThread([&db]() { db.ioContext().run(); });

    if (!db.serveHttp()) {
        Zest::ZestLog(Zest::LogLevel::Error, std::format("HTTP server: cannot listen on port {}", db.getSettings().WebPort));
    }

    ioThread.join();
    if (popThread.joinable()) {
        popThread.join();
    }
    consoleMutex.lock(); // never released: the console must not use the database from here on

    return 0;
}

/// Prints the version (`--version`) or runs the server; a startup failure (missing config.yaml, invalid setting, port in
/// use...) is logged instead of ending in std::terminate.
int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--version") {
        std::cout << "ZestDB " ZESTDB_VERSION "\n";
        return 0;
    }
    raiseFileLimit();
    try {
        const int code = run(argc, argv);
        std::cout.flush();
        std::_Exit(code); // a normal exit could wait for stdin, which the console thread may still be reading
    } catch (const std::exception& e) {
        Zest::ZestLog(Zest::LogLevel::Critical, std::format("ZestDB stopped: {}", e.what()));
        return 1;
    }
}
