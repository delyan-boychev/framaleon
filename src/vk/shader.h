// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace framaleon {

// Throws std::runtime_error when the file is missing or malformed.
std::vector<uint32_t> readSpirv(const std::string& path);

} // namespace framaleon
