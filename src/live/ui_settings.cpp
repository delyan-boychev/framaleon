// SPDX-License-Identifier: GPL-3.0-or-later
// The settings window: one tab per group, and an area at the bottom that explains the setting under the pointer.
#include "live/ui.h"
#include "live/ui_widgets.h"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <iterator>

namespace framaleon::live {

using namespace ui;
using rife::kFlowPresets;

namespace {

const char* const kTabs[] = {"Picture", "Display", "Overlay", "Input"};

struct Help {
    const char* what;
    const char* cost;
    const char* unsure;
};
constexpr Help kGeneration{"Adds new frames between the game's own for smoother motion.", "High", "On"};
constexpr Help kMotion{"Higher handles fast motion better.", "High", "High"};
constexpr Help kOutput{"How many frames per second you see. 120 needs a 120 Hz screen.", "High at 120", "60 fps"};
constexpr Help kHud{"Keeps text and HUD sharp.", "Medium", "On"};
constexpr Help kHudStrength{"Higher keeps the HUD steadier. Lower it if parts of the scene stick.", "None", "Normal"};
constexpr Help kUpscaling{"Fits the picture to a larger screen with less blur.", "Depends on the screen's size", "Lanczos"};
constexpr Help kSharpening{"Makes the picture crisper. Too much looks harsh.", "Low, more on a larger screen", "Your taste"};
constexpr Help kPrecision{"16 bit is faster, 32 bit a little more exact. Both look the same.", "Lower with 16 bit",
                          "Auto"};
constexpr Help kGpu{"Which card does the work. Auto picks the fastest type.", "None", "Auto"};
constexpr Help kCompare{"Shows the picture without upscaling and sharpening while you hold it.", nullptr, nullptr};
constexpr Help kDelay{"Lower feels more responsive. Auto finds the lowest that stays smooth.", "None", "Auto"};
constexpr Help kSync{"How frames are timed to your screen. VRR needs a G-Sync or FreeSync screen, in fullscreen.", "None",
                     "Auto"};
constexpr Help kScale{"The size of this window and the overlay.", nullptr, nullptr};
constexpr Help kMode{"The size and rate your card sends. Match your console's output.", "None", "Automatic"};
constexpr Help kMatrix{"Change it if reds and greens look slightly wrong.", "None", "Auto"};
constexpr Help kRange{"Change it if black looks grey, or dark areas lose their detail.", "None", "Auto"};
constexpr Help kRepeats{"How the app spots repeated frames. Change it only if motion stutters.", "None", "Auto"};
constexpr Help kSoundInput{"Where the game's sound comes from.", "None", "Automatic"};
constexpr Help kOffset{"Move it right if you hear things before you see them, left if after.", "None", "0 ms"};
constexpr const Help* kHelps[] = {&kGeneration, &kMotion, &kOutput, &kHud,   &kHudStrength, &kUpscaling,
                                  &kSharpening, &kCompare, &kDelay, &kSync,  &kScale,       &kMode,
                                  &kMatrix,     &kRange,  &kRepeats, &kSoundInput,  &kOffset,      &kGpu,
                                  &kPrecision};

const Help* hovered = nullptr;   // the setting to explain this frame

// Everything drawn during its life is one setting, explained while the pointer or the keyboard is on it.
class Setting {
public:
    explicit Setting(const Help& help) : help_(help) { ImGui::BeginGroup(); }
    ~Setting() {
        ImGui::EndGroup();
        const ImGuiContext& g = *ImGui::GetCurrentContext();
        ImGuiWindow* const window = ImGui::GetCurrentWindow();
        const ImRect area(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
        const bool focused = g.NavCursorVisible && g.NavWindow == window && g.NavId &&
                             area.Contains(ImGui::WindowRectRelToAbs(window, window->NavRectRel[ImGuiNavLayer_Main]).GetCenter());
        if (focused || ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
            hovered = &help_;
        }
    }
    Setting(const Setting&) = delete;
    Setting& operator=(const Setting&) = delete;

private:
    const Help& help_;
};

float textHeight(const std::string& text, float width) { return ImGui::CalcTextSize(text.c_str(), nullptr, false, width).y; }

void helpLine(const char* label, const char* value) {
    if (!value) return;
    ImGui::TextDisabled("%s", label);
    ImGui::SameLine(0, ImGui::GetStyle().ItemInnerSpacing.x);
    ImGui::TextUnformatted(value);
}

float helpHeight(float width) {
    float text = 0;
    for (const Help* help : kHelps) text = std::max(text, textHeight(help->what, width));
    return text + 2 * ImGui::GetTextLineHeightWithSpacing() + 2 * ImGui::GetStyle().ItemSpacing.y;
}

void note(const ImVec4& color, const std::string& text) {
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(color, "%s", text.c_str());
    ImGui::PopTextWrapPos();
}

// Radio buttons in a row, which wrap when it is full. Returns the index clicked, or -1.
template <typename Label, typename Enabled>
int radios(int count, int selected, Label&& label, Enabled&& enabled) {
    int clicked = -1;
    for (int i = 0; i < count; ++i) {
        const std::string name = label(i);
        if (i > 0) sameLineIfFits(toggleWidth(name.c_str()));
        ImGui::BeginDisabled(!enabled(i));
        if (ImGui::RadioButton(name.c_str(), i == selected)) clicked = i;
        ImGui::EndDisabled();
    }
    return clicked;
}
constexpr auto kAll = [](int) { return true; };

bool selectable(const std::string& name, bool selected, int id) {
    ImGui::PushID(id);
    const bool clicked = ImGui::Selectable(elide(name, ImGui::GetMainViewport()->WorkSize.x * 0.7f).c_str(), selected);
    ImGui::PopID();
    return clicked;
}

// A list of names after a few fixed choices. Returns true when `value` changed.
bool nameCombo(const char* label, std::string& value, const std::vector<Choice>& fixed,
               const std::vector<std::string>& names) {
    std::string preview = value;
    for (const Choice& choice : fixed) {
        if (value == choice.value) preview = choice.label;
    }
    bool changed = false;
    if (!combo(field(label, 16), preview.c_str())) return false;
    int id = 0;
    for (const Choice& choice : fixed) {
        if (selectable(choice.label, value == choice.value, id++) && value != choice.value) {
            value = choice.value;
            changed = true;
        }
    }
    for (const std::string& name : names) {
        if (selectable(name, value == name, id++) && value != name) {
            value = name;
            changed = true;
        }
    }
    ImGui::EndCombo();
    return changed;
}

} // namespace

void Ui::drawMotionDetail(LiveSettings& settings, bool& changed) {
    const Setting setting(kMotion);
    ImGui::SeparatorText("Motion detail");
    const int rows = flowRows(settings.flow);
    int level = -1;
    for (int i = 0; i < int(kFlowPresets.size()); ++i) {
        if (rows == int(kFlowPresets[size_t(i)].rows)) level = i;
    }
    // Auto comes first, where there is one.
    const int first = kHasAutoDetail ? 1 : 0;
    const int selected = settings.autoFlow ? 0 : level < 0 ? -1 : level + first;
    const int clicked = radios(int(kFlowPresets.size()) + first, selected,
                               [&](int i) { return std::string(i < first ? "Auto" : kDetailLabels[i - first]); }, kAll);
    if (clicked >= 0 && clicked != selected) {
        settings.autoFlow = clicked < first;
        settings.flow = settings.autoFlow ? "high" : kFlowPresets[size_t(clicked - first)].name;
        changed = true;
    }
    if (settings.autoFlow && level >= 0) note(kGrey, format("Now: %s. Goes lower if frames keep coming late.", kDetailLabels[level]));
    if (selected < 0) ImGui::TextDisabled("Your own: %s", settings.flow.c_str());

    if (live_.rebuilding) return note(kAmber, "Applying...");
    if (!live_.applied.rife) return note(kGrey, "GPU: not used while frame generation is off");
    const OutputCost cost = currentCost(engine_);
    if (!cost.known) return note(kGrey, "GPU: measuring...");
    const double free = cost.headroom99;
    const std::string amount = free >= 0 ? format("GPU: %.0f%% to spare", std::floor(100 * free))
                                         : std::string("GPU: too slow");
    note(headroomColor(free), amount);
    if (free >= 0.03 || (settings.autoFlow && level > 0)) return;
    // The best lower size that would fit, else another way out.
    const int current = flowRows(live_.applied.flow);
    const double motion = engine_.stageMs[FramePipeline::Interpolate];
    for (int i = int(kFlowPresets.size()) - 1; i >= 0 && current > 0; --i) {
        const double ratio = double(kFlowPresets[size_t(i)].rows) / current;
        if (ratio < 1 && cost.p99 + motion * (ratio * ratio - 1) < 0.95 * cost.budget.binding()) {
            return note(kAmber, format("%s Try %s.", free < 0 ? "Too slow for this GPU." : "Close to this GPU's limit.",
                                       kDetailLabels[i]));
        }
    }
    const bool delay = cost.budget.latencyMs < cost.budget.throughputMs && engine_.longestDelayMs < kDelays[2].ms - 1;
    note(kAmber, delay ? "Too slow for this display delay. Raise it on the Display tab."
                       : "Too slow for this GPU. Try turning HUD protection or sharpening off.");
}

void Ui::drawOutputRate(LiveSettings& settings, bool& changed) {
    const Setting setting(kOutput);
    ImGui::SeparatorText("Output");
    OutputCost costs[3];
    double fps[3] = {};
    for (int m = 1; m <= 2; ++m) {
        const RateOption& rate = live_.rateAt[size_t(m)];
        fps[m] = rate.gridFps * rate.multiple;
        costs[m] = estimateOutputCost(engine_, m, engine_.longestDelayMs, pacing_.latchMs,
                                      outputFitsDisplay(present_.refreshHz, fps[m], pacing_.vrr));
    }
    const int clicked = radios(2, settings.outputMultiple - 1, [&](int i) { return format("%.0f fps", fps[i + 1]); },
                               [&](int i) {
                                   return costs[i + 1].verdict != OutputCost::Verdict::Refuse ||
                                          settings.outputMultiple == i + 1;
                               });
    if (clicked >= 0) {
        settings.outputMultiple = clicked + 1;
        changed = true;
    }
    const OutputCost& high = costs[2];
    if (high.verdict != OutputCost::Verdict::Refuse || !live_.applied.rife) return;
    const std::string name = format("%.0f fps", fps[2]);
    const ImVec4& color = settings.outputMultiple == 2 ? kAmber : kGrey;
    if (!high.fitsDisplay) {
        note(color, name + format(" needs a %.0f Hz screen.", std::round(fps[2] / 10) * 10));
    } else if (high.known && high.p99 < high.budget.throughputMs * (1 - kRefuseHeadroom)) {
        note(color, name + " needs a longer display delay. Try Smooth.");
    } else if (high.known) {
        note(color, flowRows(settings.flow) > int(kFlowPresets[0].rows) ? name + " needs a faster GPU or a lower motion detail."
                                                                       : name + " needs a faster GPU.");
    }
}

void Ui::drawPrecision(LiveSettings& settings, bool& changed) {
    const Setting setting(kPrecision);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("RIFE precision");
    sameLineIfFits(toggleWidth(kPrecisions[0].label));
    int selected = 0;
    for (int i = 0; i < int(std::size(kPrecisions)); ++i) {
        if (settings.rifeBits == kPrecisions[i].value) selected = i;
    }
    ImGui::PushID("precision");   // Motion detail has an Auto too
    const int clicked = radios(int(std::size(kPrecisions)), selected,
                               [](int i) { return std::string(kPrecisions[i].label); }, kAll);
    ImGui::PopID();
    if (clicked >= 0 && clicked != selected) {
        settings.rifeBits = kPrecisions[clicked].value;
        changed = true;
    }
    if (selected == 0) note(kGrey, nativeHalf_ ? "Now: 16 bit" : "Now: 32 bit");
}

void Ui::drawGpu(UiActions& actions) {
    const Setting setting(kGpu);
    const int selected = gpus_.find(config_.gpuUuid, config_.gpuName);
    const auto choose = [&](const std::string& uuid, const std::string& name) {
        config_.gpuUuid = uuid;
        config_.gpuName = name;
        actions.configChanged = true;
    };
    const auto saved = [&] { return !config_.gpuUuid.empty() || !config_.gpuName.empty(); };
    const std::string preview = !saved() ? "Auto" : selected < 0 ? config_.gpuName : gpus_.entries[size_t(selected)].label;
    ImGui::TextUnformatted("Graphics card");
    ImGui::SetNextItemWidth(-FLT_MIN);   // the whole row, or the numbers of equal cards are cut off
    bool changed = false;
    if (combo("##Graphics card", preview.c_str())) {
        if (selectable("Auto", !saved(), 0) && saved()) {
            choose("", "");
            changed = true;
        }
        for (int i = 0; i < int(gpus_.entries.size()); ++i) {
            const GpuMenu::Entry& entry = gpus_.entries[size_t(i)];
            if (selectable(entry.label, i == selected, i + 1) && i != selected) {
                choose(entry.uuid, entry.name);
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    const int now = gpus_.find(config_.gpuUuid, config_.gpuName);
    const int wanted = now < 0 ? gpus_.automatic : gpus_.entries[size_t(now)].index;
    if (gpuGiven_) {
        note(kGrey, "The command line chose the card for this run.");
    } else {
        if (saved() && now < 0) note(kAmber, "This card was not found, so Auto is used.");
        if (wanted != gpus_.running) note(kAmber, "Restart to use this card.");
    }
    if (changed) ImGui::SetScrollHereY(1.0f);   // the note may be new, and below the edge
}

void Ui::drawPictureTab(Engine& engine, UiActions& actions) {
    LiveSettings settings = engine.settings();
    bool changed = false;
    {
        const Setting setting(kGeneration);
        changed |= ImGui::Checkbox("Frame generation (R)", &settings.rife);
    }
    drawMotionDetail(settings, changed);
    drawOutputRate(settings, changed);
    ImGui::SeparatorText("HUD");
    {
        const Setting setting(kHud);
        changed |= ImGui::Checkbox("HUD protection (H)", &settings.hud);
    }
    {
        const Setting setting(kHudStrength);
        ImGui::BeginDisabled(!settings.hud);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("HUD strength");
        sameLineIfFits(toggleWidth(kStrengths[0].label));
        int selected = -1;
        for (int i = 0; i < int(std::size(kStrengths)); ++i) {
            if (std::abs(settings.hudLooseness - kStrengths[i].value) < 0.01f) selected = i;
        }
        ImGui::PushID("strength");
        const int clicked = radios(int(std::size(kStrengths)), selected,
                                   [](int i) { return std::string(kStrengths[i].label); }, kAll);
        ImGui::PopID();
        if (clicked >= 0) {
            settings.hudLooseness = kStrengths[clicked].value;
            changed = true;
        }
        ImGui::EndDisabled();
        if (selected < 0) ImGui::TextDisabled("Your own: %+.2f", double(settings.hudLooseness));
    }
    {
        const Setting setting(kUpscaling);
        ImGui::SeparatorText("Upscaling");
        int selected = 0;
        for (int i = 0; i < int(std::size(kUpscales)); ++i) {
            if (settings.upscale == kUpscales[i].value) selected = i;
        }
        const int clicked = radios(int(std::size(kUpscales)), selected,
                                   [](int i) { return std::string(kUpscales[i].label); }, kAll);
        if (clicked >= 0) {
            settings.upscale = kUpscales[clicked].value;
            changed = true;
        }
        if (!live_.upscaleFits) {
            note(kAmber, "Not enough video memory for this screen, so it is left out.");
        } else if (settings.upscale == "none") {
            note(kGrey, "The screen enlarges the picture, which looks softer.");
        } else if (live_.outWidth <= live_.width) {
            note(kGrey, "Nothing to do: the window is no larger than the picture.");
        }
    }
    {
        const Setting setting(kSharpening);
        // Applied when let go, since each change is timed again.
        ImGui::SliderFloat(field("Sharpening", 10).c_str(), sharpenEdit_ < 0 ? &settings.sharpen : &sharpenEdit_, 0.0f, 1.0f,
                           "%.2f", ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemActive()) {
            if (sharpenEdit_ < 0) sharpenEdit_ = settings.sharpen;
        } else if (sharpenEdit_ >= 0) {
            settings.sharpen = sharpenEdit_;
            sharpenEdit_ = -1;
            changed = true;
        }
    }
    {
        const Setting setting(kCompare);
        ImGui::Button("Hold to compare");
        compare_ = ImGui::IsItemActive();
    }
    if (test_.openAll) ImGui::SetNextItemOpen(true);
    if (ImGui::CollapsingHeader("Advanced")) {
        drawPrecision(settings, changed);
        if (gpus_.entries.size() > 1) drawGpu(actions);
    }
    if (changed) {
        if (sharpenEdit_ >= 0) settings.sharpen = engine.settings().sharpen;
        engine.setSettings(settings);
        actions.configChanged = true;
    }
}

void Ui::drawDelay(Engine& engine, UiActions& actions) {
    LiveSettings settings = engine.settings();
    {
        const Setting setting(kDelay);
        ImGui::SeparatorText("Display delay (L)");
        constexpr int kPresets = int(std::size(kDelays)), kCustom = kPresets + 1;   // Auto comes first
        int selected = settings.autoDelay ? 0 : kCustom;
        for (int i = 0; i < kPresets && !settings.autoDelay && !customDelay_; ++i) {
            if (std::abs(settings.lookaheadMs - kDelays[i].ms) < 0.5) selected = i + 1;
        }
        const int clicked = radios(kPresets + 2, selected, [](int i) {
            return i == 0         ? std::string("Auto")
                   : i == kCustom ? std::string("Custom")
                                  : format("%s (%.0f ms)", kDelays[i - 1].label, kDelays[i - 1].ms);
        }, kAll);
        if (clicked >= 0) {
            customDelay_ = clicked == kCustom;   // starts from the delay in use
            settings.autoDelay = clicked == 0;
            if (clicked > 0 && clicked < kCustom) settings.lookaheadMs = kDelays[clicked - 1].ms;
            engine.setSettings(settings);
            actions.configChanged = true;
        }
        if (selected == kCustom) {
            float ms = delayEdit_ > 0 ? delayEdit_ : float(settings.lookaheadMs);
            ImGui::SliderFloat(field("Delay", 10).c_str(), &ms, 20, 100, "%.0f ms");
            // Applied when let go: every change makes the picture and the sound jump.
            if (ImGui::IsItemActive()) delayEdit_ = std::round(ms);
            if (ImGui::IsItemDeactivatedAfterEdit() && delayEdit_ > 0) {
                settings.lookaheadMs = std::clamp(delayEdit_, 20.0f, 100.0f);
                engine.setSettings(settings);
                actions.configChanged = true;
            }
            if (!ImGui::IsItemActive()) delayEdit_ = 0;
        }
        if (settings.autoDelay) {
            note(kGrey, engine_.delaySettled ? format("Auto: %.0f ms", settings.lookaheadMs) : std::string("Auto: measuring..."));
        }
        const OutputCost cost = currentCost(engine_);
        if (cost.known && cost.budget.latencyMs < cost.budget.throughputMs && cost.headroom99 < 0) {
            const bool longer = !settings.autoDelay && settings.lookaheadMs < kDelays[2].ms - 1;
            note(kAmber, longer ? format("Too short for this GPU. Try %s.",
                                         settings.lookaheadMs < kDelays[1].ms - 1 ? kDelays[1].label : kDelays[2].label)
                                : std::string("Too short for this GPU. Try a lower motion detail."));
        }
    }
    note(kGrey, format(engine_.capturing ? "The picture is now %.0f ms behind the console."
                                         : "The picture is now %.0f ms behind the video.",
                       latencyShown_ + engine_.deliveryMs));
}

void Ui::drawDisplayTab(Engine* engine, bool fullscreen, UiActions& actions) {
    if (ImGui::Button(fullscreen ? "Windowed (F11)" : "Fullscreen (F11)")) actions.toggleFullscreen = true;
#ifdef __APPLE__
    // macOS needs a window's picture about a refresh earlier.
    if (!fullscreen) note(kGrey, "Use fullscreen on a Mac: motion in a window is less smooth.");
#endif
    {
        const Setting setting(kScale);
        float percent = 100 * (scaleEdit_ > 0 ? scaleEdit_ : scale());
        ImGui::SliderFloat(field("UI scale", 10).c_str(), &percent, 75, 300, "%.0f%%", ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemActive()) {
            // Applied when let go, or the slider would move under the pointer.
            scaleEdit_ = std::round(percent / 5) * 0.05f;
        } else if (scaleEdit_ > 0) {
            config_.scale = scaleEdit_;
            scaleEdit_ = 0;
            actions.configChanged = true;
        }
        sameLineIfFits(buttonWidth("Automatic"));
        if (ImGui::Button("Automatic")) {
            config_.scale = 0;
            actions.configChanged = true;
        }
    }
    if (engine) drawDelay(*engine, actions);
    const DisplayAdvice advice = adviseDisplay(present_.refreshHz, pacing_.outputFps, pacing_.sync, pacing_.vrr);
    ImGui::SeparatorText("Screen");
    note(advice.smooth ? kGreen : kAmber, advice.summary);
    if (!advice.advice.empty()) note(kAmber, advice.advice);
    if (test_.openAll) ImGui::SetNextItemOpen(true);
    if (!ImGui::CollapsingHeader("Advanced")) return;
    const Setting setting(kSync);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Sync");
    sameLineIfFits(toggleWidth("Auto"));
    static constexpr SyncMode kModes[] = {SyncMode::Auto, SyncMode::Refresh, SyncMode::Vrr};
    static const char* const kNames[] = {"Auto", "Every refresh", "VRR"};
    const int selected = int(std::find(std::begin(kModes), std::end(kModes), config_.sync) - std::begin(kModes));
    const int clicked = radios(3, selected, [](int i) { return std::string(kNames[i]); }, kAll);
    if (clicked >= 0) {
        config_.sync = kModes[clicked];
        actions.configChanged = true;
    }
}

void Ui::drawOverlayTab(UiActions& actions) {
    ImGui::SeparatorText("Overlay (F1)");
    static const char* const kLevels[] = {"Off", "Minimal", "Compact", "Detailed"};
    const int clicked = radios(4, config_.level, [](int i) { return std::string(kLevels[i]); }, kAll);
    if (clicked >= 0) setLevel(clicked, actions);
    actions.configChanged |= ImGui::Checkbox("Minimal as a bar along the edge", &config_.bar);
    static const char* const kCorners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
    if (combo(field("Corner", 10), kCorners[config_.corner])) {
        for (int i = 0; i < 4; ++i) {
            if (ImGui::Selectable(kCorners[i], config_.corner == i)) {
                config_.corner = i;
                actions.configChanged = true;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SliderFloat(field("Opacity", 10).c_str(), &config_.opacity, 0.2f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    actions.configChanged |= ImGui::IsItemDeactivatedAfterEdit();
    ImGui::SliderFloat(field("Hide controls after", 10).c_str(), &config_.autoHideSec, 1.0f, 30.0f, "%.0f s",
                       ImGuiSliderFlags_AlwaysClamp);
    actions.configChanged |= ImGui::IsItemDeactivatedAfterEdit();
}

void Ui::refreshDevices() {
    // Asking takes a moment, so another thread does it.
    const auto ready = [&] { return deviceScan_.wait_for(std::chrono::seconds(0)) == std::future_status::ready; };
    if (deviceScan_.valid() && ready()) devices_ = deviceScan_.get();
    const double now = hostSeconds();
    if (deviceScan_.valid() || now - scannedAt_ < 2) return;
    scannedAt_ = now;
    deviceScan_ = std::async(std::launch::async, [] {
        return Devices{listCaptureDevices(), Sound::inputs(), Sound::outputs()};
    });
}

void Ui::drawInputTab(Engine& engine, UiActions& actions) {
    refreshDevices();
    InputConfig input = input_;
    if (live_.capturing) {
        const CaptureStatus& card = live_.capture;
        ImGui::SeparatorText("Capture card");
        const std::string status = captureText(card);
        note(card.state == CaptureState::Running ? kGreen : kAmber, status);
        std::vector<std::string> names;
        const CaptureDevice* current = nullptr;
        for (const CaptureDevice& device : devices_.cards) {
            names.push_back(device.name);
            if (device.name == card.device) current = &device;
        }
        nameCombo("Card", input.capture.device, {{"Automatic", ""}}, names);
        {
            const Setting setting(kMode);
            std::vector<std::string> modes;
            if (current) {
                for (const CaptureMode& mode : current->modes) modes.push_back(mode.name());
            }
            nameCombo("Mode", input.capture.mode, {{"Automatic", ""}}, modes);
        }
    } else {
        ImGui::SeparatorText("Video file");
        ImGui::TextUnformatted(elide(live_.source, ImGui::GetContentRegionAvail().x).c_str());
    }
    ImGui::SeparatorText("Sound");
    if (live_.capturing) {
        const Setting setting(kSoundInput);
        nameCombo("From", input.sound.input, {{"Automatic", ""}, {"None", "none"}}, devices_.inputs);
    }
    nameCombo("To", input.sound.output, {{"The system's choice", ""}}, devices_.outputs);
    if (!sound_.problem.empty()) note(kAmber, "No sound: " + sound_.problem);
    else if (!sound_.playing) note(kGrey, live_.capturing ? "No sound yet" : "This file has no sound");
    float percent = input.sound.volume * 100;
    if (ImGui::SliderFloat(field("Volume", 10).c_str(), &percent, 0, 100, "%.0f%%", ImGuiSliderFlags_AlwaysClamp)) {
        input.sound.volume = percent / 100;
    }
    sameLineIfFits(toggleWidth("Mute (M)"));
    ImGui::Checkbox("Mute (M)", &input.sound.mute);
    {
        const Setting setting(kOffset);
        float offset = offsetEdit_.value_or(float(input.sound.offsetMs));
        ImGui::SliderFloat(field("Audio offset", 10).c_str(), &offset, -200, 200, "%+.0f ms", ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemActive()) {
            offsetEdit_ = offset;   // applied when let go, since each change makes the sound jump
        } else if (offsetEdit_) {
            input.sound.offsetMs = std::round(*offsetEdit_);
            offsetEdit_.reset();
        }
    }
    if (test_.openAll) ImGui::SetNextItemOpen(true);
    if (ImGui::CollapsingHeader("Advanced")) {
        {
            const Setting setting(kRepeats);
            LiveSettings settings = engine.settings();
            if (nameCombo("Repeated frames", settings.repeats,
                          {{"Auto", "auto"}, {"Exact", "exact"}, {"Compressed", "compressed"}}, {})) {
                engine.setSettings(settings);
                actions.configChanged = true;
            }
        }
        if (live_.capturing) {
            {
                const Setting setting(kMatrix);
                nameCombo("Colours", input.capture.matrix,
                          {{"Auto", "auto"}, {"HD (BT.709)", "709"}, {"SD (BT.601)", "601"}}, {});
            }
            const Setting setting(kRange);
            nameCombo("Black level", input.capture.range, {{"Auto", "auto"}, {"Limited", "limited"}, {"Full", "full"}}, {});
        }
    }
    if (input == input_) return;
    input_ = input;
    actions.inputChanged = actions.configChanged = true;
}

UiActions Ui::drawSettings(Engine* engine, bool fullscreen) {
    UiActions actions;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImGuiStyle& style = ImGui::GetStyle();
    const float margin = std::min(16 * scale(), 0.03f * std::min(viewport->WorkSize.x, viewport->WorkSize.y));
    const ImVec2 room(viewport->WorkSize.x - 2 * margin, viewport->WorkSize.y - 2 * margin);
    // Wide enough for the tab bar, and tall enough for the longest tab, but never larger than the screen.
    float tabs = 2 * style.WindowPadding.x;
    for (const char* tab : kTabs) tabs += buttonWidth(tab) + style.ItemInnerSpacing.x;
    const ImVec2 size(std::min(std::max(ImGui::GetFontSize() * 27, tabs), room.x),
                      std::min(ImGui::GetFontSize() * 42, room.y));
    // On the side away from the overlay, and always on screen.
    const bool overlayRight = config_.corner & 1;
    const ImGuiWindow* const last = ImGui::FindWindowByName("Settings");
    ImVec2 pos(viewport->WorkPos.x + (overlayRight ? margin : viewport->WorkSize.x - margin - size.x),
               viewport->WorkPos.y + (viewport->WorkSize.y - size.y) / 2);
    if (last && last->WasActive) pos = last->Pos;
    pos.x = std::clamp(pos.x, viewport->WorkPos.x + margin, viewport->WorkPos.x + margin + room.x - size.x);
    pos.y = std::clamp(pos.y, viewport->WorkPos.y + margin, viewport->WorkPos.y + margin + room.y - size.y);
    if (!last || !last->WasActive || pos.x != last->Pos.x || pos.y != last->Pos.y) ImGui::SetNextWindowPos(pos);
    ImGui::SetNextWindowSize(size);
    ImGui::SetNextWindowBgAlpha(0.94f);
    if (!ImGui::Begin("Settings", &settingsOpen_, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                                      ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar)) {
        ImGui::End();
        return actions;
    }
    const float width = ImGui::GetContentRegionAvail().x;
    // On a very small screen the explanations make way for the settings.
    float help = helpHeight(width);
    const float footer = ImGui::GetFrameHeightWithSpacing() + style.ItemSpacing.y;
    if (ImGui::GetContentRegionAvail().y - help - footer < ImGui::GetFontSize() * 9) help = 0;
    hovered = nullptr;

    // On narrow screens the tab bar scrolls instead of cutting its labels.
    ImGuiTabBarFlags tabFlags = ImGuiTabBarFlags_FittingPolicyScroll;
    if (width < tabs - 2 * style.WindowPadding.x) tabFlags |= ImGuiTabBarFlags_TabListPopupButton;
    if (ImGui::BeginTabBar("tabs", tabFlags)) {
        for (const char* tab : kTabs) {
            const std::string name = tab;
            if (!engine && name != "Display" && name != "Overlay") continue;
            if (!ImGui::BeginTabItem(tab, nullptr, test_.tab == name ? ImGuiTabItemFlags_SetSelected : 0)) continue;
            ImGui::BeginChild("content", ImVec2(0, -help - footer), ImGuiChildFlags_NavFlattened);
            if (test_.scrollDown) ImGui::SetScrollY(ImGui::GetScrollMaxY());
            if (name == "Picture") drawPictureTab(*engine, actions);
            if (name == "Display") drawDisplayTab(engine, fullscreen, actions);
            if (name == "Overlay") drawOverlayTab(actions);
            if (name == "Input") drawInputTab(*engine, actions);
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    if (help > 0) {
        ImGui::Separator();
        const float top = ImGui::GetCursorPosY();
        if (test_.stress) hovered = &kSync;   // the longest text
        if (hovered) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(hovered->what);
            ImGui::PopTextWrapPos();
            helpLine("GPU cost:", hovered->cost);
            helpLine("If unsure:", hovered->unsure);
        }
        ImGui::SetCursorPosY(top + help - style.ItemSpacing.y);
    }
    ImGui::Separator();
    if (ImGui::Button("Reset to defaults")) {
        if (engine) engine->setSettings(defaults_);
        config_ = UiConfig{};
        input_ = InputConfig{};
        actions.configChanged = actions.inputChanged = true;
    }
    sameLineIfFits(buttonWidth("Close (Esc)"));
    if (ImGui::Button("Close (Esc)")) settingsOpen_ = false;
    ImGui::End();
    return actions;
}

} // namespace framaleon::live
