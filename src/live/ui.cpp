// SPDX-License-Identifier: GPL-3.0-or-later
#include "config.h"
#include "live/ui.h"
#include "live/ui_widgets.h"

#include "vk/context.h"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>

// Fonts compiled in by CMake.
#include "DejaVuSans.inc"
#include "DejaVuSansMono.inc"

namespace framaleon::live {

using namespace ui;
using rife::kFlowPresets;

namespace {

// Right-aligned. Text that does not fit is cut, with a tooltip showing all of it.
void rightText(ImFont* font, const ImVec4& color, const std::string& text) {
    ImGui::PushFont(font, 0.0f);
    const float avail = ImGui::GetContentRegionAvail().x;
    const std::string shown = elide(text, avail);
    const float width = ImGui::CalcTextSize(shown.c_str()).x;
    if (avail > width) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - width);
    ImGui::TextColored(color, "%s", shown.c_str());
    ImGui::PopFont();
    if (shown != text) ImGui::SetItemTooltip("%s", text.c_str());
}

// A table row with a label and a right-aligned value.
void metric(ImFont* mono, const char* label, const char* tooltip, const std::string& value,
            const ImVec4& color = kText) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::TextUnformatted(label);
    ImGui::SetItemTooltip("%s", tooltip);
    ImGui::TableSetColumnIndex(1);
    rightText(mono, color, value);
    ImGui::SetItemTooltip("%s", tooltip);
}

bool beginMetrics(const char* id) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) return false;
    ImGui::TableSetupColumn("metric", ImGuiTableColumnFlags_WidthStretch, 1.6f);
    ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    return true;
}

void dashedLine(ImDrawList* draw, float x0, float x1, float y, ImU32 color, float dash, float thickness) {
    for (float x = x0; x < x1; x += 2 * dash) draw->AddLine(ImVec2(x, y), ImVec2(std::min(x + dash, x1), y), color, thickness);
}

// Draws a graph's background and returns its top-left corner.
ImVec2 graphFrame(float width, float height) {
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, height));
    ImGui::GetWindowDrawList()->AddRectFilled(p0, ImVec2(p0.x + width, p0.y + height), IM_COL32(255, 255, 255, 12),
                                              ImGui::GetStyle().FrameRounding);
    return p0;
}

// The current value, at the graph's top right.
void graphLabel(ImFont* mono, ImVec2 p0, float width, const std::string& text, ImU32 color) {
    ImGui::PushFont(mono, kFontSize * 0.8f);
    const ImVec2 size = ImGui::CalcTextSize(text.c_str());
    const float pad = 4 * ImGui::GetStyle().FontScaleDpi;
    ImGui::GetWindowDrawList()->AddText(ImVec2(p0.x + width - size.x - pad, p0.y + pad * 0.5f), color, text.c_str());
    ImGui::PopFont();
}

} // namespace

void toggleRife(Engine& engine) {
    LiveSettings settings = engine.settings();
    settings.rife = !settings.rife;
    engine.setSettings(settings);
}

void toggleHud(Engine& engine) {
    LiveSettings settings = engine.settings();
    settings.hud = !settings.hud;
    engine.setSettings(settings);
}

void cycleMotionDetail(Engine& engine) {
    LiveSettings settings = engine.settings();
    size_t index = 0;
    for (size_t i = 0; i < kFlowPresets.size(); ++i) {
        if (settings.flow == kFlowPresets[i].name) index = i;
    }
    // Auto comes after the last.
    const bool toAuto = !settings.autoFlow && index + 1 == kFlowPresets.size();
    settings.flow = toAuto ? "high" : kFlowPresets[settings.autoFlow ? 0 : (index + 1) % kFlowPresets.size()].name;
    settings.autoFlow = toAuto;
    engine.setSettings(settings);
}

void cycleDelay(Engine& engine) {
    // Auto, then the presets. A custom delay goes to Low.
    LiveSettings settings = engine.settings();
    size_t next = 0;
    for (size_t i = 0; i < std::size(kDelays) && !settings.autoDelay; ++i) {
        if (std::abs(settings.lookaheadMs - kDelays[i].ms) < 0.5) next = i + 1;
    }
    settings.autoDelay = next == std::size(kDelays);
    if (!settings.autoDelay) settings.lookaheadMs = kDelays[next].ms;
    engine.setSettings(settings);
}

std::map<std::string, std::string> loadConfig(const std::string& path) {
    std::map<std::string, std::string> values;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto equals = line.find('=');
        if (equals != std::string::npos) values[line.substr(0, equals)] = line.substr(equals + 1);
    }
    return values;
}

bool saveConfig(const std::string& path, const std::map<std::string, std::string>& values) {
    const std::string temporary = path + ".tmp";
    {
        std::ofstream out(temporary);
        if (!out) return false;
        out << "# framaleon-live settings\n";
        for (const auto& [key, value] : values) out << key << '=' << value << '\n';
        if (!out) return false;
    }
    std::error_code error;
    std::filesystem::rename(temporary, path, error);   // also replaces a file on Windows
    return !error;
}

namespace {
template <typename T>
void readValue(const std::map<std::string, std::string>& values, const char* key, T& value) {
    const auto found = values.find(key);
    if (found == values.end()) return;
    if constexpr (std::is_same_v<T, bool>) value = found->second == "1" || found->second == "true";
    else if constexpr (std::is_same_v<T, int>) value = std::atoi(found->second.c_str());
    else if constexpr (std::is_same_v<T, std::string>) value = found->second;
    else value = T(std::atof(found->second.c_str()));
}
} // namespace

void readUiConfig(const std::map<std::string, std::string>& values, UiConfig& config) {
    readValue(values, "overlay.level", config.level);
    readValue(values, "overlay.bar", config.bar);
    readValue(values, "overlay.corner", config.corner);
    readValue(values, "overlay.opacity", config.opacity);
    readValue(values, "overlay.autohide", config.autoHideSec);
    readValue(values, "ui.scale", config.scale);
    readValue(values, "picture.size", config.picture);
    config.picture = pictureChoice(config.picture).value;
    readValue(values, "gpu.uuid", config.gpuUuid);
    readValue(values, "gpu.name", config.gpuName);
    std::string sync = syncModeName(config.sync);
    readValue(values, "display.sync", sync);
    if (!parseSyncMode(sync, config.sync)) config.sync = SyncMode::Auto;
    config.level = std::clamp(config.level, 0, 3);
    config.corner = std::clamp(config.corner, 0, 3);
    config.opacity = std::clamp(config.opacity, 0.2f, 1.0f);
    config.autoHideSec = std::clamp(config.autoHideSec, 1.0f, 30.0f);
    if (config.scale != 0) config.scale = std::clamp(config.scale, 0.75f, 3.0f);
}

void writeUiConfig(const UiConfig& config, std::map<std::string, std::string>& values) {
    values["overlay.level"] = std::to_string(config.level);
    values["overlay.bar"] = config.bar ? "1" : "0";
    values["overlay.corner"] = std::to_string(config.corner);
    values["overlay.opacity"] = format("%.2f", config.opacity);
    values["overlay.autohide"] = format("%.1f", config.autoHideSec);
    values["ui.scale"] = format("%.2f", config.scale);
    values["display.sync"] = syncModeName(config.sync);
    values["picture.size"] = config.picture;
    values["gpu.uuid"] = config.gpuUuid;
    values["gpu.name"] = config.gpuName;
}

void readLiveSettings(const std::map<std::string, std::string>& values, LiveSettings& settings) {
    readValue(values, "pipeline.rife", settings.rife);
    readValue(values, "pipeline.hud", settings.hud);
    readValue(values, "pipeline.hud_looseness", settings.hudLooseness);
    // The settings offer a few strengths. Files from before may hold one in between.
    settings.hudLooseness = nearestStrength(settings.hudLooseness);
    readValue(values, "input.repeats", settings.repeats);
    if (settings.repeats != "exact" && settings.repeats != "compressed") settings.repeats = "auto";
    readValue(values, "pipeline.flow", settings.flow);
    readValue(values, "pipeline.rife_bits", settings.rifeBits);
    if (settings.rifeBits != "16" && settings.rifeBits != "32") settings.rifeBits = "auto";
    readValue(values, "pipeline.upscale", settings.upscale);
    readValue(values, "pipeline.sharpen", settings.sharpen);
    readValue(values, "latency.lookahead_ms", settings.lookaheadMs);
    int outputFps = 60 * settings.outputMultiple;
    readValue(values, "output.fps", outputFps);
    settings.outputMultiple = outputFps >= 90 ? 2 : 1;
    // Files from before the settings were renamed: other names for the motion detail, and 45 ms as the usual delay.
    for (const auto& preset : kFlowPresets) {
        if (settings.flow == preset.oldName) settings.flow = preset.name;
    }
    // They have no word on the automatic delay either. The usual delay was not a choice then.
    if (values.count("latency.lookahead_ms") && !values.count("latency.auto")) {
        if (settings.lookaheadMs == 45) settings.lookaheadMs = kUsualDelayMs;
        settings.autoDelay = settings.lookaheadMs == kUsualDelayMs;
    }
    readValue(values, "latency.auto", settings.autoDelay);
    readValue(values, "latency.soft_landing", settings.softLanding);
    if (values.count("pipeline.flow")) settings.autoFlow = settings.flow == "auto";
    if (flowRows(settings.flow) <= 0) settings.flow = "high";   // Auto begins there too
    if (std::none_of(std::begin(kUpscales), std::end(kUpscales),
                     [&](const Choice& choice) { return settings.upscale == choice.value; })) {
        settings.upscale = "lanczos";
    }
    settings.sharpen = std::clamp(settings.sharpen, 0.0f, 1.0f);
    settings.lookaheadMs = std::clamp(settings.lookaheadMs, 10.0, 500.0);
}

void writeLiveSettings(const LiveSettings& settings, std::map<std::string, std::string>& values) {
    values["pipeline.rife"] = settings.rife ? "1" : "0";
    values["pipeline.hud"] = settings.hud ? "1" : "0";
    values["pipeline.hud_looseness"] = format("%.2f", settings.hudLooseness);
    values["pipeline.flow"] = settings.autoFlow ? "auto" : settings.flow;
    values["pipeline.rife_bits"] = settings.rifeBits;
    values["input.repeats"] = settings.repeats;
    values["latency.soft_landing"] = settings.softLanding ? "1" : "0";
    values["pipeline.upscale"] = settings.upscale;
    values["pipeline.sharpen"] = format("%.2f", settings.sharpen);
    values["latency.auto"] = settings.autoDelay ? "1" : "0";
    values["latency.lookahead_ms"] = format("%.0f", settings.lookaheadMs);
    values["output.fps"] = settings.outputMultiple > 1 ? "120" : "60";
}

void readInputConfig(const std::map<std::string, std::string>& values, InputConfig& config) {
    CaptureSettings& capture = config.capture;
    readValue(values, "capture.device", capture.device);
    readValue(values, "capture.mode", capture.mode);
    readValue(values, "capture.matrix", capture.matrix);
    readValue(values, "capture.range", capture.range);
    ModeWish wish;
    if (!parseModeWish(capture.mode, wish)) capture.mode.clear();
    if (capture.matrix != "709" && capture.matrix != "601") capture.matrix = "auto";
    if (capture.range != "limited" && capture.range != "full") capture.range = "auto";
    SoundSettings& sound = config.sound;
    readValue(values, "sound.input", sound.input);
    readValue(values, "sound.output", sound.output);
    readValue(values, "sound.volume", sound.volume);
    readValue(values, "sound.mute", sound.mute);
    readValue(values, "sound.offset_ms", sound.offsetMs);
    sound.volume = std::clamp(sound.volume, 0.0f, 1.0f);
    sound.offsetMs = std::clamp(sound.offsetMs, -200.0, 200.0);
}

void writeInputConfig(const InputConfig& config, std::map<std::string, std::string>& values) {
    values["capture.device"] = config.capture.device;
    values["capture.mode"] = config.capture.mode;
    values["capture.matrix"] = config.capture.matrix;
    values["capture.range"] = config.capture.range;
    values["sound.input"] = config.sound.input;
    values["sound.output"] = config.sound.output;
    values["sound.volume"] = format("%.2f", config.sound.volume);
    values["sound.mute"] = config.sound.mute ? "1" : "0";
    values["sound.offset_ms"] = format("%.0f", config.sound.offsetMs);
}

OutputCost estimateOutputCost(const EngineSnapshot& snap, int multiple, double lookaheadMs, double latchMs,
                              bool fitsDisplay) {
    OutputCost cost;
    cost.fitsDisplay = fitsDisplay;
    multiple = std::clamp(multiple, 1, 2);
    const RateOption& rate = snap.rateAt[size_t(multiple)];
    const OutputPlan& plan = rate.plan;
    const double first = plan.generated ? double(plan.step) / rate.multiple : double(rate.gap);
    cost.budget = intervalBudget(rate.gridFps, rate.gap, first, lookaheadMs, latchMs,
                                 plan.generated ? snap.outputMs : 0);
    const int current = std::clamp(snap.outputMultiple, 1, 2);
    // Use measured values for the rate that is running.
    if (multiple == current && snap.usualGpuP50 > 0 && snap.intervalsAtRate >= 30) {
        cost.known = cost.measured = true;
        cost.p50 = snap.usualGpuP50;
        cost.p99 = snap.usualGpuP99;
    } else if (snap.frameMs > 0 && snap.applied.rife) {
        const int now = snap.rateAt[size_t(current)].plan.generated;
        cost.known = true;
        if (now > 0 && snap.usualGpuP50 > 0) {
            // Estimate the other rate from the cost of one generated frame, with p99 a tenth above the median.
            cost.p50 = intervalCost(snap.usualGpuP50, now, plan.generated, snap.frameMs);
            cost.p99 = intervalCost(snap.usualGpuP99, now, plan.generated, snap.frameMs * 1.1);
        } else {
            // Nothing is generated now, so use the warm-up's measurement.
            cost.p50 = plan.generated ? snap.fixedMs + plan.generated * snap.frameMs : snap.usualGpuP50;
            cost.p99 = cost.p50 * 1.15;
        }
    }
    if (cost.known) {
        const double budget = cost.budget.binding();
        cost.headroom99 = budget > 0 ? 1 - cost.p99 / budget : -1;
    }
    using Verdict = OutputCost::Verdict;
    if (multiple == 1) cost.verdict = Verdict::Ok;   // the default is always offered
    else if (!fitsDisplay || !cost.known || cost.headroom99 < kRefuseHeadroom) cost.verdict = Verdict::Refuse;
    else if (cost.headroom99 < kWarnHeadroom) cost.verdict = Verdict::Warn;
    return cost;
}

Ui::Ui(SDL_Window* window, const UiConfig& config, float dpiScale)
    : window_(window), config_(config), dpiScale_(dpiScale > 0 ? dpiScale : 1.0f) {
    // Show the controls for a moment at the start.
    lastMouse_ = window ? hostSeconds() : -1e9;
}

// Auto: the display's DPI scale, but at least in proportion to the screen height. A small window limits it.
float Ui::scale() const {
    const ImVec2 size = ImGui::GetCurrentContext() ? ImGui::GetMainViewport()->Size : ImVec2(0, 0);
    const float wanted = config_.scale > 0 ? config_.scale : std::max(dpiScale_, size.y / 1080.0f);
    if (size.x <= 0 || size.y <= 0) return wanted;
    return std::min(wanted, std::max(0.75f, std::min(size.x / 380, size.y / 220)));
}

void Ui::setUp() {
    ImGuiIO& io = ImGui::GetIO();
    sans_ = io.Fonts->AddFontFromMemoryCompressedTTF(DejaVuSans_compressed_data, int(DejaVuSans_compressed_size),
                                                     kFontSize);
    mono_ = io.Fonts->AddFontFromMemoryCompressedTTF(DejaVuSansMono_compressed_data,
                                                     int(DejaVuSansMono_compressed_size), kFontSize);
    if (!sans_ || !mono_) throw std::runtime_error("overlay fonts failed to load");
    io.FontDefault = sans_;
    applyStyle();
}

void Ui::applyStyle() {
    ImGuiStyle style;
    ImGui::StyleColorsDark(&style);
    const float rounding = 1.0f;
    style.WindowRounding = 8 * rounding;
    style.ChildRounding = 6 * rounding;
    style.PopupRounding = 6 * rounding;
    style.FrameRounding = 5 * rounding;
    style.GrabRounding = 5 * rounding;
    style.TabRounding = 5 * rounding;
    style.ScrollbarRounding = 5 * rounding;
    style.WindowPadding = ImVec2(12, 12);
    style.FramePadding = ImVec2(8, 4);
    style.ItemSpacing = ImVec2(8, 6);
    style.ItemInnerSpacing = ImVec2(6, 4);
    style.CellPadding = ImVec2(6, 3);
    style.WindowBorderSize = 0;
    style.ChildBorderSize = 0;
    style.PopupBorderSize = 0;
    style.FrameBorderSize = 0;
    style.TabBorderSize = 0;
    style.SeparatorTextBorderSize = 1;
    // For measuring what anti-aliasing costs.
    const char* noAa = std::getenv("FRAMALEON_LIVE_NO_AA");
    style.AntiAliasedLines = style.AntiAliasedFill = style.AntiAliasedLinesUseTex = !(noAa && *noAa == '1');

    ImVec4* colors = style.Colors;
    colors[ImGuiCol_Text] = kText;
    colors[ImGuiCol_TextDisabled] = kGrey;
    colors[ImGuiCol_WindowBg] = ImVec4(0.06f, 0.07f, 0.09f, 1.0f);   // alpha per window (overlay opacity)
    colors[ImGuiCol_PopupBg] = ImVec4(0.09f, 0.10f, 0.12f, 0.97f);
    colors[ImGuiCol_TitleBg] = colors[ImGuiCol_TitleBgActive] = colors[ImGuiCol_TitleBgCollapsed] =
        ImVec4(0.09f, 0.10f, 0.12f, 1.0f);
    colors[ImGuiCol_FrameBg] = ImVec4(1, 1, 1, 0.07f);
    colors[ImGuiCol_FrameBgHovered] = ImVec4(1, 1, 1, 0.12f);
    colors[ImGuiCol_FrameBgActive] = rgb(0x4C8DF6, 0.35f);
    colors[ImGuiCol_Button] = ImVec4(1, 1, 1, 0.08f);
    colors[ImGuiCol_ButtonHovered] = rgb(0x4C8DF6, 0.45f);
    colors[ImGuiCol_ButtonActive] = rgb(0x4C8DF6, 0.70f);
    colors[ImGuiCol_Header] = rgb(0x4C8DF6, 0.22f);
    colors[ImGuiCol_HeaderHovered] = rgb(0x4C8DF6, 0.38f);
    colors[ImGuiCol_HeaderActive] = rgb(0x4C8DF6, 0.55f);
    colors[ImGuiCol_CheckMark] = kAccent;
    colors[ImGuiCol_SliderGrab] = kAccent;
    colors[ImGuiCol_SliderGrabActive] = rgb(0x79AEFF);
    colors[ImGuiCol_Tab] = ImVec4(1, 1, 1, 0.06f);
    colors[ImGuiCol_TabHovered] = rgb(0x4C8DF6, 0.45f);
    colors[ImGuiCol_TabSelected] = rgb(0x4C8DF6, 0.32f);
    colors[ImGuiCol_TabSelectedOverline] = kAccent;
    colors[ImGuiCol_TableHeaderBg] = ImVec4(1, 1, 1, 0.05f);
    colors[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    colors[ImGuiCol_TableBorderLight] = colors[ImGuiCol_TableBorderStrong] = ImVec4(1, 1, 1, 0.06f);
    colors[ImGuiCol_Separator] = ImVec4(1, 1, 1, 0.10f);
    colors[ImGuiCol_PlotLines] = colors[ImGuiCol_PlotHistogram] = kAccent;
    colors[ImGuiCol_ResizeGrip] = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_NavCursor] = kAccent;

    const float s = scale();
    style.ScaleAllSizes(s);
    style.FontSizeBase = kFontSize;
    style.FontScaleDpi = s;
    ImGui::GetStyle() = style;
    appliedScale_ = s;
}

void Ui::beforeFrame() {
    if (std::abs(scale() - appliedScale_) > 1e-3) applyStyle();
}

bool Ui::handleEvent(const SDL_Event& event, Engine* engine, UiActions& actions) {
    switch (event.type) {
    case SDL_EVENT_MOUSE_MOTION:
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_WHEEL:
        lastMouse_ = hostSeconds();
        return false;
    case SDL_EVENT_KEY_DOWN: break;
    default: return false;
    }
    const SDL_Keycode key = event.key.key;
    const bool ctrl = (event.key.mod & SDL_KMOD_CTRL) != 0;
    if (ctrl && key == SDLK_Q) {
        requestQuit(actions);
        return true;
    }
    if (confirmQuit_ && (key == SDLK_RETURN || key == SDLK_KP_ENTER)) {
        actions.quit = true;
        return true;
    }
    if (key == SDLK_ESCAPE) {
        // Esc never quits: it is too easy to hit during a game.
        if (confirmQuit_) confirmQuit_ = false;
        else if (askingReports()) answerReports(ReportChoice{}, actions);
        else if (askingCrash()) answerCrash(false, actions);
        else if (askingUpdates()) answerUpdates(false, actions);
        else if (newsOpen_) newsOpen_ = false;
        else settingsOpen_ = false;
        return true;
    }
    if (key == SDLK_F1) {
        setLevel((config_.level + 1) % 4, actions);
        return true;
    }
    if (key == SDLK_F2) {
        settingsOpen_ = !settingsOpen_;
        if (settingsOpen_) lastMouse_ = hostSeconds();
        return true;
    }
    if (key == SDLK_F11) {
        actions.toggleFullscreen = true;
        return true;
    }
    if (!engine || ctrl || ImGui::GetIO().WantTextInput) return false;
    switch (key) {
    case SDLK_SPACE: engine->togglePause(); break;
    case SDLK_R: toggleRife(*engine); break;
    case SDLK_H: toggleHud(*engine); break;
    case SDLK_F: cycleMotionDetail(*engine); break;
    case SDLK_L: cycleDelay(*engine); break;
    case SDLK_M:
        input_.sound.mute = !input_.sound.mute;
        actions.inputChanged = true;
        break;
    default: return false;
    }
    actions.configChanged = true;
    return true;
}

void Ui::requestQuit(UiActions& actions) {
    if (quitNeedsConfirm_) {
        confirmQuit_ = true;
        lastMouse_ = hostSeconds();
    } else {
        actions.quit = true;
    }
}

void Ui::setLevel(int level, UiActions& actions) {
    config_.level = level;
    toastText_.clear();
    toastAt_ = hostSeconds();
    actions.configChanged = true;
}

void Ui::refresh(const Presenter& presenter, Engine* engine, double now) {
    if (engine && (settingsOpen_ || now - lastRefresh_ >= 0.25)) live_ = engine->snapshot();
    if (stats_) {
        stats_->setActive(config_.level >= 3);
        if (config_.level >= 3) statsView_ = stats_->view();
    }
    if (now - lastRefresh_ < 0.25) return;
    lastRefresh_ = now;
    present_ = presenter.stats();
    engine_ = live_;
    if (now - lastFpsRefresh_ >= 1.0) {
        lastFpsRefresh_ = now;
        fpsIn_ = engine_.fpsIn;
        // The pattern has a new frame for every output frame.
        const double patternFps = present_.refreshHz > 0 && pacing_.outputFps > 0
                                      ? std::min(present_.refreshHz, pacing_.outputFps)
                                      : present_.refreshHz;
        fpsOut_ = engine ? engine_.fpsOut
                         : present_.measuredHz * (present_.refreshHz > 0 ? patternFps / present_.refreshHz : 1.0);
        // A one-second count is off by one now and then. Show the steady rate instead.
        const double steady = engine ? engine_.outputFps : patternFps;
        if (steady > 0 && std::abs(fpsOut_ - steady) <= 1.5) fpsOut_ = steady;
    }
    const auto recent = presenter.history(60);
    skipped60_ = 0;
    for (const auto& sample : recent) skipped60_ += sample.skipped;
    // Average the values that change every frame.
    double sum = 0;
    int n = 0;
    for (auto it = recent.rbegin(); it != recent.rend() && n < 15; ++it, ++n) sum += it->intervalMs;
    frameMsShown_ = n ? sum / n : 0;
    if (engine_.latencyMs > 0) latencyShown_ = engine_.latencyMs;
}

// Falls back to 60 fps output when 120 fps does not suit the display or stays over budget.
void Ui::watchOutputBudget(Engine* engine, double now, UiActions& actions) {
    if (!engine || !outputFallback_ || test_.stress || engine_.outputMultiple < 2 ||
        engine->settings().outputMultiple < 2) {
        overBudgetSince_ = -1;
        return;
    }
    const bool fits = outputFitsDisplay(present_.refreshHz, engine_.outputFps, pacing_.vrr);
    const OutputCost cost = estimateOutputCost(engine_, 2, engine_.longestDelayMs, pacing_.latchMs, fits);
    std::string why;
    if (!fits && present_.refreshHz > 0) {
        // On a faster screen, first see whether it has VRR.
        const bool looking = pacing_.vrr == VrrState::Unknown && present_.refreshHz > engine_.outputFps;
        if (overBudgetSince_ < 0) overBudgetSince_ = now;
        if (!looking || now - overBudgetSince_ >= 5.0) {
            why = "Output back to 60 fps: 120 fps " + screenNeeded(present_.refreshHz, engine_.outputFps);
        }
    } else if (cost.measured && (cost.headroom99 < kRefuseHeadroom || (engine_.delaySettled && engine_.lateRecent >= 2))) {
        // Late frames count too: the GPU time alone can fit while frames still miss their vblanks.
        if (overBudgetSince_ < 0) overBudgetSince_ = now;
        if (now - overBudgetSince_ >= 3.0) {
            why = cost.headroom99 < kRefuseHeadroom
                      ? std::string("Output back to 60 fps: 120 fps is too slow for this GPU")
                      : std::string("Output back to 60 fps: frames came late at 120 fps");
        }
    } else {
        overBudgetSince_ = -1;
    }
    if (why.empty()) return;
    LiveSettings settings = engine->settings();
    settings.outputMultiple = 1;
    engine->setSettings(settings);
    std::fprintf(stderr, "Framaleon live: %s\n", why.c_str());
    toastText_ = why;
    toastAt_ = now + 2.0;   // shown a little longer than a level change
    overBudgetSince_ = -1;
    actions.configChanged = true;
}

void Ui::applyStress() {
    fpsIn_ = fpsOut_ = 9999;
    latencyShown_ = 999;
    frameMsShown_ = 999.9;
    for (EngineSnapshot* snap : {&engine_, &live_}) {
        snap->gpuP50 = 2700;
        snap->gpuP99 = 2750.5;
        snap->usualGpuP50 = 2700;
        snap->usualGpuP99 = 2750.5;
        snap->intervalsAtRate = 99999;
        snap->outputMs = 99.9;
        snap->latencyMs = 999.9;
        snap->late = snap->held = snap->stalls = 99999;
        snap->real = 999999;
        snap->generated = 999999;
        snap->decodeMs = snap->detectorMs = 99.99;
        snap->vramBytes = uint64_t(16383) << 20;
        snap->source = "Racing game - 2026-12-18 recording, very long file name (final, edited).mp4 "
                       "(h264, 1920x1080)";
        snap->gridFps = 59.940;
        for (double& stage : snap->stageMs) stage = 999.99;
        snap->capturing = true;
        snap->deliveryMs = 99.9;
        CaptureStatus& card = snap->capture;
        card.state = test_.noPicture ? CaptureState::Denied : CaptureState::Running;
        card.device = "USB3. 0 capture card with a rather long name: USB3. 0 captur";
        card.mode = "3840x2160@119.88 yuv420";
        card.skipped = card.missing = 99999;
        card.problem = "Windows does not let this app use the camera, and a capture card counts as one. Turn on camera "
                       "access for desktop apps; the picture then starts by itself";
        card.page = kCameraPage;
    }
    present_.skipped = 99999;
    present_.missed = 99999;
    present_.intervalP50 = 999.99;
    present_.intervalP99 = 999.99;
    present_.measuredHz = 239.999;
    present_.refreshHz = 239.999;
    present_.gpuMs = 99.99;
    skipped60_ = 9999;
    auto view = std::make_shared<RunStats::View>();
    for (SeriesStats& series : *view) {
        series.min = series.avg = series.max = series.slowest = 499.9;
        series.fpsMin = series.fpsAvg = series.fpsMax = series.fpsLow = 119.9;
        series.columns.fill({100, 499.9f});
        series.fps.fill(119.9f);
    }
    statsView_ = view;
    const std::string gpu = "NVIDIA GeForce RTX 5090 Laptop GPU with Max-Q Design (TU117)";
    gpus_.entries = {{gpu + " (1)", "1", gpu, 0}, {gpu + " (2)", "2", gpu, 1}};
    gpus_.running = gpus_.automatic = 0;
    config_.gpuUuid = "2";
    sound_ = SoundStatus{"", "", "the system does not let this app use the microphone, and a card's sound counts as one",
                         "", kMicrophonePage, true, -99.9};
    const std::string card = live_.capture.device, speakers = "Navi 31 HDMI/DP Audio Digital Stereo (HDMI 2), monitor";
    input_ = InputConfig{{card, live_.capture.mode, "709", "limited"}, {card, speakers, 1, true, -200}};
}

void Ui::drawCaption() {
    if (test_.caption.empty()) return;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y - 32 * scale()),
                            ImGuiCond_Always, ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowBgAlpha(0.85f);
    ImGui::Begin("##caption", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::PushFont(sans_, kFontSize * 1.25f);
    ImGui::TextUnformatted(test_.caption.c_str());
    ImGui::PopFont();
    ImGui::End();
}

void Ui::piece(ImFont* font, unsigned color, const char* text, bool last) {
    ImGui::PushFont(font, 0.0f);
    // Wrap in fixed-width panels; auto-sized windows grow instead.
    if (pieceContinues_ && !(ImGui::GetCurrentWindow()->Flags & ImGuiWindowFlags_AlwaysAutoResize) &&
        ImGui::GetCursorScreenPos().x + ImGui::CalcTextSize(text).x > contentRight() + 0.5f) {
        ImGui::NewLine();
    }
    pieceContinues_ = !last;
    if (shadow_) {
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const float offset = std::max(1.0f, scale());
        ImGui::GetWindowDrawList()->AddText(ImVec2(pos.x + offset, pos.y + offset), IM_COL32(0, 0, 0, 220), text);
    }
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    if (!last) ImGui::SameLine(0, ImGui::GetStyle().ItemInnerSpacing.x);
}

void Ui::drawPill(Engine* engine, bool asBar) {
    (void)asBar;
    const ImU32 text = u32(kText), dim = u32(kGrey);
    const char* const separator = "\xC2\xB7";   // a middle dot
    if (!engine) {
        piece(mono_, text, format("%.2f Hz", present_.measuredHz).c_str());
        piece(sans_, dim, separator);
        piece(sans_, text, "test pattern");
        piece(sans_, dim, separator);
        piece(sans_, present_.skipped ? u32(kAmber) : u32(kGreen), "\xE2\x97\x8F", true);   // a dot
        ImGui::SetItemTooltip("Screen refreshes without a new frame: %lld", (long long)present_.skipped);
        return;
    }
    piece(mono_, text, format("%.0f", fpsIn_).c_str());
    ImGui::SetItemTooltip("Source fps: real frames the detector found in the last second.");
    piece(sans_, dim, "\xE2\x86\x92");   // an arrow
    piece(mono_, text, format("%.0f", fpsOut_).c_str());
    ImGui::SetItemTooltip("Output fps: new frames (real and generated) shown in the last second.");
    piece(sans_, dim, "fps");
    piece(sans_, dim, separator);
    piece(mono_, text, format("%.0f ms", latencyShown_).c_str());
    ImGui::SetItemTooltip("Delay: from a frame's arrival until the screen shows it.");
    piece(sans_, dim, separator);
    const LiveSettings& on = engine_.applied;
    const bool degraded = engine_.lateRecent > 0 || engine_.rebuilding;
    const ImVec4 rife = !on.rife ? kGrey : degraded ? kAmber : kGreen;
    const ImVec4 hud = !(on.hud && on.rife) ? kGrey : engine_.rebuilding ? kAmber : kGreen;
    piece(sans_, text, "RIFE");
    piece(sans_, u32(rife), "\xE2\x97\x8F");
    ImGui::SetItemTooltip("Frame generation: green on, grey off, amber when frames came late or it is rebuilding.");
    piece(sans_, text, "HUD");
    piece(sans_, u32(hud), "\xE2\x97\x8F", !engine_.paused && !hasUpdateBadge());
    ImGui::SetItemTooltip("HUD protection: green on, grey off (it needs RIFE), amber while rebuilding.");
    if (engine_.paused) {
        piece(sans_, dim, separator);
        piece(sans_, u32(kAmber), "paused", !hasUpdateBadge());
    }
    if (hasUpdateBadge()) drawUpdateBadge();
}

void Ui::frameTimeGraph(const std::vector<PresentSample>& samples, double seconds, float width, float height) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 p0 = graphFrame(width, height);
    const float bottom = p0.y + height, right = p0.x + width;
    const double budget = present_.refreshHz > 0 ? 1000.0 / present_.refreshHz : 16.7;
    const double top = budget * 2.5;
    const auto yOf = [&](double ms) { return bottom - float(std::min(ms, top) / top) * height; };
    const float s = scale();
    draw->AddLine(ImVec2(p0.x, yOf(budget * 2)), ImVec2(right, yOf(budget * 2)), IM_COL32(255, 255, 255, 14));
    if (samples.empty()) return;
    // Each present is as wide as its interval, so time scrolls at a constant speed.
    const double now = samples.back().time;
    const auto xOf = [&](double time) { return right - float((now - time) / seconds) * width; };
    // Mark seconds whose slowest frame is under half of the average frame rate.
    for (double second = std::floor(now - seconds); second <= now; second += 1) {
        double sum = 0, worst = 0;
        int n = 0;
        for (const auto& sample : samples) {
            if (sample.time >= second && sample.time < second + 1) {
                sum += sample.intervalMs;
                worst = std::max(worst, double(sample.intervalMs));
                ++n;
            }
        }
        if (n > 1 && worst > 2 * sum / n) {
            draw->AddRectFilled(ImVec2(std::max(p0.x, xOf(second)), p0.y), ImVec2(std::min(right, xOf(second + 1)), bottom),
                                u32(kRed, 0.16f));
        }
    }
    std::vector<ImVec2> line;
    line.reserve(samples.size() * 2);
    for (const auto& sample : samples) {
        const float x1 = xOf(sample.time), x0 = std::max(p0.x, xOf(sample.time - sample.intervalMs / 1e3));
        if (x1 < p0.x) continue;
        const float y = yOf(sample.intervalMs);
        draw->AddRectFilled(ImVec2(x0, y), ImVec2(x1, bottom), sample.skipped ? u32(kRed, 0.35f) : u32(kAccent, 0.16f));
        line.emplace_back(x0, y);
        line.emplace_back(x1, y);
        if (sample.skipped) {
            draw->AddLine(ImVec2(x0, y), ImVec2(x1, y), u32(kRed), 1.5f * s);
            draw->AddLine(ImVec2(x1, bottom), ImVec2(x1, bottom - 5 * s), u32(kRed), 1.5f * s);
        }
    }
    if (line.size() >= 2) draw->AddPolyline(line.data(), int(line.size()), u32(kAccent), ImDrawFlags_None, 1.5f * s);
    dashedLine(draw, p0.x, right, yOf(budget), IM_COL32(255, 255, 255, 90), 4 * s, 1.0f * s);
    graphLabel(mono_, p0, width, format("%.1f ms", frameMsShown_), u32(kText, 0.85f));
}

void Ui::statsPlot(const char* title, const char* tooltip, const SeriesStats& stats, const PlotStyle& style) {
    ImGui::TextUnformatted(title);
    ImGui::SetItemTooltip("%s", tooltip);
    const float width = ImGui::GetContentRegionAvail().x, height = ImGui::GetFontSize() * 2.4f;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 p0 = graphFrame(width, height);
    ImGui::SetItemTooltip("%s", tooltip);
    const float bottom = p0.y + height, s = scale();
    const auto yOf = [&](double value) { return bottom - float(std::clamp(value / style.top, 0.0, 1.0)) * height; };
    const auto bars = [&](size_t count, auto&& column) {
        const float bar = width / float(count), gap = bar > 4 * s ? 0.5f : 0.0f;
        for (size_t i = 0; i < count; ++i) {
            const SeriesStats::Column c = column(i);
            if (c.high < 0) continue;
            const bool bad = style.fps ? c.high < style.bad : style.bad > 0 && c.high > style.bad;
            const float x0 = p0.x + float(i) * bar + gap, x1 = p0.x + float(i + 1) * bar - gap;
            const float y0 = yOf(c.high), y1 = std::max(yOf(c.low), y0 + 1.5f * s);
            draw->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, bottom), u32(bad ? kRed : kAccent, 0.22f));
            draw->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, std::min(y1, bottom)), u32(bad ? kRed : kAccent, 0.85f));
        }
    };
    if (style.fps) {
        bars(stats.fps.size(), [&](size_t i) { return SeriesStats::Column{stats.fps[i], stats.fps[i]}; });
    } else {
        bars(stats.columns.size(), [&](size_t i) { return stats.columns[i]; });
    }
    if (style.line > 0) dashedLine(draw, p0.x, p0.x + width, yOf(style.line), IM_COL32(255, 255, 255, 110), 4 * s, s);

    // The statistics, wrapped where the overlay is narrow.
    const auto text = [&](double value) { return value < 0 ? std::string("-") : format("%.1f", value); };
    const bool fps = style.fps;
    const std::pair<const char*, std::string> parts[] = {
        {"min", text(fps ? stats.fpsMin : stats.min)},
        {"avg", text(fps ? stats.fpsAvg : stats.avg)},
        {"max", text(fps ? stats.fpsMax : stats.max)},
        {fps ? "1% low" : "slowest 1%", text(fps ? stats.fpsLow : stats.slowest)},
    };
    const float inner = ImGui::GetStyle().ItemInnerSpacing.x * 0.7f, small = kFontSize * 0.72f;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6 * s, 2 * s));
    bool first = true;
    for (const auto& [label, value] : parts) {
        ImGui::PushFont(mono_, small);
        // Room for the usual widest number, so that the line does not jump.
        const float number = std::max(ImGui::CalcTextSize(value.c_str()).x, ImGui::CalcTextSize("99.9").x);
        ImGui::PopFont();
        ImGui::PushFont(sans_, small);
        if (!first) sameLineIfFits(ImGui::CalcTextSize(label).x + inner + number);
        first = false;
        ImGui::BeginGroup();
        ImGui::TextDisabled("%s", label);
        ImGui::PopFont();
        ImGui::PushFont(mono_, small);
        ImGui::SameLine(0, inner);
        const float x = ImGui::GetCursorPosX();
        ImGui::TextUnformatted(value.c_str());
        ImGui::SameLine(0, 0);
        ImGui::Dummy(ImVec2(std::max(0.0f, x + number - ImGui::GetCursorPosX()), 0));
        ImGui::EndGroup();
        ImGui::PopFont();
    }
    ImGui::PopStyleVar();
    ImGui::Dummy(ImVec2(0, 2 * s));
}

OutputCost Ui::currentCost(const EngineSnapshot& snap) const {
    return estimateOutputCost(snap, snap.outputMultiple, snap.longestDelayMs, pacing_.latchMs, true);
}

void Ui::headroomBar(float width) {
    const OutputCost cost = currentCost(engine_);
    const double budget = std::max(0.0, cost.budget.binding()), used = cost.p99;
    const double fraction = budget > 0 ? used / budget : 1;
    const ImVec4 color = headroomColor(1 - fraction);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float height = ImGui::GetFontSize() * 0.9f;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, height));
    ImGui::SetItemTooltip("GPU time per game frame (slowest 1 %%) against the time it has. Red: frames start to come "
                          "late.");
    const float rounding = ImGui::GetStyle().FrameRounding;
    draw->AddRectFilled(p0, ImVec2(p0.x + width, p0.y + height), IM_COL32(255, 255, 255, 18), rounding);
    draw->AddRectFilled(p0, ImVec2(p0.x + width * float(std::clamp(fraction, 0.0, 1.0)), p0.y + height),
                        u32(color, 0.75f), rounding);
    const std::string label = format("GPU %.1f of %.1f ms, %.0f %% to spare", used, budget,
                                     std::max(0.0, 100.0 * (1 - fraction)));
    ImGui::PushFont(mono_, kFontSize * 0.8f);
    const ImVec2 size = ImGui::CalcTextSize(label.c_str());
    draw->AddText(ImVec2(p0.x + (width - size.x) * 0.5f, p0.y + (height - size.y) * 0.5f), u32(kText), label.c_str());
    ImGui::PopFont();
}

void Ui::drawCompact(const Presenter& presenter) {
    const float width = ImGui::GetContentRegionAvail().x;
    frameTimeGraph(presenter.history(2.0), 2.0, width, ImGui::GetFontSize() * 2.6f);
    ImGui::SetItemTooltip("Presented frame times over 2 s (each as wide as it lasted); the dashed line is one refresh, "
                          "red marks vblanks without a new frame.");
}

void Ui::drawDetailed(const VkContext& context, const Presenter& presenter, Engine* engine) {
    const EngineSnapshot& e = engine_;
    const auto section = [&](const char* name, bool open) {
        if (test_.openAll) ImGui::SetNextItemOpen(true);
        return ImGui::CollapsingHeader(name, open ? ImGuiTreeNodeFlags_DefaultOpen : 0);
    };
    if (engine) {
        const RunStats::View& stats = *statsView_;
        const auto& of = [&](Series series) -> const SeriesStats& { return stats[size_t(series)]; };
        const double outputFps = std::max(e.outputFps, 1.0), frameMs = 1e3 / outputFps;
        const OutputCost cost = currentCost(e);
        if (section("Last 60 seconds", true)) {
            const SeriesStats& game = of(Series::GameFrames);
            statsPlot("Game fps", "The game's own frames in each second. Min and max are its slowest and fastest second; "
                                  "1% low is the frame rate of the slowest 1 % of frames.",
                      game, {true, std::max(e.gridFps, game.fpsMax) * 1.1, 0, game.fpsAvg * 0.9});
            const SeriesStats& shown = of(Series::ShownFrames);
            statsPlot("Output fps", "New frames shown in each second, the game's and the generated ones.", shown,
                      {true, outputFps * 1.1, outputFps, shown.fpsAvg * 0.9});
            statsPlot("Frame time (ms)", "From one new frame on screen to the next. The dashed line is an even pace; red is "
                                         "a visible stutter.",
                      shown, {false, frameMs * 3, frameMs, frameMs * 1.75});
            const SeriesStats& delay = of(Series::Delay);
            statsPlot("Delay to screen (ms)", "From a frame's arrival until it is on screen. The dashed line is the display "
                                              "delay as set.",
                      delay, {false, std::max(e.lookaheadMs * 1.6, delay.max * 1.05), e.lookaheadMs, 0});
            const SeriesStats& gpu = of(Series::GpuTime);
            const double limit = std::max(0.0, cost.budget.binding());
            statsPlot("GPU time per game frame (ms)", "GPU work for one of the game's frames and those generated after it. "
                                                      "The dashed line is its limit; red is over it.",
                      gpu, {false, std::max({limit * 1.25, gpu.max * 1.05, 1.0}), limit, limit});
            if (ImGui::Button("Reset stats") && stats_) stats_->reset();
        }
        if (section("Frames", true) && beginMetrics("frames")) {
            const int64_t total = e.real + e.generated;
            metric(mono_, "Generated", "The share of the frames shown that were made here.",
                   format("%.0f %%", total ? 100.0 * double(e.generated) / double(total) : 0.0));
            metric(mono_, "Late frames", "Times a frame was not ready, so the one before it stayed on screen.",
                   format("%lld", (long long)e.late), e.lateRecent ? kAmber : kText);
            metric(mono_, "Held frames", "Frames shown twice on purpose: at scene cuts, after long gaps, or without frame "
                                         "generation.",
                   format("%lld", (long long)e.held));
            metric(mono_, "No new frame, 60 s", "Screen refreshes in the last minute that got no new frame.",
                   format("%lld", (long long)skipped60_), skipped60_ ? kAmber : kText);
            ImGui::EndTable();
        }
        if (section("GPU", true) && beginMetrics("gpu")) {
            using Stage = FramePipeline::Stage;
            const auto& st = e.stageMs;
            metric(mono_, "To spare", "The time left over, by the tighter of two limits: the time between the game's frames, "
                                      "and the display delay.",
                   format("%.0f %%", std::clamp(100 * cost.headroom99, 0.0, 100.0)), headroomColor(cost.headroom99));
            metric(mono_, "Upload + colour", "Copying a frame to the GPU and converting its colours.",
                   format("%.2f ms", st[Stage::Upload] + st[Stage::InputColor]));
            metric(mono_, "Frame generation", "RIFE: finding the motion and making the new frames.",
                   format("%.2f ms", st[Stage::Interpolate]));
            metric(mono_, "HUD protection", "Finding text and HUD and keeping them steady.",
                   format("%.2f ms", st[Stage::HudPass]));
            metric(mono_, "Upscale + sharpen", "Scaling to the window's size and sharpening. 0 when not used.",
                   format("%.2f ms", st[Stage::Upscale] + st[Stage::Sharpen]));
            metric(mono_, "Window + overlay", "Drawing the frame and this overlay into the window.",
                   format("%.2f ms", present_.gpuMs));
            metric(mono_, "VRAM", "Graphics memory in use, and the most since the start.",
                   format("%.0f MiB (%.0f)", double(e.vramBytes) / 1048576.0,
                          double(context.peakDeviceBytes()) / 1048576.0));
            ImGui::EndTable();
        }
        if (section("Source", false) && beginMetrics("source")) {
            metric(mono_, "Input", "The capture card and its mode, or the file's decoder.", e.source);
            if (e.capturing) {
                metric(mono_, "Colours", "How the card's colours are read (Input settings).",
                       format("BT.%s %s", e.capture.colors.bt709 ? "709" : "601", e.capture.colors.full ? "full" : "limited"));
                metric(mono_, "Card to PC", "From the start of a frame until all of it is here. It adds to the display "
                                            "delay.",
                       format("%.1f ms", e.deliveryMs));
                metric(mono_, "Skipped / missing", "Frames passed over to stay up to date, and frames the card lost.",
                       format("%lld / %lld", (long long)e.capture.skipped, (long long)e.capture.missing));
            }
            if (sound_.playing) {
                metric(mono_, "Sound error", "How far the sound is off the picture, before the audio offset.",
                       format("%+.1f ms", sound_.errorMs));
            }
            ImGui::EndTable();
        }
    }
    if (!section("Technical", !engine) || !beginMetrics("technical")) return;
    metric(mono_, "Version", "Framaleon's version.", FRAMALEON_VERSION);
    metric(mono_, "GPU", "The Vulkan device in use.",
           test_.stress ? std::string("NVIDIA GeForce RTX 4090 Laptop GPU") : context.deviceName());
    metric(mono_, "Refresh rate", "The screen's, as it reports it and as measured.",
           format("%.3f / %.3f Hz", present_.refreshHz, present_.measuredHz));
    const RefreshFit fit = fitRefresh(present_.refreshHz, pacing_.outputFps);
    const char* const pacing = pacing_.sync == Sync::Refresh          ? "every refresh"
                               : pacing_.vrr == VrrState::Active      ? "per frame, VRR on"
                               : pacing_.vrr == VrrState::Inactive    ? "per frame, no VRR"
                                                                      : "per frame, VRR?";
    metric(mono_, "Output, sync", "The output frame rate, and how it is timed to the screen (Sync in the settings).",
           format("%.2f fps, %s", pacing_.outputFps, pacing));
    metric(mono_, "Refreshes per frame", "A whole number shows every frame for the same time.",
           fit.even ? format("%d", fit.whole) : format("%.2f, uneven", fit.ratio),
           fit.even || (pacing_.sync == Sync::Frame && pacing_.vrr == VrrState::Active) ? kText : kAmber);
    metric(mono_, "No new frame, total", "Screen refreshes since the start that got no new frame.",
           format("%lld", (long long)present_.skipped));
    metric(mono_, "Present mode", "FIFO waits for the screen, so nothing tears.",
           format("%s, %s queue", presenter.presentModeName(), present_.sharedQueue ? "shared" : "own"));
    metric(mono_, "Timing", "Where the frame times come from: VK_KHR_present_wait, or acquire times.",
           present_.presentWait ? "present wait" : "acquire");
    if (engine) {
        metric(mono_, "Frame grid", "The source's frame rate, repeated frames included.", format("%.3f fps", e.gridFps));
        metric(mono_, "Processing", "The size and format frames are generated at.",
               format("%ux%u NV12 709", e.width, e.height));
        metric(mono_, "Output size", "The size the frames are upscaled to. The display stretches what is left.",
               format("%ux%u", e.outWidth, e.outHeight));
        metric(mono_, "Repeat check", "CPU time per frame to tell new frames from repeats.", format("%.2f ms", e.detectorMs));
        if (!e.capturing) {
            metric(mono_, "Decode", "CPU time to decode and convert one frame.", format("%.2f ms", e.decodeMs));
        }
        metric(mono_, "Clock resets", "Times the playback clock was moved after a stall.",
               format("%lld", (long long)e.stalls));
    }
    ImGui::EndTable();
}

void Ui::controls(Engine* engine, bool fullscreen, UiActions& actions) {
    // Buttons wrap when the overlay is narrow.
    bool first = true;
    const float limit = ImGui::GetCursorScreenPos().x + std::max(ImGui::GetContentRegionAvail().x,
                                                                   ImGui::GetFontSize() * 16);
    const auto next = [&](const char* label, bool checkbox = false) {
        const ImGuiStyle& style = ImGui::GetStyle();
        const float width = ImGui::CalcTextSize(label, nullptr, true).x + style.FramePadding.x * 2 +
                            (checkbox ? ImGui::GetFrameHeight() + style.ItemInnerSpacing.x : 0);
        if (!first) {
            const float lastRight = ImGui::GetItemRectMax().x;
            if (lastRight + style.ItemSpacing.x + width <= limit) ImGui::SameLine();
        }
        first = false;
    };
    next("Settings (F2)");
    if (ImGui::Button("Settings (F2)")) settingsOpen_ = !settingsOpen_;
    next("Overlay (F1)");
    if (ImGui::Button("Overlay (F1)")) setLevel((config_.level + 1) % 4, actions);
    const char* const screen = fullscreen ? "Windowed (F11)" : "Fullscreen (F11)";
    next(screen);
    if (ImGui::Button(screen)) actions.toggleFullscreen = true;
    if (engine) {
        LiveSettings settings = engine->settings();
        next("RIFE (R)", true);
        bool changed = ImGui::Checkbox("RIFE (R)", &settings.rife);
        next("HUD (H)", true);
        changed |= ImGui::Checkbox("HUD (H)", &settings.hud);
        const char* const pause = live_.paused ? "Resume (Space)" : "Pause (Space)";
        next(pause);
        if (ImGui::Button(pause)) engine->togglePause();
        if (changed) {
            engine->setSettings(settings);
            actions.configChanged = true;
        }
    }
    next("Quit (Ctrl+Q)");
    if (ImGui::Button("Quit (Ctrl+Q)")) requestQuit(actions);
}

void Ui::place(float width) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float margin = 16 * scale();
    const bool right = config_.corner & 1, bottom = config_.corner & 2;
    const ImVec2 pos(viewport->WorkPos.x + (right ? viewport->WorkSize.x - margin : margin),
                     viewport->WorkPos.y + (bottom ? viewport->WorkSize.y - margin : margin));
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always, ImVec2(right ? 1.0f : 0.0f, bottom ? 1.0f : 0.0f));
    if (width > 0) ImGui::SetNextWindowSize(ImVec2(width, 0));
}

UiActions Ui::draw(const VkContext& context, const Presenter& presenter, Engine* engine, bool fullscreen) {
    UiActions actions;
    const double now = hostSeconds();
    refresh(presenter, engine, now);
    watchOutputBudget(engine, now, actions);
    if (test_.stress) applyStress();
    const bool panel = settingsOpen_ || confirmQuit_ || askingReports() || askingCrash() || noticeHasButton();
    const bool active =
        now - lastMouse_ < config_.autoHideSec || panel || ImGui::IsAnyItemActive() || test_.controls;
    const bool cursor = now - lastMouse_ < std::min(2.0f, config_.autoHideSec) || panel;
    // Through ImGui: its SDL backend shows the cursor again in every frame.
    if (!cursor) ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    if (test_.demo) ImGui::GetIO().MouseDrawCursor = cursor;   // ImGui draws it in demo recordings
    shadow_ = config_.opacity < 0.45f;

    const int level = config_.level;
    // A hidden cursor must not open tooltips or click.
    const bool inputs = cursor || ImGui::IsAnyItemActive() || test_.controls;
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoMove | (inputs ? 0 : ImGuiWindowFlags_NoInputs);
    if (level > 0) {
        const bool bar = level == 1 && config_.bar;
        if (bar) {
            const ImGuiViewport* viewport = ImGui::GetMainViewport();
            const bool bottom = config_.corner & 2;
            ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x, viewport->WorkPos.y + (bottom ? viewport->WorkSize.y : 0)),
                                    ImGuiCond_Always, ImVec2(0, bottom ? 1.0f : 0.0f));
            ImGui::SetNextWindowSize(ImVec2(viewport->WorkSize.x, 0));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * scale(), 6 * scale()));
        } else {
            place(level >= 2 ? std::min(ImGui::GetFontSize() * 21,
                                        std::max(ImGui::GetMainViewport()->WorkSize.x * 0.3f, ImGui::GetFontSize() * 18))
                             : 0);
            // Scroll when taller than the screen.
            ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, ImGui::GetMainViewport()->WorkSize.y -
                                                                                   32 * scale()));
        }
        ImGui::SetNextWindowBgAlpha(config_.opacity);
        ImGui::Begin("##overlay", nullptr,
                     (level >= 3 ? flags & ~ImGuiWindowFlags_NoScrollbar : flags) |
                         (level >= 2 && !bar ? 0 : ImGuiWindowFlags_AlwaysAutoResize));
        if (bar) ImGui::PopStyleVar(2);
        if (level >= 1) drawPill(engine, bar);
        if (level >= 2) {
            if (level == 2 || !engine) drawCompact(presenter);
            if (engine) headroomBar(ImGui::GetContentRegionAvail().x);
        }
        if (level >= 3) {
            ImGui::PushFont(nullptr, kFontSize * 0.85f);
            drawDetailed(context, presenter, engine);
            ImGui::PopFont();
        }
        if (active) {
            ImGui::Separator();
            controls(engine, fullscreen, actions);
        }
        ImGui::End();
    }
    if (const double age = now - toastAt_; age < 1.5) {
        static const char* const kNames[] = {"Overlay: off \xE2\x80\x94 F1 to show", "Overlay: minimal",
                                             "Overlay: compact", "Overlay: detailed"};
        const float alpha = float(std::min(1.0, (1.5 - age) / 0.5));
        const ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                       viewport->WorkPos.y + 48 * scale()),
                                ImGuiCond_Always, ImVec2(0.5f, 0.0f));
        ImGui::SetNextWindowBgAlpha(0.8f * alpha);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
        ImGui::Begin("##toast", nullptr, flags | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs);
        ImGui::TextUnformatted(toastText_.empty() ? kNames[level] : toastText_.c_str());
        ImGui::End();
        ImGui::PopStyleVar();
    }
    drawCaption();
    if (engine) drawNotice();
    if (confirmQuit_) drawQuitConfirm(actions);
    else if (askingReports()) drawReportQuestion(actions);
    else if (askingCrash()) drawCrashQuestion(actions);
    else if (askingUpdates()) drawUpdateQuestion(actions);
    else if (newsOpen_ || test_.news) drawNews();
    compare_ = false;
    if (settingsOpen_ && !askingReports() && !askingCrash() && !askingUpdates() && !newsOpen_) {
        const UiActions settings = drawSettings(engine, fullscreen);
        actions.quit |= settings.quit;
        actions.toggleFullscreen |= settings.toggleFullscreen;
        actions.configChanged |= settings.configChanged;
        actions.inputChanged |= settings.inputChanged;
        actions.installUpdate |= settings.installUpdate;
    }
    if (engine) engine->setCompare(compare_);

    return actions;
}

std::string captureText(const CaptureStatus& status) {
    switch (status.state) {
    case CaptureState::Waiting: return "Waiting for " + (status.device.empty() ? "a capture card" : status.device);
    case CaptureState::Running: return "Receiving " + status.mode;
    case CaptureState::NoFrames: return "No signal. Is the console on and connected?";
    case CaptureState::Lost:
    case CaptureState::Denied: return "No picture: " + status.problem;
    }
    return {};
}

bool Ui::noticeHasButton() const {
    return engine_.capturing && engine_.capture.state == CaptureState::Denied && !engine_.capture.page.empty();
}

// Says why there is no picture, whatever the overlay's level.
void Ui::drawNotice() {
    if (!engine_.capturing || engine_.capture.state == CaptureState::Running) return;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.85f);
    ImGui::Begin("##notice", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | (noticeHasButton() ? 0 : ImGuiWindowFlags_NoInputs));
    ImGui::PushTextWrapPos(std::min(ImGui::GetFontSize() * 26, viewport->WorkSize.x * 0.8f));
    ImGui::TextUnformatted(captureText(engine_.capture).c_str());
    if (noticeHasButton()) {
        ImGui::Spacing();
        if (ImGui::Button("Open the camera settings")) SDL_OpenURL(engine_.capture.page.c_str());
    } else {
        ImGui::TextDisabled("F2 opens the settings: the card is chosen on the Input tab.");
    }
    ImGui::PopTextWrapPos();
    ImGui::End();
}

// A stray Ctrl+Q would end a recording, so ask first.
void Ui::drawQuitConfirm(UiActions& actions) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float margin = 16 * scale();
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(viewport->WorkSize.x - 2 * margin,
                                                             viewport->WorkSize.y - 2 * margin));
    ImGui::SetNextWindowBgAlpha(0.96f);
    ImGui::SetNextWindowFocus();
    if (!ImGui::Begin("Quit Framaleon?", nullptr,
                      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
                          ImGuiWindowFlags_NoResize | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }
    const float wrap = std::min(ImGui::GetFontSize() * 24, viewport->WorkSize.x - 2 * margin -
                                                               2 * ImGui::GetStyle().WindowPadding.x);
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
    ImGui::TextUnformatted(quitReason_.c_str());
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Button, u32(kRed, 0.55f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, u32(kRed, 0.75f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, u32(kRed, 0.9f));
    if (ImGui::Button("Quit (Enter)")) actions.quit = true;
    ImGui::PopStyleColor(3);
    sameLineIfFits(buttonWidth("Keep running (Esc)"));
    if (ImGui::Button("Keep running (Esc)")) confirmQuit_ = false;
    ImGui::End();
}

} // namespace framaleon::live
