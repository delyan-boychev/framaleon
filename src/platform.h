// SPDX-License-Identifier: GPL-3.0-or-later
// The few things that Windows does differently from Linux and macOS.
#pragma once

#include <cstdio>
#include <string>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#else
#include <unistd.h>
#endif

namespace framaleon {

inline int processId() {
#ifdef _WIN32
    return _getpid();
#else
    return getpid();
#endif
}

// Windows would otherwise change line ends inside the raw frames.
inline void useBinaryPipes() {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
}

// Windows would otherwise hold back messages that go to a file, and lose them if the program is ended.
inline void writeMessagesAtOnce() {
#ifdef _WIN32
    std::setvbuf(stderr, nullptr, _IONBF, 0);
#endif
}

// Starts a program that reads its stdin from us.
inline FILE* openPipe(const std::string& command) {
#ifdef _WIN32
    return _popen(command.c_str(), "wb");
#else
    return popen(command.c_str(), "w");
#endif
}

inline int closePipe(FILE* pipe) {
#ifdef _WIN32
    return _pclose(pipe);
#else
    return pclose(pipe);
#endif
}

// Quotes a path for openPipe().
inline std::string shellQuoted(const std::string& path) {
#ifdef _WIN32
    return '"' + path + '"';   // no Windows path has a quote in it
#else
    std::string quoted = "'";
    for (char c : path) {
        if (c == '\'') quoted += "'\\''";
        else quoted += c;
    }
    return quoted + "'";
#endif
}

} // namespace framaleon
