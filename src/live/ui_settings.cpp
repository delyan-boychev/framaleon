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

constexpr const char* kPrivacyUrl = "https://github.com/delyan-boychev/framaleon/blob/main/PRIVACY.md";
const char* const kTabs[] = {"Picture", "Display", "Overlay", "Input", "Reports"};

struct Help {
    const char* what;
    const char* cost;
    const char* unsure;
};
constexpr Help kGeneration{"Adds new frames between the game's own for smoother motion.", "High", "On"};
constexpr Help kMotion{"The size at which movement is measured. Higher handles fast motion better.", "High", "High"};
constexpr Help kOutput{"How many frames per second you see. 120 needs a 120 Hz screen, or a faster one with VRR.",
                       "High at 120", "60 fps"};
constexpr Help kHud{"Keeps text and HUD sharp in the new frames.", "Medium", "On"};
constexpr Help kHudStrength{"Higher keeps the HUD steadier. Lower it if parts of the scene stick.", "None", "Normal"};
constexpr Help kPicture{"The size of the frames that RIFE makes. Auto matches the input and the screen. "
                        "Upscaling then fills the screen.",
                        "High above 1080p", "1080p"};
constexpr Help kUpscaling{"Fits the picture to a larger screen with less blur.", "Depends on the screen's size", "Lanczos"};
constexpr Help kSharpening{"Makes the picture crisper. Too much looks harsh.", "Low, more on a larger screen", "Your taste"};
constexpr Help kPrecision{"16 bit is faster, 32 bit a little more exact. Both look the same.", "Lower with 16 bit",
                          "Auto"};
constexpr Help kGpu{"Which graphics card does the work. Auto picks the fastest type.", "None", "Auto"};
constexpr Help kCompare{"Shows the picture without upscaling and sharpening while you hold it.", nullptr, nullptr};
constexpr Help kDelay{"Lower feels more responsive. Auto finds the lowest that stays smooth.", "None", "Auto"};
constexpr Help kSoftLanding{"When the game misses a frame, the motion slows down for a moment, so the delay can stay short. Off: "
                            "the motion stays even, but the delay gets longer.", "None", "On"};
constexpr Help kSync{"How frames are timed to your screen. VRR needs a G-Sync or FreeSync screen, in fullscreen.", "None",
                     "Auto"};
constexpr Help kScale{"The size of this window and the overlay. Auto follows the screen.", nullptr, "Auto"};
constexpr Help kLevel{"How much the overlay shows. F1 goes through the choices.", nullptr, nullptr};
constexpr Help kBar{"Shows the minimal overlay as a thin bar along the edge.", nullptr, nullptr};
constexpr Help kCorner{"Where the overlay sits.", nullptr, nullptr};
constexpr Help kOpacity{"How dark the overlay's background is.", nullptr, nullptr};
constexpr Help kHide{"How long the overlay's buttons stay after you move the mouse.", nullptr, nullptr};
constexpr Help kDevice{"Which capture card to use. Auto takes the first one.", "None", "Auto"};
constexpr Help kMode{"The size and rate your card sends. Match your console's output.", "None", "Auto"};
constexpr Help kMatrix{"Change it if reds and greens look slightly wrong.", "None", "Auto"};
constexpr Help kRange{"Change it if black looks grey, or dark areas lose their detail. If this window is too dark as well, "
                      "it is the TV's HDMI black level.", "None", "Auto"};
constexpr Help kRepeats{"How the app spots repeated frames: Exact for a clean signal, Compressed for MJPEG and video files. "
                        "Change it only if motion stutters.", "None", "Auto"};
constexpr Help kSoundInput{"Where the game's sound comes from. Auto takes the capture card's.", "None", "Auto"};
constexpr Help kSoundOutput{"Where you hear it. Auto follows the system's setting.", "None", "Auto"};
constexpr Help kVolume{"How loud Framaleon plays the game's sound.", nullptr, nullptr};
constexpr Help kOffset{"Move it right if you hear things before you see them, left if after.", "None", "0 ms"};
constexpr Help kReset{"Sets everything back except your choices under Reports. Click twice.", nullptr, nullptr};
constexpr const Help* kHelps[] = {&kLevel, &kBar, &kCorner, &kOpacity, &kHide, &kDevice, &kSoundOutput,
                                  &kVolume, &kReset, &kGeneration, &kMotion, &kOutput, &kHud, &kHudStrength,
                                  &kUpscaling, &kSharpening, &kCompare, &kDelay, &kSoftLanding, &kSync, &kScale, &kMode,
                                  &kMatrix, &kRange, &kRepeats, &kSoundInput, &kOffset, &kGpu, &kPrecision};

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

const char* const kNewCode = "(a random number, new for each report)";
ReportChoice allReports() { return {ReportChoice::kQuestion, true, true, true}; }

// The name of a setting on the left, and what is drawn during its life to the right of it. On a narrow window the name goes
// on a line of its own.
class Row {
public:
    explicit Row(const char* name) {
        const ImGuiStyle& style = ImGui::GetStyle();
        float column = 0;
        for (const char* widest : {"Repeated frames", "Hide buttons after", "Display delay (L)"}) {
            column = std::max(column, ImGui::CalcTextSize(widest).x + 2 * style.ItemSpacing.x);
        }
        const bool beside = ImGui::GetContentRegionAvail().x - column > ImGui::GetFontSize() * 11;
        const float left = ImGui::GetCursorPosX();
        if (beside) ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(name);
        if (beside) ImGui::SameLine(left + column);
        ImGui::BeginGroup();
        ImGui::PushID(name);
    }
    ~Row() {
        ImGui::PopID();
        ImGui::EndGroup();
    }
    Row(const Row&) = delete;
    Row& operator=(const Row&) = delete;
};

// The label for a slider or list in a Row: hidden, but known to the UI probe. Also sets its width.
std::string control(const char* name, float ems) {
    ImGui::SetNextItemWidth(std::min(ImGui::GetFontSize() * ems, ImGui::GetContentRegionAvail().x));
    return std::string("##") + name;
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
    const Row row(label);
    if (!combo(control(label, 24), preview.c_str())) return false;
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
    const Row row("Motion detail");
    const int rows = flowRows(settings.flow);
    int level = -1;
    for (int i = 0; i < int(kFlowPresets.size()); ++i) {
        if (rows == int(kFlowPresets[size_t(i)].rows)) level = i;
    }
    // Auto comes first.
    const int selected = settings.autoFlow ? 0 : level < 0 ? -1 : level + 1;
    const int clicked = radios(int(kFlowPresets.size()) + 1, selected,
                               [&](int i) { return std::string(i == 0 ? "Auto" : kDetailLabels[i - 1]); }, kAll);
    if (clicked >= 0 && clicked != selected) {
        settings.autoFlow = clicked == 0;
        settings.flow = settings.autoFlow ? "high" : kFlowPresets[size_t(clicked - 1)].name;
        changed = true;
    }
    if (settings.autoFlow && level >= 0) note(kGrey, format("Now: %s. Goes lower if frames keep coming late.", kDetailLabels[level]));
    if (selected < 0) ImGui::TextDisabled("Your own: %s", settings.flow.c_str());

}

void Ui::drawGpuLoad(const LiveSettings& settings) {
    if (live_.rebuilding) return note(kAmber, "Applying...");
    if (!live_.applied.rife) return note(kGrey, "Low while frame generation is off.");
    const OutputCost cost = currentCost(engine_);
    if (!cost.known) return note(kGrey, "Measuring...");
    const double free = cost.headroom99;
    const std::string amount = free >= 0 ? format("%.0f%% to spare", std::floor(100 * free))
                                         : std::string("Too slow");
    const bool lowers = settings.autoFlow && flowRows(settings.flow) > int(kFlowPresets[0].rows);   // by itself
    const bool advise = free < 0.03 && !lowers;
    if (free >= 0 || !advise) note(headroomColor(free), amount);
    if (!advise) return;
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
                 : live_.height > kPictureChoices[kDefaultPicture].size.height && !pictureGiven_
                     ? "Too slow for this GPU. Try a smaller picture size."
                     : "Too slow for this GPU. Try turning HUD protection or sharpening off.");
}

void Ui::drawOutputRate(LiveSettings& settings, bool& changed) {
    const Setting setting(kOutput);
    const Row row("Output");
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
        note(color, name + " " + screenNeeded(present_.refreshHz, fps[2]) + ".");
    } else if (high.known && high.p99 < high.budget.throughputMs * (1 - kRefuseHeadroom)) {
        note(color, name + " needs a longer display delay. Try High.");
    } else if (high.known) {
        note(color, flowRows(settings.flow) > int(kFlowPresets[0].rows) ? name + " needs a faster GPU or a lower motion detail."
                                                                       : name + " needs a faster GPU.");
    }
}

void Ui::drawPictureSize(UiActions& actions) {
    const Setting setting(kPicture);
    const Row row("Picture size");
    const PictureSize now{live_.width, live_.height};
    if (pictureGiven_) return note(kGrey, format("%ux%u, set on the command line.", now.width, now.height));
    const auto usable = [&](int i) { return sourceFills(live_.largest, size_t(i)) && screenShows(screen_, size_t(i)); };
    const int count = int(kPictureChoices.size());
    int selected = 0;
    for (int i = 0; i < count; ++i) {
        if (config_.picture == kPictureChoices[size_t(i)].value) selected = i;
    }
    const int clicked = radios(count, selected, [](int i) { return std::string(kPictureChoices[size_t(i)].label); }, usable);
    if (clicked >= 0 && clicked != selected) {
        config_.picture = kPictureChoices[size_t(clicked)].value;
        actions.configChanged = true;
    }
    for (int i = 1; i < count; ++i) {
        const PictureChoice& choice = kPictureChoices[size_t(i)];
        if (choice.size == now && i != selected) note(kGrey, format("Now: %s", choice.label));
    }
    int first = 1;   // the first that has no use here
    while (first < count && usable(first)) ++first;
    if (first == count) return;
    const std::string name = kPictureChoices[size_t(first)].label;
    if (!screenShows(screen_, size_t(first))) note(kGrey, name + " needs a larger screen.");
    else if (!live_.capturing) note(kGrey, "The video is smaller than " + name + ".");
    else if (!input_.capture.mode.empty()) note(kGrey, name + " needs a larger Mode on the Input tab.");
    else note(kGrey, name + " needs a capture card that sends it at 60 fps.");
}

void Ui::drawPrecision(LiveSettings& settings, bool& changed) {
    const Setting setting(kPrecision);
    const Row row("RIFE precision");
    int selected = 0;
    for (int i = 0; i < int(std::size(kPrecisions)); ++i) {
        if (settings.rifeBits == kPrecisions[i].value) selected = i;
    }
    const int clicked = radios(int(std::size(kPrecisions)), selected,
                               [](int i) { return std::string(kPrecisions[i].label); }, kAll);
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
    const Row row("Graphics card");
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
        note(kGrey, "The command line chose the graphics card for this run.");
    } else {
        if (saved() && now < 0) note(kAmber, "This graphics card was not found, so Auto is used.");
        if (wanted != gpus_.running) note(kAmber, "Restart to use this graphics card.");
    }
    if (changed) ImGui::SetScrollHereY(1.0f);   // the note may be new, and below the edge
}

void Ui::drawPictureTab(Engine& engine, UiActions& actions) {
    LiveSettings settings = engine.settings();
    bool changed = false;
    ImGui::SeparatorText("Smoothness");
    {
        const Setting setting(kGeneration);
        changed |= ImGui::Checkbox("RIFE frame generation (R)", &settings.rife);
    }
    const bool generating = settings.rife;
    if (!generating) note(kGrey, "Off: you see only the game's own frames. The grey settings need it.");
    ImGui::BeginDisabled(!generating);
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
        const Row row("Strength");
        int selected = -1;
        for (int i = 0; i < int(std::size(kStrengths)); ++i) {
            if (std::abs(settings.hudLooseness - kStrengths[i].value) < 0.01f) selected = i;
        }
        const int clicked = radios(int(std::size(kStrengths)), selected,
                                   [](int i) { return std::string(kStrengths[i].label); }, kAll);
        if (clicked >= 0) {
            settings.hudLooseness = kStrengths[clicked].value;
            changed = true;
        }
        ImGui::EndDisabled();
        if (selected < 0) ImGui::TextDisabled("Your own: %+.2f", double(settings.hudLooseness));
    }
    ImGui::EndDisabled();
    ImGui::SeparatorText("Sharpness");
    drawPictureSize(actions);
    {
        const Setting setting(kUpscaling);
        ImGui::BeginDisabled(!live_.enlarged);
        const Row row("Upscaling");
        int selected = 0;
        for (int i = 0; i < int(std::size(kUpscales)); ++i) {
            if (settings.upscale == kUpscales[i].value) selected = i;
        }
        const int clicked = radios(int(std::size(kUpscales)), selected,
                                   [](int i) { return std::string(kUpscales[i].label); }, kAll);
        ImGui::EndDisabled();
        if (clicked >= 0) {
            settings.upscale = kUpscales[clicked].value;
            changed = true;
        }
        if (!live_.enlarged) {
            note(kGrey, "Not needed: the window is no larger than the picture.");
        } else if (!live_.upscaleFits) {
            note(kAmber, "Not enough video memory for this screen, so it is left out.");
        } else if (settings.upscale == "none") {
            note(kGrey, "The screen enlarges the picture, which looks softer.");
        }
    }
    {
        const Setting setting(kSharpening);
        // Applied when let go, since each change is timed again.
        const Row row("Sharpening");
        ImGui::SliderFloat(control("Sharpening", 12).c_str(), sharpenEdit_ < 0 ? &settings.sharpen : &sharpenEdit_, 0.0f, 1.0f,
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
        ImGui::BeginDisabled(live_.outWidth <= live_.width && live_.applied.sharpen <= 0);   // it would look the same
        ImGui::Button("Hold to compare");
        compare_ = ImGui::IsItemActive();
        ImGui::EndDisabled();
    }
    ImGui::SeparatorText("GPU load");
    drawGpuLoad(settings);
    if (test_.openAll) ImGui::SetNextItemOpen(true);
    if (ImGui::CollapsingHeader("Advanced")) {
        ImGui::BeginDisabled(!generating);
        drawPrecision(settings, changed);
        ImGui::EndDisabled();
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
        ImGui::SeparatorText("Delay");
        constexpr int kPresets = int(std::size(kDelays)), kCustom = kPresets + 1;   // Auto comes first
        int selected = settings.autoDelay ? 0 : kCustom;
        for (int i = 0; i < kPresets && !settings.autoDelay && !customDelay_; ++i) {
            if (std::abs(settings.lookaheadMs - kDelays[i].ms) < 0.5) selected = i + 1;
        }
        int clicked = -1;
        {
            const Row row("Display delay (L)");
            clicked = radios(kPresets + 2, selected, [](int i) {
                return i == 0         ? std::string("Auto")
                       : i == kCustom ? std::string("Custom")
                                      : format("%s (%.0f ms)", kDelays[i - 1].label, kDelays[i - 1].ms);
            }, kAll);
            if (settings.autoDelay) {
                note(kGrey, engine_.delaySettled ? format("Now: %.0f ms", settings.lookaheadMs) : std::string("Measuring..."));
            }
        }
        if (clicked >= 0) {
            customDelay_ = clicked == kCustom;   // starts from the delay in use
            settings.autoDelay = clicked == 0;
            if (clicked > 0 && clicked < kCustom) settings.lookaheadMs = kDelays[clicked - 1].ms;
            engine.setSettings(settings);
            actions.configChanged = true;
        }
        if (selected == kCustom) {
            float ms = delayEdit_ > 0 ? delayEdit_ : float(settings.lookaheadMs);
            const Row row("Custom delay");
            ImGui::SliderFloat(control("Custom delay", 12).c_str(), &ms, 20, 100, "%.0f ms");
            // Applied when let go: every change makes the picture and the sound jump.
            if (ImGui::IsItemActive()) delayEdit_ = std::round(ms);
            if (ImGui::IsItemDeactivatedAfterEdit() && delayEdit_ > 0) {
                settings.lookaheadMs = std::clamp(delayEdit_, 20.0f, 100.0f);
                engine.setSettings(settings);
                actions.configChanged = true;
            }
            if (!ImGui::IsItemActive()) delayEdit_ = 0;
        }
        const OutputCost cost = currentCost(engine_);
        if (cost.known && cost.budget.latencyMs < cost.budget.throughputMs && cost.headroom99 < 0) {
            const bool longer = !settings.autoDelay && settings.lookaheadMs < kDelays[2].ms - 1;
            note(kAmber, longer ? format("Too short for this GPU. Try %s.",
                                         settings.lookaheadMs < kDelays[1].ms - 1 ? kDelays[1].label : kDelays[2].label)
                                : std::string("Too short for this GPU. Try a lower motion detail."));
        }
    }
    {
        const Setting setting(kSoftLanding);
        const bool usable = settings.rife && settings.outputMultiple == 1;
        ImGui::BeginDisabled(!usable);
        if (ImGui::Checkbox("Soft landing for dropped frames", &settings.softLanding)) {
            engine.setSettings(settings);
            actions.configChanged = true;
        }
        ImGui::EndDisabled();
        if (!usable) note(kGrey, settings.rife ? "Not used at 120 fps." : "Needs RIFE frame generation.");
    }
    note(kGrey, format(engine_.capturing ? "The picture is now %.0f ms behind, plus the capture card's and the screen's own delay."
                                         : "The picture is now %.0f ms behind the video, plus the screen's own delay.",
                       latencyShown_ + engine_.deliveryMs));
}

void Ui::drawDisplayTab(Engine* engine, bool fullscreen, UiActions& actions) {
    ImGui::SeparatorText("Window");
    if (ImGui::Button(fullscreen ? "Windowed (F11)" : "Fullscreen (F11)")) actions.toggleFullscreen = true;
#ifdef __APPLE__
    // macOS needs a window's picture about a refresh earlier.
    if (!fullscreen) note(kGrey, "Use fullscreen on a Mac: motion in a window is less smooth.");
#endif
    {
        const Setting setting(kScale);
        float percent = 100 * (scaleEdit_ > 0 ? scaleEdit_ : scale());
        const Row row("Menu size");
        ImGui::SliderFloat(control("Menu size", 12).c_str(), &percent, 75, 300, "%.0f%%", ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemActive()) {
            // Applied when let go, or the slider would move under the pointer.
            scaleEdit_ = std::round(percent / 5) * 0.05f;
        } else if (scaleEdit_ > 0) {
            config_.scale = scaleEdit_;
            scaleEdit_ = 0;
            actions.configChanged = true;
        }
        sameLineIfFits(buttonWidth("Auto"));
        if (ImGui::Button("Auto")) {
            config_.scale = 0;
            actions.configChanged = true;
        }
    }
    if (engine) drawDelay(*engine, actions);
    const DisplayAdvice advice = adviseDisplay(present_.refreshHz, pacing_.outputFps, pacing_.sync, pacing_.vrr);
    ImGui::SeparatorText("Screen");
    note(advice.smooth ? kGreen : kAmber, advice.summary);
    if (!advice.advice.empty()) note(kAmber, advice.advice);
    if (pacing_.sync == Sync::Refresh && engine_.measuredFps > 0) {
        const std::string slip = adviseSlip(present_.fittedHz, engine_.measuredFps, present_.refreshHz, offeredHz_);
        if (!slip.empty()) note(kGrey, slip);
    }
    if (test_.openAll) ImGui::SetNextItemOpen(true);
    if (!ImGui::CollapsingHeader("Advanced")) return;
    const Setting setting(kSync);
    const Row row("Sync");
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
    {
        const Setting setting(kLevel);
        const Row row("Overlay (F1)");
        static const char* const kLevels[] = {"Off", "Minimal", "Compact", "Detailed"};
        const int clicked = radios(4, config_.level, [](int i) { return std::string(kLevels[i]); }, kAll);
        if (clicked >= 0) setLevel(clicked, actions);
    }
    {
        const Setting setting(kBar);
        ImGui::BeginDisabled(config_.level != 1);
        actions.configChanged |= ImGui::Checkbox("Minimal as a bar along the edge", &config_.bar);
        ImGui::EndDisabled();
    }
    {
        const Setting setting(kCorner);
        const Row row("Corner");
        static const char* const kCorners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
        if (combo(control("Corner", 12), kCorners[config_.corner])) {
            for (int i = 0; i < 4; ++i) {
                if (ImGui::Selectable(kCorners[i], config_.corner == i)) {
                    config_.corner = i;
                    actions.configChanged = true;
                }
            }
            ImGui::EndCombo();
        }
    }
    {
        const Setting setting(kOpacity);
        const Row row("Opacity");
        ImGui::SliderFloat(control("Opacity", 12).c_str(), &config_.opacity, 0.2f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        actions.configChanged |= ImGui::IsItemDeactivatedAfterEdit();
    }
    const Setting setting(kHide);
    const Row row("Hide buttons after");
    ImGui::SliderFloat(control("Hide buttons after", 12).c_str(), &config_.autoHideSec, 1.0f, 30.0f, "%.0f s",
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
        Devices found{listCaptureDevices(), Sound::inputs(), Sound::outputs()};
        SDL_CleanupTLS();   // SDL cannot do it for a thread that is not its own
        return found;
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
        {
            const Setting setting(kDevice);
            nameCombo("Device", input.capture.device, {{"Auto", ""}}, names);
        }
        {
            const Setting setting(kMode);
            std::vector<std::string> modes;
            if (current) {
                for (const CaptureMode& mode : current->modes) modes.push_back(mode.name());
            }
            nameCombo("Mode", input.capture.mode, {{"Auto", ""}}, modes);
        }
    } else {
        ImGui::SeparatorText("Video file");
        ImGui::TextUnformatted(elide(live_.source, ImGui::GetContentRegionAvail().x).c_str());
    }
    ImGui::SeparatorText("Sound");
    if (live_.capturing) {
        const Setting setting(kSoundInput);
        nameCombo("From", input.sound.input, {{"Auto", ""}, {"None", "none"}}, devices_.inputs);
    }
    {
        const Setting setting(kSoundOutput);
        nameCombo("To", input.sound.output, {{"Auto", ""}}, devices_.outputs);
    }
    if (!sound_.problem.empty()) {
        note(kAmber, "No sound: " + sound_.problem);
        if (!sound_.page.empty() && ImGui::Button("Open the system's settings")) SDL_OpenURL(sound_.page.c_str());
    }
    else if (!sound_.playing) note(kGrey, live_.capturing ? "No sound yet" : "This file has no sound");
    {
        const Setting setting(kVolume);
        const Row row("Volume");
        float percent = input.sound.volume * 100;
        if (ImGui::SliderFloat(control("Volume", 12).c_str(), &percent, 0, 100, "%.0f%%", ImGuiSliderFlags_AlwaysClamp)) {
            input.sound.volume = percent / 100;
        }
        sameLineIfFits(toggleWidth("Mute (M)"));
        ImGui::Checkbox("Mute (M)", &input.sound.mute);
    }
    {
        const Setting setting(kOffset);
        const Row row("Audio offset");
        float offset = offsetEdit_.value_or(float(input.sound.offsetMs));
        ImGui::SliderFloat(control("Audio offset", 12).c_str(), &offset, -200, 200, "%+.0f ms", ImGuiSliderFlags_AlwaysClamp);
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

bool Ui::askingReports() const {
    if (test_.askReports) return true;
    return askReports_ && reporter_->available() && reporter_->choice().open();
}

void Ui::answerReports(const ReportChoice& choice, UiActions& actions) {
    ReportChoice answer = choice;
    answer.answered = ReportChoice::kQuestion;
    reporter_->choose(answer);
    reportEdit_ = answer;
    reportShown_ = false;
    actions.configChanged = true;
}

// The boxes, for reportEdit_. Returns whether one was clicked.
bool Ui::drawReportChoice() {
    bool changed = false;
    const auto box = [&](const char* label, bool& on, const char* what) {
        changed |= ImGui::Checkbox(label, &on);
        ImGui::Indent(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x);
        note(kGrey, what);
        ImGui::Unindent(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x);
    };
    box("Problems", reportEdit_.problems, "Crashes and errors, such as a capture card that does not open, with the settings used and "
                                          "what the app was doing.");
    box("Speed", reportEdit_.speed, "Frame rates, the graphics card's time, the delay and lost or late frames, with the settings "
                                    "used and how often the picture stopped.");
    box("My computer", reportEdit_.computer,
        "System, processor, memory, graphics card and driver, screen, and the capture card's model.");
    return changed;
}

void Ui::drawReportData(const ReportChoice& choice, float height) {
    if (const double now = hostSeconds(); now - reportMadeAt_ > 1) {
        reportMadeAt_ = now;
        Report report = makeReport_();
        if (report.problem.empty()) report.problem = "(the error's text)";
        const bool any = choice.problems || choice.speed || choice.computer;
        reportText_ = any ? reportJson(report, choice, kNewCode) : "Nothing is sent.";
    }
    drawReportText(reportText_, height);
}

void Ui::drawReportText(const std::string& text, float height) {
    ImGui::BeginChild("##data", ImVec2(0, height), ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened);
    ImGui::PushFont(mono_, kFontSize * 0.8f);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
    ImGui::EndChild();
}

void Ui::drawReportsTab(UiActions& actions) {
    if (reporter_->available()) {
        ImGui::SeparatorText("Share with Framaleon's developer");
        if (drawReportChoice()) {
            const bool shown = reportShown_;
            answerReports(reportEdit_, actions);
            reportShown_ = shown;
            reportMadeAt_ = -1e9;
        }
        ImGui::BeginDisabled(reportEdit_.problems);   // they are sent without asking
        bool ask = reporter_->asks();
        if (ImGui::Checkbox("Ask me after a crash", &ask)) {
            reporter_->setAsk(ask);
            actions.configChanged = true;
        }
        ImGui::EndDisabled();
        note(kGrey, "Never sent: gameplay, pictures, sound, file names or your name.");
        if (ImGui::Button(reportShown_ ? "Hide the data" : "Show the exact data")) reportShown_ = !reportShown_;
        sameLineIfFits(buttonWidth("Privacy"));
        if (ImGui::Button("Privacy")) SDL_OpenURL(kPrivacyUrl);
        if (reportShown_ || test_.openAll) drawReportData(test_.openAll ? allReports() : reportEdit_, ImGui::GetFontSize() * 12);
        const size_t sent = reporter_->sent();
        ImGui::BeginDisabled(sent == 0);
        if (ImGui::Button("Delete my reports")) reporter_->deleteSent();
        ImGui::EndDisabled();
        const std::string status = reporter_->status();
        note(kGrey, !status.empty() ? status : sent == 0 ? std::string("No reports sent in the last 90 days.")
                                             : format("%d sent in the last 90 days.", int(sent)));
    }
    ImGui::SeparatorText("Ask for help");
    note(kGrey, "Copies all of the above as text. Nothing is sent: paste it into an e-mail or a GitHub issue.");
    if (ImGui::Button("Copy report")) {
        SDL_SetClipboardText(reportJson(makeReport_(), allReports(), "copied").c_str());
        reportCopiedAt_ = hostSeconds();
    }
    if (hostSeconds() - reportCopiedAt_ < 3) note(kGreen, "Copied");
    drawUpdateSwitch(actions);
}

// A window in the middle, whose text scrolls on a small screen: the answers below it stay in sight.
bool Ui::beginQuestion(const char* title, int answerRows) {
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImGuiStyle& style = ImGui::GetStyle();
    const float margin = std::min(16 * scale(), 0.03f * std::min(viewport->WorkSize.x, viewport->WorkSize.y));
    const float width = std::min(ImGui::GetFontSize() * 30, viewport->WorkSize.x - 2 * margin);
    ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
                                   viewport->WorkPos.y + viewport->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0), ImVec2(width, viewport->WorkSize.y - 2 * margin));
    ImGui::SetNextWindowBgAlpha(0.96f);
    if (!ImGui::Begin(title, nullptr,
                      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
                          ImGuiWindowFlags_NoResize | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return false;
    }
    const float answers = float(answerRows) * ImGui::GetFrameHeightWithSpacing() + 2 * style.WindowPadding.y + style.ItemSpacing.y;
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, std::max(ImGui::GetFontSize() * 4,
        viewport->WorkSize.y - 2 * margin - ImGui::GetFrameHeight() - answers)));
    ImGui::BeginChild("##text", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_NavFlattened);
    return true;
}

void Ui::endQuestionText() {
    ImGui::EndChild();
    ImGui::Separator();
}

void Ui::drawReportQuestion(UiActions& actions) {
    if (!beginQuestion("Help improve Framaleon?", 2)) return;
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(reporter_->choice().answered > 0
                               ? "Reports can now say more about problems, so we ask you again. Choose what you want to share."
                               : "Choose what you want to share. You can change this at any time in the settings.");
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    if (drawReportChoice()) reportMadeAt_ = -1e9;
    ImGui::Spacing();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("Never sent: gameplay, pictures, sound, file names or your name.");
    ImGui::PopTextWrapPos();
    note(kGrey, "Reports go to the developer's own server at Cloudflare and are deleted after 90 days. You can delete "
                "yours earlier in the settings.");
    if (ImGui::Button(reportShown_ ? "Hide the data" : "Show the exact data")) reportShown_ = !reportShown_;
    sameLineIfFits(buttonWidth("Privacy"));
    if (ImGui::Button("Privacy")) SDL_OpenURL(kPrivacyUrl);
    if (reportShown_ || test_.reportData) drawReportData(test_.reportData ? allReports() : reportEdit_, ImGui::GetFontSize() * 10);
    endQuestionText();
    if (ImGui::Button("Send nothing (Esc)")) answerReports(ReportChoice{}, actions);
    // The boxes start empty: a box that is already ticked is no consent. One click still shares everything.
    const bool ticked = reportEdit_.problems || reportEdit_.speed || reportEdit_.computer;
    const char* const share = ticked ? "Share what I ticked" : "Share all three";
    sameLineIfFits(buttonWidth(share));
    if (ImGui::Button(share)) answerReports(ticked ? reportEdit_ : allReports(), actions);
    ImGui::End();
}

void Ui::answerCrash(bool send, UiActions& actions) {
    if (send && crash_) {
        reporter_->sendAgreed(*crash_);
        showMessage("Thank you");
    }
    if (crashNoMore_) reporter_->setAsk(false);
    crashNoMore_ = false;
    crash_.reset();
    reportShown_ = false;
    actions.configChanged = true;
}

void Ui::drawCrashQuestion(UiActions& actions) {
    if (!beginQuestion("Framaleon did not close normally", 4)) return;
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("Something went wrong last time. Send a report, to help fix it? It holds the error, "
                           "your settings and what the app was doing.");
    ImGui::Spacing();
    ImGui::TextUnformatted("Never sent: gameplay, pictures, sound, file names or your name.");
    ImGui::PopTextWrapPos();
    if (ImGui::Button(reportShown_ ? "Hide the data" : "Show the exact data")) reportShown_ = !reportShown_;
    sameLineIfFits(buttonWidth("Privacy"));
    if (ImGui::Button("Privacy")) SDL_OpenURL(kPrivacyUrl);
    if (reportShown_ || test_.reportData) {
        Report report = crash_ ? *crash_ : makeReport_();
        if (!crash_) report.problem = "The app did not close normally";
        drawReportText(reportJson(report, {ReportChoice::kQuestion, true, false, false}, kNewCode), ImGui::GetFontSize() * 10);
    }
    endQuestionText();
    ImGui::Checkbox("Don't ask again", &crashNoMore_);
    if (ImGui::Button("No (Esc)")) answerCrash(false, actions);
    sameLineIfFits(buttonWidth("Always send problems"));
    if (ImGui::Button("Always send problems")) {
        ReportChoice choice = reporter_->choice();
        choice.problems = true;
        answerReports(choice, actions);
        answerCrash(true, actions);
    }
    sameLineIfFits(buttonWidth("Send this report"));
    if (ImGui::Button("Send this report")) answerCrash(true, actions);
    ImGui::End();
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
    const ImVec2 size(std::min(std::max(ImGui::GetFontSize() * 31, tabs), room.x),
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
    drawUpdate(actions);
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
            if (!engine && name != "Display" && name != "Overlay" && name != "Reports") continue;
            if (name == "Reports" && !reporter_) continue;
            if (!ImGui::BeginTabItem(tab, nullptr, test_.tab == name ? ImGuiTabItemFlags_SetSelected : 0)) continue;
            ImGui::BeginChild("content", ImVec2(0, -help - footer), ImGuiChildFlags_NavFlattened);
            if (test_.scrollDown) ImGui::SetScrollY(ImGui::GetScrollMaxY());
            if (name == "Picture") drawPictureTab(*engine, actions);
            if (name == "Display") drawDisplayTab(engine, fullscreen, actions);
            if (name == "Overlay") drawOverlayTab(actions);
            if (name == "Input") drawInputTab(*engine, actions);
            if (name == "Reports") drawReportsTab(actions);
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
    const bool sure = hostSeconds() - resetAskedAt_ < 4;
    const bool reset = ImGui::Button(sure ? "Click again to reset###reset" : "Reset all settings###reset");
    if (reset && !sure) resetAskedAt_ = hostSeconds();
    if (reset && sure) {
        resetAskedAt_ = -1e9;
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
