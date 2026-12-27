// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <vulkan/vulkan.h>

#include <stdexcept>
#include <string>

namespace framaleon {

// Throws when a call failed, with its name.
inline void checkVk(VkResult result, const char* what) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(what) + " failed: VkResult " + std::to_string(int(result)));
}

} // namespace framaleon
