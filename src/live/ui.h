// SPDX-License-Identifier: GPL-3.0-or-later
// The overlay (F1) and the settings (F2). Moving the mouse shows the controls; they and the cursor hide after a while.
#pragma once

#include "live/engine.h"
#include "live/pacing.h"
#include "live/presenter.h"
#include "live/report.h"
#include "live/run_stats.h"
#include "live/sound.h"
#include "live/update.h"
#include "vk/device_choice.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct SDL_Window;
union SDL_Event;
struct ImFont;

namespace framaleon::live {

// Overlay settings kept in the config file.
struct UiConfig {
    int level = 1;              // 0 off, 1 pill, 2 compact, 3 detailed
    bool bar = false;           // level 1 as a bar along the top edge
    int corner = 0;             // 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right
    float opacity = 0.72f;      // window background alpha
    float autoHideSec = 3;
    float scale = 0;            // 0: the display's DPI scale
    SyncMode sync = SyncMode::Auto;   // display.sync: auto, refresh (every vblank) or vrr (once per frame)
    std::string picture = "1080";     // a PictureChoice
    std::string gpuUuid, gpuName;     // the graphics card to start on; both empty: chosen automatically
};

// The Input tab's settings.
struct InputConfig {
    CaptureSettings capture;
    SoundSettings sound;
    bool operator==(const InputConfig&) const = default;
};
void readInputConfig(const std::map<std::string, std::string>& values, InputConfig& config);
void writeInputConfig(const InputConfig& config, std::map<std::string, std::string>& values);

// The pacing in use, shown in the settings.
struct PacingInfo {
    Sync sync = Sync::Refresh;
    VrrState vrr = VrrState::Unknown;
    double outputFps = 60;
    double latchMs = 5;
};

// Measured or estimated cost of an output rate, the time available, and whether the settings offer it.
struct OutputCost {
    bool known = false, measured = false;
    double p50 = 0, p99 = 0;
    IntervalBudget budget;
    double headroom99 = 0;   // 1 - p99 / budget.binding()
    bool fitsDisplay = true;
    enum class Verdict { Ok, Warn, Refuse } verdict = Verdict::Ok;
};
OutputCost estimateOutputCost(const EngineSnapshot& snap, int multiple, double lookaheadMs, double latchMs,
                              bool fitsDisplay);

// Reads key=value lines. A missing file gives an empty map.
std::map<std::string, std::string> loadConfig(const std::string& path);
bool saveConfig(const std::string& path, const std::map<std::string, std::string>& values);
void readUiConfig(const std::map<std::string, std::string>& values, UiConfig& config);
void writeUiConfig(const UiConfig& config, std::map<std::string, std::string>& values);
void readLiveSettings(const std::map<std::string, std::string>& values, LiveSettings& settings);
void writeLiveSettings(const LiveSettings& settings, std::map<std::string, std::string>& values);

// "Receiving 1920x1080@60 nv12", or what is wrong.
std::string captureText(const CaptureStatus& status);

// The keyboard shortcuts' actions.
void toggleRife(Engine& engine);
void toggleHud(Engine& engine);
void cycleMotionDetail(Engine& engine);
void cycleDelay(Engine& engine);

// What the overlay asks the app to do.
struct UiActions {
    bool quit = false;
    bool toggleFullscreen = false;
    bool configChanged = false;   // save the config
    bool inputChanged = false;    // Ui::input() changed
    bool installUpdate = false;   // and start the new version
};

// Test and demo controls (--layout-check, --demo-script).
struct UiTest {
    bool stress = false;     // the longest values the overlay may show (4-digit fps, a long GPU name, ...)
    bool openAll = false;    // every section of the detailed level open
    std::string tab;         // the settings tab to select
    bool scrollDown = false; // and scroll it to its end
    bool demo = false;       // the demo script: ImGui draws the cursor, which never hides
    std::string caption;     // shown at the bottom (demo)
    bool noPicture = false;  // the message for a missing card
    bool controls = false;   // the controls shown as if the mouse had moved
    bool askReports = false; // the question about reports
    bool askCrash = false;   // the question after a crash
    bool reportData = false; // with the data shown
    bool askUpdates = false; // the question about updates
    bool news = false;       // what is new in the next version
};

class Ui {
public:
    // dpiScale applies when the config's scale is 0.
    Ui(SDL_Window* window, const UiConfig& config, float dpiScale);
    // Call once after ImGui::CreateContext.
    void setUp();
    // Call before ImGui::NewFrame.
    void beforeFrame();
    // Returns true when the event was a shortcut.
    bool handleEvent(const SDL_Event& event, Engine* engine, UiActions& actions);
    // Call between ImGui::NewFrame and ImGui::Render.
    UiActions draw(const VkContext& context, const Presenter& presenter, Engine* engine, bool fullscreen);
    const UiConfig& config() const { return config_; }
    UiConfig& config() { return config_; }
    UiTest& test() { return test_; }
    void setOverlayLevel(int level) {
        UiActions ignored;
        setLevel(level, ignored);
    }
    void showToast() { toastAt_ = hostSeconds(); }
    void showMessage(const std::string& text) {
        toastText_ = text;
        toastAt_ = hostSeconds() + 4;
    }
    // The cards to choose from. `given`: the command line chose this run's.
    void setGpus(const GpuMenu& gpus, bool given, bool nativeHalf) {
        gpus_ = gpus;
        nativeHalf_ = nativeHalf;
        gpuGiven_ = given;
    }
    void hideToast() { toastAt_ = -1e9; }
    void closeSettings() { settingsOpen_ = false; }
    // Quitting asks first while `needed`, for example during a recording.
    void requireQuitConfirm(bool needed, const std::string& reason = {}) {
        quitNeedsConfirm_ = needed;
        if (!reason.empty()) quitReason_ = reason;
    }
    // Opens or closes the quit question.
    void showQuitConfirm(bool open) { confirmQuit_ = open; }
    // What "Reset all settings" goes back to.
    void setDefaults(const LiveSettings& settings) { defaults_ = settings; }
    void openSettings() { settingsOpen_ = true; }
    // Without a reporter that can send, there is no question and only "Copy report".
    void setReports(Reporter* reporter, std::function<Report()> make, bool ask) {
        reporter_ = reporter;
        askReports_ = ask;
        makeReport_ = std::move(make);
        // Asked again, the boxes are empty again: an old yes does not count for what is new.
        if (!reporter->choice().open()) reportEdit_ = reporter->choice();
    }
    // Without an updater that can check, there is no question and no switch.
    void setUpdater(Updater* updater, bool ask) {
        updater_ = updater;
        askUpdates_ = ask;
    }
    void setUpdate(const UpdateStatus& update) { update_ = update; }
    // Asks whether to send this report about the last run.
    void askAboutCrash(Report report) { crash_ = std::move(report); }
    void setPacing(const PacingInfo& pacing) { pacing_ = pacing; }
    // The screen's size in pixels, and whether the command line set the picture's.
    void setScreen(const PictureSize& screen) { screen_ = screen; }
    void setPictureGiven(bool given) { pictureGiven_ = given; }
    void setOfferedHz(const std::vector<double>& hz) { offeredHz_ = hz; }
    void setStats(RunStats* stats) { stats_ = stats; }
    void setSound(const SoundStatus& sound) { sound_ = sound; }
    const InputConfig& input() const { return input_; }
    void setInput(const InputConfig& input) { input_ = input; }
    // Off: keep 120 fps output even when it is over budget.
    void setOutputFallback(bool on) { outputFallback_ = on; }
    // The UI scale in use.
    float scale() const;

private:
    void applyStyle();
    void piece(ImFont* font, unsigned color, const char* text, bool last = false);
    void controls(Engine* engine, bool fullscreen, UiActions& actions);
    void frameTimeGraph(const std::vector<PresentSample>& samples, double seconds, float width, float height);
    struct PlotStyle {
        bool fps = false;   // bars per second, else the range of each half second
        double top = 1;     // the value at the plot's top
        double line = 0;    // a dashed line here; 0: none
        double bad = 0;     // red past this value: above it, or for fps below it
    };
    // A plot of the last minute, with its statistics below.
    void statsPlot(const char* title, const char* tooltip, const SeriesStats& stats, const PlotStyle& style);
    void headroomBar(float width);
    OutputCost currentCost(const EngineSnapshot& snap) const;   // at the output rate and delay in use
    void place(float width);
    void refresh(const Presenter& presenter, Engine* engine, double now);
    void drawPill(Engine* engine, bool asBar);
    void drawCompact(const Presenter& presenter);
    void applyStress();
    void drawCaption();
    void drawQuitConfirm(UiActions& actions);
    void requestQuit(UiActions& actions);
    void drawDetailed(const VkContext& context, const Presenter& presenter, Engine* engine);
    void drawNotice();
    bool noticeHasButton() const;
    // ui_settings.cpp
    UiActions drawSettings(Engine* engine, bool fullscreen);
    void drawPictureTab(Engine& engine, UiActions& actions);
    void drawMotionDetail(LiveSettings& settings, bool& changed);
    void drawGpuLoad(const LiveSettings& settings);
    void drawOutputRate(LiveSettings& settings, bool& changed);
    void drawPictureSize(UiActions& actions);
    void drawPrecision(LiveSettings& settings, bool& changed);
    void drawGpu(UiActions& actions);
    void drawDisplayTab(Engine* engine, bool fullscreen, UiActions& actions);
    void drawDelay(Engine& engine, UiActions& actions);
    void drawOverlayTab(UiActions& actions);
    void drawInputTab(Engine& engine, UiActions& actions);
    void drawReportsTab(UiActions& actions);
    bool drawReportChoice();
    void drawReportData(const ReportChoice& choice, float height);
    void drawReportText(const std::string& text, float height);
    void drawReportQuestion(UiActions& actions);
    void answerReports(const ReportChoice& choice, UiActions& actions);
    bool askingReports() const;
    void drawCrashQuestion(UiActions& actions);
    // ui_update.cpp
    void drawUpdate(UiActions& actions);
    void getUpdate();
    void drawUpdateSwitch(UiActions& actions);
    void drawUpdateBadge();
    void drawDownload();
    bool hasUpdateBadge() const { return update_.step != UpdateStatus::Step::None && !update_.skipped; }
    void drawNews();
    void drawUpdateQuestion(UiActions& actions);
    void answerUpdates(bool check, UiActions& actions);
    bool askingUpdates() const;
    void answerCrash(bool send, UiActions& actions);
    bool askingCrash() const { return test_.askCrash || crash_.has_value(); }
    bool beginQuestion(const char* title, int answerRows);   // then the text, endQuestionText() and the answers
    void endQuestionText();
    void refreshDevices();

    SDL_Window* window_;
    ImFont* sans_ = nullptr;
    ImFont* mono_ = nullptr;
    bool shadow_ = false;
    UiConfig config_;
    float dpiScale_ = 1, appliedScale_ = 0, appliedOpacity_ = -1;
    bool settingsOpen_ = false, confirmQuit_ = false, quitNeedsConfirm_ = false;
    std::string quitReason_ = "Quitting stops the capture and any recording or stream.";
    double lastMouse_ = -1e9;
    LiveSettings defaults_;
    GpuMenu gpus_;
    bool nativeHalf_ = false;   // what RIFE precision Auto means on this card
    bool gpuGiven_ = false;
    UiTest test_;
    RunStats* stats_ = nullptr;
    std::shared_ptr<const RunStats::View> statsView_ = std::make_shared<RunStats::View>();
    InputConfig input_;
    SoundStatus sound_;
    UpdateStatus update_;
    struct DownloadPoint {
        double time, megabytes;
    };
    std::deque<DownloadPoint> downloadPoints_;   // of the last 3 s, for the speed
    double downloadShown_ = 0;                   // megabytes, where the bar is
    Updater* updater_ = nullptr;
    bool askUpdates_ = false;          // ask on the first start
    bool newsOpen_ = false;
    bool compare_ = false;             // "Hold to compare" is held
    Reporter* reporter_ = nullptr;
    std::function<Report()> makeReport_;
    bool askReports_ = false;          // ask on the first start
    ReportChoice reportEdit_;          // the ticked boxes of the question
    std::optional<Report> crash_;      // ask about it
    bool crashNoMore_ = false;         // "Don't ask again" is ticked
    bool reportShown_ = false;         // the data is shown
    std::string reportText_;
    double reportMadeAt_ = -1e9, reportCopiedAt_ = -1e9, resetAskedAt_ = -1e9;
    // Sliders that apply when they are let go.
    float sharpenEdit_ = -1, scaleEdit_ = 0, delayEdit_ = 0;
    bool customDelay_ = false;   // Custom was chosen, also while its value is a preset's
    std::optional<float> offsetEdit_;
    // What the Input tab offers.
    struct Devices {
        std::vector<CaptureDevice> cards;
        std::vector<std::string> inputs, outputs;
    };
    Devices devices_;
    std::future<Devices> deviceScan_;
    double scannedAt_ = -1e9;
    bool pieceContinues_ = false;   // the last piece() left the line open
    // Numbers refresh at 4 Hz, frame rates at 1 Hz.
    double lastRefresh_ = 0, lastFpsRefresh_ = 0;
    PresentStats present_;
    EngineSnapshot engine_, live_;   // engine_: the 4 Hz numbers; live_: this frame's while the settings are open
    double latencyShown_ = 0, frameMsShown_ = 0;
    double fpsIn_ = 0, fpsOut_ = 0;
    int64_t skipped60_ = 0;
    double toastAt_ = -1e9;            // when the overlay level last changed (the toast fades after 1.5 s)
    std::string toastText_;            // a message instead of the level's name (the 120 fps fallback)
    PacingInfo pacing_;
    std::vector<double> offeredHz_;   // the rates that the screen has
    double overBudgetSince_ = -1;      // 120 fps output measured over its budget since (host seconds)
    bool outputFallback_ = true;
    PictureSize screen_;
    bool pictureGiven_ = false;
    void watchOutputBudget(Engine* engine, double now, UiActions& actions);
    void setLevel(int level, UiActions& actions);
};

} // namespace framaleon::live
