// SPDX-License-Identifier: GPL-3.0-or-later
// Looks for a new version, when the user wants it. Nothing is installed without a click.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace framaleon::live {

// Our public key. The secret one signs update.txt when a release is approved (.github/workflows/release.yml). Installed apps
// accept nothing else, so a new key would need a version signed with this one first.
constexpr const char* kUpdateKey = "cdef82c6cf8625198b60e677d47708da9427490c48204b1a7df5366dcb4e5152";

// One entry of the changelog.
struct News {
    std::string version, text;
};

// A release's update.txt, written by scripts/release.py.
struct Release {
    struct File {
        std::string name, sha256;
        int64_t bytes = 0;
    };
    std::string version;
    std::map<std::string, File> files;   // by system, such as "windows-x64"
    std::vector<News> news;              // of this version and the ones before, the newest first
};
// Nothing when the text is not signed with the key, for example the login page of a hotel's network.
std::optional<Release> readRelease(const std::string& text, const std::string& key);
// 1.10.0 is newer than 1.9.0, and 1.1.0 than 1.1.0-dev.
bool newerVersion(const std::string& version, const std::string& than);

// What the interface shows about a new version.
struct UpdateStatus {
    enum class Step { None, Available, Loading, Ready, Failed } step = Step::None;
    enum class Way {
        Install,   // the app does it by itself
        Command,   // the system's package manager does it, with a command that the user runs
        Page,      // the user opens the downloaded file
    } way = Way::Page;
    std::string version, current;
    bool skipped = false;   // the user does not want to hear of this version: only the settings show it
    std::vector<News> news;   // of every version since the current one
    double megabytes = 0;
    double loaded = 0;      // 0 to 1
    std::string link;       // the download
    std::string command;
    std::string problem;    // why it failed
};

// Checks at the start and every two hours, on a thread of its own. Without an answer it tries again a little later, and says
// nothing: a game matters more than an update.
class Updater {
public:
    // An empty url: this build does not check. downloads: the browser's folder, for the command. folder: for the file that the app
    // loads by itself, empty when it cannot replace itself. What is in there from the last time is deleted.
    Updater(std::string url, std::string key, std::string current, std::string downloads, std::string folder,
            const std::map<std::string, std::string>& config, std::chrono::milliseconds every = std::chrono::hours(2));
    ~Updater();
    Updater(const Updater&) = delete;
    Updater& operator=(const Updater&) = delete;

    bool available() const { return !url_.empty(); }
    bool asked() const { return asked_; }   // whether the user has said yes or no
    bool on() const { return on_; }
    void turn(bool on);
    void checkNow();
    void skip();   // this version
    // Only for Way::Install: loads the new version and checks it. Then install() starts the installer, and the app closes.
    void load();
    void cancel();
    bool install(bool again);   // again: and starts the new version. False: it failed, and status() says why
    void installAtClose(bool wanted) { atClose_ = wanted; }
    bool atClose() const { return atClose_; }
    // The version that this start has installed, once.
    std::string justInstalled() { return std::exchange(installed_, {}); }
    UpdateStatus status() const;
    std::string lastCheck() const;   // for the settings

    void write(std::map<std::string, std::string>& config) const;

private:
    void run();
    void loadNow(std::unique_lock<std::mutex>& lock, std::string version, Release::File file);
    std::string linkTo(const std::string& version, const std::string& name) const;

    const std::string url_, key_, current_, downloads_, folder_;
    const std::chrono::milliseconds every_;
    bool asked_ = false;
    std::atomic<bool> on_{false}, stopping_{false}, stopLoading_{false}, atClose_{false};
    std::string installed_;
    mutable std::mutex mutex_;   // for all below
    std::condition_variable wake_;
    bool now_ = false, checking_ = false, answered_ = false;
    std::optional<std::chrono::steady_clock::time_point> checked_;
    std::optional<Release> newest_;   // newer than this one
    std::string skipped_;
    UpdateStatus::Step step_ = UpdateStatus::Step::Available;   // of newest_
    bool load_ = false;
    int64_t loaded_ = 0;
    std::string file_, problem_, installing_;
    std::string failed_;   // the version whose installer did not finish
    std::thread thread_;
};

} // namespace framaleon::live
