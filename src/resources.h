// SPDX-License-Identifier: GPL-3.0-or-later
// Where the shaders and models are: in the program's own folder, else where they were when it was built.
#pragma once

#include <string>

namespace framaleon {

std::string shaderFolder(const std::string& part = {});   // part: "rife", "enhance" or none
std::string rifeModelFolder();
std::string hudModelFile();
// In the Mac app: only its own Vulkan driver, not Homebrew's as well. Call it before anything uses Vulkan.
void useOwnVulkanDriver();

} // namespace framaleon
