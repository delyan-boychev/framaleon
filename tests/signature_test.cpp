// SPDX-License-Identifier: GPL-3.0-or-later
// framaleon-signature-test FILE [KEY SIGNATURE]: prints the file's SHA-256, or whether the signature is right.
#include "live/signature.h"
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

int main(int argc, char** argv) {
    if (argc != 2 && argc != 4) return 2;
    std::ifstream file(argv[1], std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(file), {}};
    if (argc == 4) {
        std::puts(framaleon::live::signedBy(argv[2], text, argv[3]) ? "right" : "wrong");
        return 0;
    }
    framaleon::live::Sha256 sha;
    for (size_t at = 0, step = 1; at < text.size(); at += step, step = step % 200 + 1) {   // in parts of many sizes
        const std::string part = text.substr(at, step);
        sha.add({reinterpret_cast<const uint8_t*>(part.data()), part.size()});
    }
    std::puts(sha.hex().c_str());
}
