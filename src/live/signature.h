// SPDX-License-Identifier: GPL-3.0-or-later
// Whether a file comes from us: Ed25519 (RFC 8032) and SHA-256, the same code on every system.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace framaleon::live {

// Fed in parts, for files that are too large for the memory.
class Sha256 {
public:
    void add(std::span<const uint8_t> data);
    std::string hex();   // ends it

private:
    void block(const uint8_t* data);

    std::array<uint32_t, 8> state_ = initial();
    std::array<uint8_t, 64> rest_{};
    uint64_t bytes_ = 0;

    static std::array<uint32_t, 8> initial();
};

// The key and the signature in hexadecimal, 64 and 128 characters. Anything else is a no.
bool signedBy(std::string_view publicKey, std::string_view text, std::string_view signature);

} // namespace framaleon::live
