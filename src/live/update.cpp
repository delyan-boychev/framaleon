// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/http.h"
#include "live/install.h"
#include "live/signature.h"
#include "live/update.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string_view>
#include <utility>

namespace framaleon::live {

namespace {

namespace fs = std::filesystem;

constexpr int kLongestDownload = 3600;   // seconds
constexpr size_t kLargestText = 64 << 10;
constexpr int64_t kLargestFile = 1 << 30;
constexpr size_t kMostNews = 100, kLongestNews = 400;
constexpr std::chrono::milliseconds kRetryAfter[] = {std::chrono::minutes(1), std::chrono::minutes(10)};

#if defined(_WIN32)
constexpr const char* kSystem = "windows-x64";
constexpr UpdateStatus::Way kWay = UpdateStatus::Way::Page;
#elif defined(__APPLE__)
constexpr const char* kSystem = "macos-arm64";
constexpr UpdateStatus::Way kWay = UpdateStatus::Way::Page;
#else
constexpr const char* kSystem = "debian-amd64";
constexpr UpdateStatus::Way kWay = UpdateStatus::Way::Command;
#endif

bool only(std::string_view text, std::string_view allowed) {
    return !text.empty() && text.find_first_not_of(allowed) == std::string_view::npos;
}

// The numbers of "1.10.0", and whether nothing follows them. -1: not a version.
std::array<int, 4> numbers(const std::string& version) {
    std::array<int, 4> out{-1, -1, -1, 0};
    int used = 0;
    if (std::sscanf(version.c_str(), "%4d.%4d.%4d%n", &out[0], &out[1], &out[2], &used) != 3) return {-1, -1, -1, 0};
    out[3] = size_t(used) == version.size();
    return out;
}

// Paths are UTF-8 everywhere in the app.
fs::path pathOf(const std::string& text) { return {std::u8string(text.begin(), text.end())}; }
std::string textOf(const fs::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

std::string hashOf(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::vector<char> part(1 << 20);
    Sha256 sha;
    while (file.read(part.data(), std::streamsize(part.size())) || file.gcount() > 0) {
        sha.add({reinterpret_cast<const uint8_t*>(part.data()), size_t(file.gcount())});
    }
    return sha.hex();
}

std::string quotedForShell(const std::string& text) {
    std::string out = "'";
    for (const char c : text) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

} // namespace

bool newerVersion(const std::string& version, const std::string& than) { return numbers(version) > numbers(than); }

std::optional<Release> readRelease(const std::string& text, const std::string& key) {
    // The last line signs everything above it. Nothing is read before that is checked.
    constexpr std::string_view label = "\nsignature ";
    const size_t end = text.rfind(label);
    if (end == std::string::npos || text.back() != '\n') return std::nullopt;
    const std::string signedText = text.substr(0, end + 1);
    const size_t from = end + label.size();
    if (!signedBy(key, signedText, std::string_view(text).substr(from, text.size() - 1 - from))) return std::nullopt;
    std::istringstream lines(signedText);
    std::string line;
    if (!std::getline(lines, line) || line != "framaleon-update 1") return std::nullopt;
    Release release;
    while (std::getline(lines, line)) {
        std::istringstream words(line);
        std::string what;
        words >> what >> std::ws;
        if (what == "version") {
            words >> release.version;
        } else if (what == "file") {
            std::string system;
            Release::File file;
            words >> system >> file.bytes >> file.sha256 >> file.name;
            // The name becomes a part of a link and of a command.
            if (words.fail() || file.bytes <= 0 || file.bytes > kLargestFile || file.sha256.size() != 64 ||
                !only(file.sha256, "0123456789abcdef") || file.name.front() == '.' || file.name.front() == '-' ||
                !only(file.name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-")) {
                return std::nullopt;
            }
            release.files[system] = std::move(file);
        } else if (what == "news") {
            News entry;
            words >> entry.version >> std::ws;
            std::getline(words, entry.text);
            if (!entry.text.empty() && entry.text.size() <= kLongestNews && release.news.size() < kMostNews) {
                release.news.push_back(std::move(entry));
            }
        }   // anything else is from a later version
    }
    if (!only(release.version, "0123456789.") || !numbers(release.version)[3]) return std::nullopt;
    return release;
}

Updater::Updater(std::string url, std::string key, std::string current, std::string downloads,
                 std::string folder, const std::map<std::string, std::string>& config, std::chrono::milliseconds every)
    : url_(std::move(url)), key_(std::move(key)), current_(std::move(current)), downloads_(std::move(downloads)),
      folder_(std::move(folder)), every_(every) {
    if (const auto found = config.find("updates.check"); found != config.end()) {
        asked_ = true;
        on_ = found->second == "1";
    }
    if (const auto found = config.find("updates.skip"); found != config.end()) skipped_ = found->second;
    if (const auto found = config.find("updates.installing"); found != config.end()) {
        if (found->second == current_) installed_ = current_;
        else failed_ = found->second;
    }
    std::error_code ignored;
    if (!folder_.empty()) fs::remove_all(pathOf(folder_), ignored);
    if (available()) thread_ = std::thread([this] { run(); });
}

Updater::~Updater() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        stopLoading_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void Updater::turn(bool on) {
    asked_ = true;
    {
        std::lock_guard lock(mutex_);
        on_ = on;
    }
    wake_.notify_all();
}

void Updater::checkNow() {
    {
        std::lock_guard lock(mutex_);
        now_ = true;
    }
    wake_.notify_all();
}

void Updater::skip() {
    std::lock_guard lock(mutex_);
    if (newest_) skipped_ = newest_->version;
}

void Updater::load() {
    {
        std::lock_guard lock(mutex_);
        if (!newest_ || step_ == UpdateStatus::Step::Loading) return;
        step_ = UpdateStatus::Step::Loading;
        load_ = true;
        loaded_ = 0;
        stopLoading_ = false;
    }
    wake_.notify_all();
}

void Updater::cancel() { stopLoading_ = true; }

// On the updater's thread. The lock is open while it loads.
void Updater::loadNow(std::unique_lock<std::mutex>& lock, std::string version, Release::File file) {
    lock.unlock();

    std::error_code error;
    fs::create_directories(pathOf(folder_), error);
    const fs::path path = pathOf(folder_) / file.name;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    Sha256 sha;
    int64_t got = 0;
    const bool whole = readUrl(linkTo(version, file.name), kLongestDownload, stopLoading_, [&](std::string_view part) {
        got += int64_t(part.size());
        sha.add({reinterpret_cast<const uint8_t*>(part.data()), part.size()});
        out.write(part.data(), std::streamsize(part.size()));
        const std::lock_guard progress(mutex_);
        loaded_ = got;
        return out.good() && got <= file.bytes;
    });
    out.close();
    const bool saved = out.good(), right = whole && got == file.bytes && sha.hex() == file.sha256;
    if (!saved || !right) fs::remove(path, error);

    lock.lock();
    using Step = UpdateStatus::Step;
    if (saved && right) {
        step_ = Step::Ready;
        file_ = textOf(path);
    } else if (stopLoading_) {
        step_ = Step::Available;
    } else {
        step_ = Step::Failed;
        problem_ = !saved ? "The file could not be saved. Is the disk full?"
                   : whole || got > file.bytes ? "The downloaded file was damaged."
                                               : "The download stopped. Are you connected to the internet?";
    }
}

bool Updater::install(bool again) {
    std::lock_guard lock(mutex_);
    if (!newest_ || step_ != UpdateStatus::Step::Ready) return false;
    // It may have been waiting for hours.
    if (hashOf(pathOf(file_)) != newest_->files.at(kSystem).sha256) problem_ = "The downloaded file is not there any more.";
    else if (!startInstall(file_, newest_->version, again)) problem_ = "The installer did not start.";
    else installing_ = newest_->version;
    if (installing_.empty()) step_ = UpdateStatus::Step::Failed;
    return !installing_.empty();
}

// Beside update.txt, but in the release of this version: the newest one may change in between.
std::string Updater::linkTo(const std::string& version, const std::string& name) const {
    constexpr std::string_view newest = "latest/download/";
    const std::string folder = url_.substr(0, url_.rfind('/') + 1);
    if (!folder.ends_with(newest)) return folder + name;
    return folder.substr(0, folder.size() - newest.size()) + "download/v" + version + "/" + name;
}

UpdateStatus Updater::status() const {
    UpdateStatus status;
    status.current = current_;
    std::lock_guard lock(mutex_);
    if (!newest_) return status;
    const Release::File& file = newest_->files.at(kSystem);
    status.step = step_;
    status.way = folder_.empty() ? kWay : UpdateStatus::Way::Install;
    status.problem = problem_;
    status.loaded = double(loaded_) / double(file.bytes);
    status.version = newest_->version;
    status.skipped = newest_->version == skipped_;
    std::ranges::copy_if(newest_->news, std::back_inserter(status.news),
                         [&](const News& entry) { return newerVersion(entry.version, current_); });
    status.megabytes = double(file.bytes) / 1e6;
    status.link = linkTo(status.version, file.name);
    status.command = "sudo apt install " + quotedForShell(downloads_ + file.name);
    return status;
}

std::string Updater::lastCheck() const {
    std::lock_guard lock(mutex_);
    if (checking_ || now_) return "Checking...";
    if (!checked_) return on_ ? "Not checked yet." : "";
    if (!answered_) return "GitHub did not answer. Are you connected to the internet?";
    if (newest_) return "Framaleon " + newest_->version + " is available.";
    return "You have the newest version, " + current_ + ".";
}

void Updater::write(std::map<std::string, std::string>& config) const {
    if (asked_) config["updates.check"] = on_ ? "1" : "0";
    std::lock_guard lock(mutex_);
    if (!skipped_.empty()) config["updates.skip"] = skipped_;
    if (installing_.empty()) config.erase("updates.installing");
    else config["updates.installing"] = installing_;
}

void Updater::run() {
    auto due = std::chrono::steady_clock::now();
    size_t tries = 0;
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        if (load_) {
            load_ = false;
            if (newest_) loadNow(lock, newest_->version, newest_->files.at(kSystem));
            continue;
        }
        if (!now_ && !on_) {
            wake_.wait(lock);
            continue;
        }
        if (!now_ && std::chrono::steady_clock::now() < due) {
            wake_.wait_until(lock, due);
            continue;
        }
        now_ = false;
        checking_ = true;
        lock.unlock();
        const std::optional<std::string> text = readUrl(url_, kLargestText, stopping_);
        std::optional<Release> release = text ? readRelease(*text, key_) : std::nullopt;
        lock.lock();
        checking_ = false;
        checked_ = std::chrono::steady_clock::now();
        answered_ = release.has_value();
        if (answered_) {
            // An older version is never offered, and one without a file for this system neither.
            const bool offered = newerVersion(release->version, current_) && release->files.contains(kSystem);
            if (!offered) {
                newest_.reset();
            } else if (!newest_ || newest_->version != release->version) {
                step_ = release->version == failed_ ? UpdateStatus::Step::Failed : UpdateStatus::Step::Available;
                problem_ = "The installer did not finish.";
                newest_ = std::move(release);
            }
            tries = 0;
            due = *checked_ + every_;
        } else {
            due = *checked_ + (tries < std::size(kRetryAfter) ? std::min(kRetryAfter[tries++], every_) : every_);
        }
    }
}

} // namespace framaleon::live
