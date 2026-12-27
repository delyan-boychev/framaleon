// SPDX-License-Identifier: GPL-3.0-or-later
// Posts a text to an address, the way reports are sent, and prints the HTTP status. Without a text it reads the address, the way
// the update check does, and prints what it got. test_http.py runs it.
#include "live/http.h"

#include <atomic>
#include <cstdio>
#include <optional>
#include <string>

int main(int count, char** words) {
    using namespace framaleon::live;
    if (count == 3) {
        std::printf("%d\n", postJson(words[1], words[2]));
        return 0;
    }
    if (count != 2) {
        std::fprintf(stderr, "usage: framaleon-http-test URL [TEXT]\n");
        return 2;
    }
    const std::atomic<bool> stop{false};
    const std::optional<std::string> text = readUrl(words[1], 64 << 10, stop);
    if (!text) return 1;
    std::fwrite(text->data(), 1, text->size(), stdout);
}
