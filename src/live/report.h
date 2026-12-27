// SPDX-License-Identifier: GPL-3.0-or-later
// Reports about problems, speed and the computer. Nothing is sent before the user has chosen what to share. PRIVACY.md
// tells users what a report holds: keep the two the same.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace framaleon::live {

// What the user agreed to share.
struct ReportChoice {
    // Raise it when reports get something new to hold, so that everyone is asked again.
    static constexpr int kQuestion = 2;
    int answered = 0;   // the question answered last; 0: none
    bool problems = false, speed = false, computer = false;
    bool open() const { return answered < kQuestion; }
    bool any() const { return !open() && (problems || speed || computer); }
    bool operator==(const ReportChoice&) const = default;
};

using ReportValue = std::variant<std::string, double, bool>;
using ReportFields = std::vector<std::pair<std::string, ReportValue>>;

struct Report {
    std::string problem;   // what went wrong, or ""
    ReportFields settings, state, speed, computer;   // state: what the app was doing
};

// The report as JSON, with only the chosen parts. `code` names it, so that its sender can delete it.
std::string reportJson(const Report& report, const ReportChoice& choice, const std::string& code);

// A message without file names, folders and the names in `secrets`.
std::string cleanMessage(std::string text, const std::vector<std::string>& secrets);
// A device's model, or "other" for a name that may be a person's ("Anna's iPhone").
std::string cleanModel(const std::string& name);

std::string systemName();      // "Debian GNU/Linux 13 (trixie)"
std::string processorName();

// Posts JSON and returns the HTTP status, or 0 without an answer. Takes a few seconds at most.
int postJson(const std::string& url, const std::string& body);

// Decides what may be sent, and sends it on a thread of its own. Tries again when the server does not answer.
class Reporter {
public:
    // An empty url: this build sends nothing. The settings file's values keep the choice and the codes sent.
    Reporter(std::string url, const std::map<std::string, std::string>& config);
    ~Reporter();
    Reporter(const Reporter&) = delete;
    Reporter& operator=(const Reporter&) = delete;

    bool available() const { return !url_.empty(); }
    const ReportChoice& choice() const { return choice_; }
    void choose(const ReportChoice& choice);

    // Each problem goes out once a day, and so does the speed and computer report.
    void sendProblem(const Report& report);
    // The user has seen this one problem and agreed to send it, whatever the choice is.
    void sendAgreed(const Report& report);
    // Whether to ask about a crash: once a day, and only who shares no problems.
    bool mayAsk() const;
    void asked();
    bool asks() const { return ask_; }   // the setting
    void setAsk(bool on);
    void sendUsual(const Report& report);
    bool usualDue() const;
    // Asks the server to delete every report this computer has sent.
    void deleteSent();
    size_t sent() const;
    std::string status() const;   // about the last deletion, or ""

    // The app closes: tries once more to send what waits, but no longer than this.
    void finish(double seconds);

    // Whether write() has something new for the settings file.
    bool takeChanged();
    void write(std::map<std::string, std::string>& config) const;

private:
    struct Job {
        std::string code, body;   // no code: a deletion
        std::vector<std::string> codes;
        int tries = 0;
        std::chrono::steady_clock::time_point due{};   // not before
    };
    void sendProblem(const Report& report, ReportChoice choice);
    void send(const Report& report, const ReportChoice& choice, const std::string& key);
    void remember(const std::string& key);   // with mutex_ held
    bool sentToday(const std::string& key) const;
    void run();

    std::string url_;
    ReportChoice choice_;
    bool ask_ = true;   // about a crash
    mutable std::mutex mutex_;
    std::condition_variable wake_, idle_;
    std::deque<Job> jobs_;
    std::map<std::string, int64_t> codes_;   // of the reports the server has, and the day they were sent
    int64_t day_ = 0;
    std::vector<std::string> today_;         // what was sent or asked on day_
    std::string status_;
    bool changed_ = false, stopping_ = false, sending_ = false, closing_ = false;
    std::thread thread_;
};

// A file that is there while the app runs. One left behind means that the app did not close normally.
class RunMarker {
public:
    // Returns what the last run left behind: no problem when it closed normally. secrets: for cleanMessage.
    Report start(const std::string& path, const std::vector<std::string>& secrets);
    void doing(const ReportFields& state);     // for the report, should this run end now
    void failed(const std::string& message);   // what ended this run
    void closed();

private:
    void write() const;

    std::string path_, message_, state_;
    std::vector<std::string> secrets_;
};

} // namespace framaleon::live
