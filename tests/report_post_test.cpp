// SPDX-License-Identifier: GPL-3.0-or-later
// Posts a text to an address, the way reports are sent, and prints the HTTP status. test_report_post.py runs it.
#include "live/report.h"

#include <cstdio>

int main(int count, char** words) {
    if (count != 3) {
        std::fprintf(stderr, "usage: framaleon-post-test URL TEXT\n");
        return 2;
    }
    std::printf("%d\n", framaleon::live::postJson(words[1], words[2]));
}
