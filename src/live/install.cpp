// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/install.h"
#include <SDL3/SDL.h>
#include <cstdlib>
#include <fstream>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <filesystem>
#else
#include <csignal>
#endif
#ifdef __APPLE__
#include <filesystem>
#include <unistd.h>
#endif

namespace framaleon::live {

namespace {

// Starts a program that goes on when this one has closed.
bool startAlone(const std::vector<std::string>& command) {
    std::vector<const char*> words;
    for (const std::string& word : command) words.push_back(word.c_str());
    words.push_back(nullptr);
    const SDL_PropertiesID wish = SDL_CreateProperties();
    SDL_SetPointerProperty(wish, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, words.data());
    SDL_SetBooleanProperty(wish, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true);
    SDL_Process* const process = SDL_CreateProcessWithProperties(wish);
    SDL_DestroyProperties(wish);
    if (!process) SDL_Log("Framaleon live: the update did not start: %s", SDL_GetError());
    SDL_DestroyProcess(process);   // forgets it, but does not end it
    return process != nullptr;
}

// For tests: a program that takes the installer's place. It counts only together with an update server on this computer.
const char* testInstaller() {
    const char* const url = std::getenv("FRAMALEON_UPDATE_URL");
    return url && std::string_view(url).starts_with("http://127.0.0.1:") ? std::getenv("FRAMALEON_UPDATE_INSTALLER") : nullptr;
}

#if defined(_WIN32) || defined(__APPLE__)
namespace fs = std::filesystem;

fs::path ownFolder() {
    const char* const folder = SDL_GetBasePath();
    return folder ? fs::path(reinterpret_cast<const char8_t*>(folder)) : fs::path();
}
#endif

#ifdef __APPLE__
// Framaleon.app, or nothing.
fs::path bundle() {
    for (fs::path at = ownFolder(); at.has_relative_path(); at = at.parent_path()) {
        if (at.extension() == ".app") return at;
    }
    return {};
}
#endif

} // namespace

bool canInstall() {
    if (testInstaller()) return true;
#if defined(_WIN32)
    std::error_code error;
    return fs::exists(ownFolder() / "unins000.exe", error);
#elif defined(__APPLE__)
    const fs::path app = bundle();
    // macOS runs a new download from a hidden read-only copy until it is moved to Applications.
    return !app.empty() && app.string().find("/AppTranslocation/") == std::string::npos && access(app.c_str(), W_OK) == 0 &&
           access(app.parent_path().c_str(), W_OK) == 0;
#else
    return false;
#endif
}

bool startInstall(const std::string& file, const std::string& version, bool again) {
    const std::string then = again ? "start" : "close";
    if (const char* const test = testInstaller()) return startAlone({test, file, version, then});
#if defined(_WIN32)
    return startAlone({file, "/SILENT", "/SUPPRESSMSGBOXES", "/NORESTART", "/FROMAPP=" + then});
#elif defined(__APPLE__)
    const fs::path app = bundle();
    return startAlone({"/bin/sh", (app / "Contents/Resources/update_macos.sh").string(), std::to_string(getpid()), file,
                       app.string(), version, then});
#else
    return false;
#endif
}

bool installing(const std::string& folder) {
#ifdef _WIN32
    (void)folder;
    return false;
#else
    int process = 0;
    std::ifstream file(folder + "/installing");   // written by update_macos.sh
    return file >> process && process > 1 && kill(process, 0) == 0;
#endif
}

void showThatItRuns() {
#ifdef _WIN32
    CreateMutexW(nullptr, FALSE, L"FramaleonLive");   // Windows closes it with the app
#endif
}

} // namespace framaleon::live
