#pragma once

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

/// A port (the next one is free too) of this process only: ctest runs several tests at once, each in its own process.
/// A port that a single test uses can stay a constant, outside 20000-28999.
inline unsigned short testPort() {
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = getpid();
#endif
    return static_cast<unsigned short>(20000 + pid % 4500 * 2);
}
