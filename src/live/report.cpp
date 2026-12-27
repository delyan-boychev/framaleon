// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/http.h"
#include "live/report.h"

#include "config.h"
#include "platform.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#endif
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

namespace framaleon::live {

namespace {

constexpr int kKeepDays = 90;           // as long as the server keeps a report
constexpr size_t kLongestText = 300;
constexpr int kProblemsADay = 5;

int64_t today() {
    using namespace std::chrono;
    return duration_cast<hours>(system_clock::now().time_since_epoch()).count() / 24;
}

std::string quoted(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (byte < 0x20) {
            out += ' ';
        } else {
            out += c;
        }
    }
    return out + "\"";
}

std::string number(double value) {
    if (!std::isfinite(value)) return "null";
    char text[32];
    std::snprintf(text, sizeof text, "%.2f", value);
    std::string out = text;
    if (out.find('.') != std::string::npos) {
        while (out.back() == '0') out.pop_back();
        if (out.back() == '.') out.pop_back();
    }
    return out == "-0" ? "0" : out;
}

void addSection(std::string& out, const char* name, const ReportFields& fields) {
    if (fields.empty()) return;
    out += ",\n  \"" + std::string(name) + "\": {";
    const char* between = "\n    ";
    for (const auto& [key, value] : fields) {
        out += between + quoted(key) + ": ";
        if (const auto* text = std::get_if<std::string>(&value)) out += quoted(text->substr(0, kLongestText));
        else if (const auto* flag = std::get_if<bool>(&value)) out += *flag ? "true" : "false";
        else out += number(std::get<double>(value));
        between = ",\n    ";
    }
    out += "\n  }";
}

std::string newCode() {
    std::random_device random;
    std::string code;
    for (int i = 0; i < 4; ++i) {
        char part[9];
        std::snprintf(part, sizeof part, "%08x", unsigned(random()));
        code += part;
    }
    return code;
}

void replaceAll(std::string& text, const std::string& from, const std::string& to) {
    for (size_t at = 0; (at = text.find(from, at)) != std::string::npos; at += to.size()) text.replace(at, from.size(), to);
}

std::vector<std::string> split(const std::string& text) {
    std::vector<std::string> parts;
    std::istringstream in(text);
    for (std::string part; std::getline(in, part, ',');) {
        if (!part.empty()) parts.push_back(part);
    }
    return parts;
}

bool processRuns(long id) {
#ifdef _WIN32
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(id));
    if (!process) return false;
    DWORD code = 0;
    const bool runs = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    CloseHandle(process);
    return runs;
#else
    return id > 0 && kill(pid_t(id), 0) == 0;
#endif
}

#ifdef __APPLE__
std::string systemValue(const char* name) {
    char text[256] = "";
    size_t size = sizeof text - 1;
    return sysctlbyname(name, text, &size, nullptr, 0) == 0 ? text : "";
}
#endif

} // namespace

std::string reportJson(const Report& report, const ReportChoice& choice, const std::string& code) {
#if defined(_WIN32)
    const char* const system = "Windows";
#elif defined(__APPLE__)
    const char* const system = "macOS";
#else
    const char* const system = "Linux";
#endif
    std::string out = "{\n  \"code\": " + quoted(code) + ",\n  \"version\": " + quoted(FRAMALEON_VERSION) +
                      ",\n  \"system\": " + quoted(system);
    if (choice.problems && !report.problem.empty()) {
        out += ",\n  \"problem\": " + quoted(report.problem.substr(0, kLongestText));
    }
    if (choice.problems || choice.speed) {
        addSection(out, "settings", report.settings);
        addSection(out, "state", report.state);
    }
    if (choice.speed) addSection(out, "speed", report.speed);
    if (choice.computer) addSection(out, "computer", report.computer);
    return out + "\n}\n";
}

std::string cleanMessage(std::string text, const std::vector<std::string>& secrets) {
    std::vector<std::string> names = secrets;
    std::sort(names.begin(), names.end(), [](const auto& a, const auto& b) { return a.size() > b.size(); });
    for (const std::string& name : names) {
        if (name.size() >= 3) replaceAll(text, name, "<name>");
    }
    // A path may hold spaces. So everything after its first slash goes, up to a character that ends it.
    std::string out;
    for (size_t i = 0; i < text.size();) {
        const bool drive = i + 2 < text.size() && std::isalpha(static_cast<unsigned char>(text[i])) && text[i + 1] == ':' &&
                           (text[i + 2] == '\\' || text[i + 2] == '/');
        const bool begins = i == 0 || std::string_view(" \"'(=:").find(text[i - 1]) != std::string_view::npos;
        if (begins && (drive || text[i] == '/' || text[i] == '\\' || text[i] == '~')) {
            out += "<file>";
            i += drive ? 2 : 0;
            while (i < text.size() && std::string_view("\"'):;,\n").find(text[i]) == std::string_view::npos) ++i;
        } else {
            out += text[i++];
        }
    }
    return out.substr(0, kLongestText);
}

std::string cleanModel(const std::string& name) {
    // Phones and headsets are named after their owners: with an apostrophe in many languages, "von" or "de" in others.
    for (const char* sign : {"'", "\xE2\x80\x99", "iPhone", "iPad", "/", "\\", "@"}) {
        if (name.find(sign) != std::string::npos) return "other";
    }
    return name.substr(0, 80);
}

std::string systemName() {
#if defined(_WIN32)
    // GetVersionEx gives the version that the program's manifest names.
    using Get = LONG(WINAPI*)(OSVERSIONINFOW*);
    OSVERSIONINFOW version{};
    version.dwOSVersionInfoSize = sizeof version;
    const HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    const auto get = nt ? reinterpret_cast<Get>(reinterpret_cast<void*>(GetProcAddress(nt, "RtlGetVersion"))) : nullptr;
    if (!get || get(&version) != 0) return "Windows";
    return std::string("Windows ") + (version.dwBuildNumber >= 22000 ? "11" : std::to_string(version.dwMajorVersion)) +
           " build " + std::to_string(version.dwBuildNumber);
#elif defined(__APPLE__)
    return "macOS " + systemValue("kern.osproductversion");
#else
    std::ifstream in("/etc/os-release");
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("PRETTY_NAME=", 0) != 0) continue;
        std::string name = line.substr(12);
        name.erase(std::remove(name.begin(), name.end(), '"'), name.end());
        return name;
    }
    return "Linux";
#endif
}

std::string processorName() {
#if defined(_WIN32)
    char name[128] = "";
    DWORD size = sizeof name;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString",
                     RRF_RT_REG_SZ, nullptr, name, &size) != ERROR_SUCCESS) {
        return "";
    }
    std::string text = name;
    while (!text.empty() && text.back() == ' ') text.pop_back();
    return text;
#elif defined(__APPLE__)
    return systemValue("machdep.cpu.brand_string");
#else
    std::ifstream in("/proc/cpuinfo");
    for (std::string line; std::getline(in, line);) {
        const size_t colon = line.find(": ");
        if (line.rfind("model name", 0) == 0 && colon != std::string::npos) return line.substr(colon + 2);
    }
    return "";
#endif
}

Reporter::Reporter(std::string url, const std::map<std::string, std::string>& config) : url_(std::move(url)) {
    const auto value = [&](const char* key) {
        const auto found = config.find(key);
        return found == config.end() ? std::string() : found->second;
    };
    choice_.answered = std::atoi(value("reports.answered").c_str());
    choice_.problems = value("reports.problems") == "1";
    choice_.speed = value("reports.speed") == "1";
    choice_.computer = value("reports.computer") == "1";
    ask_ = value("reports.ask") != "0";
    day_ = std::atoll(value("reports.day").c_str());
    today_ = split(value("reports.today"));
    for (const std::string& entry : split(value("reports.codes"))) {
        const size_t colon = entry.find(':');
        if (colon == std::string::npos) continue;
        const int64_t day = std::atoll(entry.c_str() + colon + 1);
        if (today() - day <= kKeepDays) codes_[entry.substr(0, colon)] = day;
    }
    if (available()) thread_ = std::thread([this] { run(); });
}

Reporter::~Reporter() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        jobs_.clear();
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void Reporter::write(std::map<std::string, std::string>& config) const {
    config["reports.answered"] = std::to_string(choice_.answered);
    config["reports.problems"] = choice_.problems ? "1" : "0";
    config["reports.speed"] = choice_.speed ? "1" : "0";
    config["reports.computer"] = choice_.computer ? "1" : "0";
    config["reports.ask"] = ask_ ? "1" : "0";
    std::lock_guard lock(mutex_);
    std::string codes, sent;
    for (const auto& [code, day] : codes_) codes += (codes.empty() ? "" : ",") + code + ":" + std::to_string(day);
    for (const std::string& key : today_) sent += (sent.empty() ? "" : ",") + key;
    config["reports.codes"] = codes;
    config["reports.day"] = std::to_string(day_);
    config["reports.today"] = sent;
}

bool Reporter::sentToday(const std::string& key) const {
    std::lock_guard lock(mutex_);
    return day_ == today() && std::find(today_.begin(), today_.end(), key) != today_.end();
}

void Reporter::sendProblem(const Report& report) {
    if (choice_.any() && choice_.problems) sendProblem(report, choice_);
}

void Reporter::sendAgreed(const Report& report) {
    sendProblem(report, {ReportChoice::kQuestion, /*problems=*/true, false, false});
}

void Reporter::sendProblem(const Report& report, ReportChoice choice) {
    if (report.problem.empty()) return;
    uint32_t hash = 2166136261u;
    for (const char c : report.problem) hash = (hash ^ static_cast<unsigned char>(c)) * 16777619u;
    {
        std::lock_guard lock(mutex_);
        const auto problems = std::count_if(today_.begin(), today_.end(),
                                            [](const auto& key) { return key != "usual" && key != "asked"; });
        if (day_ == today() && problems >= kProblemsADay) return;
    }
    choice.speed = false;   // it has a report of its own
    send(report, choice, std::to_string(hash));
}

bool Reporter::mayAsk() const {
    return available() && !choice_.open() && !choice_.problems && ask_ && !sentToday("asked");
}

void Reporter::choose(const ReportChoice& choice) {
    choice_ = choice;
    if (choice.any()) return;
    std::lock_guard lock(mutex_);   // no longer wanted: a report that waits for another try
    std::erase_if(jobs_, [](const Job& job) { return !job.code.empty() && job.tries > 0; });
}

void Reporter::asked() {
    std::lock_guard lock(mutex_);
    remember("asked");
}

void Reporter::setAsk(bool on) {
    std::lock_guard lock(mutex_);
    ask_ = on;
    changed_ = true;
}

bool Reporter::usualDue() const {
    return available() && choice_.any() && (choice_.speed || choice_.computer) && !sentToday("usual");
}

void Reporter::sendUsual(const Report& report) {
    if (!usualDue()) return;
    Report usual = report;
    usual.problem.clear();
    if (!choice_.speed) {
        usual.settings.clear();
        usual.state.clear();
    }
    send(usual, choice_, "usual");
}

void Reporter::remember(const std::string& key) {
    if (day_ != today()) today_.clear();
    day_ = today();
    today_.push_back(key);
    changed_ = true;
}

void Reporter::send(const Report& report, const ReportChoice& choice, const std::string& key) {
    if (!available() || sentToday(key)) return;
    const std::string code = newCode();
    std::lock_guard lock(mutex_);
    remember(key);
    // Kept from now on: the answer can get lost although the report arrived.
    codes_[code] = day_;
    jobs_.push_back({.code = code, .body = reportJson(report, choice, code), .codes = {}});
    wake_.notify_all();
}

void Reporter::deleteSent() {
    std::lock_guard lock(mutex_);
    if (codes_.empty() || !available()) return;
    Job job;
    job.body = "{\"codes\": [";
    for (const auto& [code, day] : codes_) {
        job.body += (job.codes.empty() ? "\"" : ", \"") + code + "\"";
        job.codes.push_back(code);
    }
    job.body += "]}\n";
    jobs_.push_back(std::move(job));
    status_ = "Deleting...";
    wake_.notify_all();
}

size_t Reporter::sent() const {
    std::lock_guard lock(mutex_);
    return codes_.size();
}

std::string Reporter::status() const {
    std::lock_guard lock(mutex_);
    return status_;
}

bool Reporter::takeChanged() {
    std::lock_guard lock(mutex_);
    return std::exchange(changed_, false);
}

constexpr std::chrono::seconds kRetryAfter[] = {std::chrono::seconds(5), std::chrono::minutes(1), std::chrono::minutes(10)};

void Reporter::run() {
    std::unique_lock lock(mutex_);
    while (true) {
        if (stopping_) return;
        sending_ = false;
        if (jobs_.empty()) {
            idle_.notify_all();
            wake_.wait(lock, [&] { return stopping_ || !jobs_.empty(); });
            if (stopping_) return;
        }
        const auto next = std::ranges::min_element(jobs_, {}, &Job::due);
        if (!closing_ && next->due > std::chrono::steady_clock::now()) {
            wake_.wait_until(lock, std::chrono::steady_clock::time_point(next->due));
            continue;
        }
        Job job = std::move(*next);
        jobs_.erase(next);
        if (!job.code.empty() && !codes_.contains(job.code)) continue;   // deleted in the meantime
        sending_ = true;
        lock.unlock();
        const int answer = postJson(url_ + (job.code.empty() ? "/v1/delete" : "/v1/report"), job.body);
        lock.lock();
        const bool done = answer >= 200 && answer < 300;
        if (!job.code.empty()) {
            std::fprintf(stderr, "Framaleon live: report %s\n", done ? "sent" : "not sent");
            // The same code again is safe: the server keeps one report for each.
            const bool busy = answer == 0 || answer == 429 || answer >= 500;
            if (busy && !closing_ && job.tries < int(std::size(kRetryAfter))) {
                job.due = std::chrono::steady_clock::now() + kRetryAfter[job.tries++];
                jobs_.push_back(std::move(job));
            }
            continue;
        }
        if (done) {
            for (const std::string& code : job.codes) codes_.erase(code);
            changed_ = true;
        }
        status_ = done ? "Deleted" : "The server did not answer. Try again later.";
    }
}

void Reporter::finish(double seconds) {
    std::unique_lock lock(mutex_);
    closing_ = true;
    wake_.notify_all();
    idle_.wait_for(lock, std::chrono::duration<double>(seconds), [&] { return jobs_.empty() && !sending_; });
}

Report RunMarker::start(const std::string& path, const std::vector<std::string>& secrets) {
    Report left;
    {
        std::ifstream in(path);
        long id = 0;
        if (in >> id) {
            if (processRuns(id)) return left;   // another window of the app, which keeps its marker
            in.ignore();
            std::string line;
            std::getline(in, line);
            left.problem = cleanMessage(line.empty() ? "The app did not close normally" : "The app stopped: " + line, secrets);
            while (std::getline(in, line)) {
                const size_t equals = line.find('=');
                if (equals == std::string::npos) continue;
                const std::string value = line.substr(equals + 1);
                char* end = nullptr;
                const double number = std::strtod(value.c_str(), &end);
                ReportValue given = value;
                if (value == "true" || value == "false") given = value == "true";
                else if (!value.empty() && !*end) given = number;
                left.state.emplace_back(line.substr(0, equals), given);
            }
        }
    }
    path_ = path;
    secrets_ = secrets;
    write();
    return left;
}

void RunMarker::write() const {
    if (!path_.empty()) std::ofstream(path_) << processId() << '\n' << message_ << '\n' << state_;
}

void RunMarker::doing(const ReportFields& state) {
    std::string lines;
    for (const auto& [key, value] : state) {
        const auto* const text = std::get_if<std::string>(&value);
        const auto* const flag = std::get_if<bool>(&value);
        lines += key + "=" + (text ? *text : flag ? (*flag ? "true" : "false") : number(std::get<double>(value))) + "\n";
    }
    if (lines == state_) return;
    state_ = lines;
    write();
}

void RunMarker::failed(const std::string& message) {
    message_ = cleanMessage(message, secrets_);
    std::replace(message_.begin(), message_.end(), '\n', ' ');
    write();
}

void RunMarker::closed() {
    std::error_code ignored;
    if (!path_.empty()) std::filesystem::remove(path_, ignored);
    path_.clear();
}

} // namespace framaleon::live
