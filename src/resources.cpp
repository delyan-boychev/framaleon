// SPDX-License-Identifier: GPL-3.0-or-later
#include "resources.h"

#include "config.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace framaleon {

namespace {

namespace fs = std::filesystem;

fs::path programFolder() {
    std::error_code error;
#ifdef _WIN32
    std::wstring name(32768, L'\0');   // the longest path there is
    name.resize(GetModuleFileNameW(nullptr, name.data(), DWORD(name.size())));
    const fs::path program = name;
#elif defined(__APPLE__)
    uint32_t bytes = 0;
    _NSGetExecutablePath(nullptr, &bytes);
    std::string name(bytes, '\0');
    _NSGetExecutablePath(name.data(), &bytes);
    const fs::path program = fs::canonical(name.c_str(), error);
#else
    const fs::path program = fs::read_symlink("/proc/self/exe", error);
#endif
    return program.parent_path();
}

std::string find(const char* name, const char* built) {
    static const fs::path folder = programFolder();
    std::error_code error;
    if (folder.empty()) return built;
    const fs::path here = folder / name;
    if (fs::exists(here, error)) return here.string();
#ifdef __APPLE__
    const fs::path inApp = folder.parent_path() / "Resources" / name;
    if (fs::exists(inApp, error)) return inApp.string();
#endif
    return built;
}

} // namespace

std::string shaderFolder(const std::string& part) {
    static const std::string folder = find("shaders", FRAMALEON_SHADERS);
    return part.empty() ? folder : folder + "/" + part;
}

std::string rifeModelFolder() { return find("models/rife-v4.6-16k", FRAMALEON_RIFE_MODEL); }
std::string hudModelFile() { return find("models/hudmask-d1.flhm", FRAMALEON_HUD_MODEL); }

void useOwnVulkanDriver() {
#ifdef __APPLE__
    const std::string driver = find("vulkan/icd.d/MoltenVK_icd.json", "");
    if (!driver.empty()) setenv("VK_DRIVER_FILES", driver.c_str(), 0);   // 0: what the user has set counts
#endif
}

} // namespace framaleon
