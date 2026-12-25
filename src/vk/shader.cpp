// SPDX-License-Identifier: GPL-3.0-or-later
#include "vk/shader.h"

#include <fstream>
#include <stdexcept>

namespace framaleon {

std::vector<uint32_t> readSpirv(const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = file ? std::streamoff(file.tellg()) : -1;
    if (size <= 0 || size % 4) throw std::runtime_error("Could not load shader " + path);
    std::vector<uint32_t> code(size_t(size) / 4);
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(code.data()), size) || code[0] != 0x07230203u) {
        throw std::runtime_error("Could not read shader " + path);
    }
    return code;
}

} // namespace framaleon
