// SPDX-License-Identifier: GPL-3.0-or-later
// The little that Framaleon does on the internet, with the system's own HTTPS. Call these on a thread that may wait.
#pragma once

#include <atomic>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace framaleon::live {

// Posts JSON and returns the HTTP status, or 0 without an answer. Takes a few seconds at most.
int postJson(const std::string& url, const std::string& body);

// Reads a file in parts and follows redirects. Returns whether all of it came. It ends early when `part` returns false, when
// `stop` is set, after `seconds`, or when nothing comes for a few seconds.
bool readUrl(const std::string& url, int seconds, const std::atomic<bool>& stop, const std::function<bool(std::string_view)>& part);

// A small file as a whole. Nothing when it is not there, larger than `most` bytes or takes over ten seconds.
inline std::optional<std::string> readUrl(const std::string& url, size_t most, const std::atomic<bool>& stop) {
    std::string text;
    const bool whole = readUrl(url, 10, stop, [&](std::string_view part) {
        text += part;
        return text.size() <= most;
    });
    return whole ? std::optional(std::move(text)) : std::nullopt;
}

} // namespace framaleon::live
