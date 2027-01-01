// SPDX-License-Identifier: GPL-3.0-or-later
// What the interface shows about a new version: at the top of the settings, and in a window of its own.
#include "live/ui.h"
#include "live/ui_widgets.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <imgui.h>
#include <imgui_internal.h>
#include <string>

namespace framaleon::live {

using namespace ui;

namespace {

void wrapped(const ImVec4& color, const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

bool nextButton(const char* label) {
    sameLineIfFits(buttonWidth(label));
    return ImGui::Button(label);
}

// The one button that most people want.
bool mainButton(const char* label) {
    ImGui::PushStyleColor(ImGuiCol_Button, rgb(0x2F6FDE));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kAccent);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, rgb(0x2559B5));
    const bool clicked = ImGui::Button(label);
    ImGui::PopStyleColor(3);
    return clicked;
}

#ifdef __APPLE__
constexpr const char* kNextStep = "Then open the file, close Framaleon and drag the new one to Applications.";
// Without a paid Apple account, every version is a new app for macOS.
constexpr const char* kRestart = "Takes a few seconds. macOS may ask for the camera again.";
#else
constexpr const char* kNextStep = "Then open the file. It replaces the old version.";
constexpr const char* kRestart = "It only takes a few seconds.";
#endif

} // namespace

void Ui::drawDownload() {
    const double now = ImGui::GetTime(), loaded = update_.loaded * update_.megabytes;
    std::deque<DownloadPoint>& points = downloadPoints_;
    // Another download, or the settings were closed for a while.
    if (!points.empty() && (loaded < points.back().megabytes || now - points.back().time > 1)) points.clear();
    if (points.empty()) downloadShown_ = loaded;
    points.push_back({now, loaded});
    while (points.size() > 2 && now - points.front().time > 3) points.pop_front();
    // The data arrives in lumps. The bar follows within about a quarter of a second.
    downloadShown_ += (loaded - downloadShown_) * (1 - std::exp(-ImGui::GetIO().DeltaTime / 0.25));
    std::string text = format("%.1f of %.1f MB", downloadShown_, update_.megabytes);
    if (const double seconds = now - points.front().time; seconds >= 0.5) {
        text += format("   %.1f MB/s", (loaded - points.front().megabytes) / seconds);
    }
    ImGui::ProgressBar(float(downloadShown_ / std::max(update_.megabytes, 1e-6)), ImVec2(-FLT_MIN, 0), text.c_str());
}

// In the overlay while playing. It is gone when the overlay is off.
void Ui::drawUpdateBadge() {
    const char* const text = update_.step == UpdateStatus::Step::Ready ? "Update ready" : "Update";
    const ImVec2 size = ImGui::CalcTextSize(text);
    const float side = ImGui::GetFontSize() * 0.4f;
    // An auto-sized overlay grows, but not past the screen.
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const bool grows = ImGui::GetCurrentWindow()->Flags & ImGuiWindowFlags_AlwaysAutoResize;
    const float right = grows ? viewport->WorkPos.x + viewport->WorkSize.x - ImGui::GetStyle().WindowPadding.x - 16 * scale()
                              : contentRight() + 0.5f;
    if (ImGui::GetCursorScreenPos().x + size.x + 2 * side > right) ImGui::NewLine();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddRectFilled(pos, ImVec2(pos.x + size.x + 2 * side, pos.y + size.y), u32(rgb(0x2F6FDE)),
                                              size.y / 2);
    ImGui::GetWindowDrawList()->AddText(ImVec2(pos.x + side, pos.y), u32(kText), text);
    ImGui::Dummy(ImVec2(size.x + 2 * side, size.y));
    ImGui::SetItemTooltip("Framaleon %s is available. Click to open the settings.", update_.version.c_str());
    if (ImGui::IsItemClicked()) settingsOpen_ = true;
    pieceContinues_ = false;
}

// Stays at the top of the settings until the new version runs.
void Ui::drawUpdate(UiActions& actions) {
    using Step = UpdateStatus::Step;
    using Way = UpdateStatus::Way;
    if (update_.step == Step::None) return;
    const bool failed = update_.step == Step::Failed;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, rgb(failed ? 0x2D2413 : 0x14233D));
    ImGui::PushStyleColor(ImGuiCol_Border, failed ? kAmber : kAccent);
    // On a very small screen it scrolls, and leaves room for the settings.
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, ImGui::GetContentRegionAvail().y * 0.5f));
    ImGui::BeginChild("##update", ImVec2(0, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY |
                          ImGuiChildFlags_NavFlattened);
    const std::string name = "Framaleon " + update_.version;
    switch (update_.step) {
    case Step::None: break;
    case Step::Available:
        wrapped(kText, name + " is available");
        wrapped(kGrey, "You have " + update_.current + ". Your settings stay as they are.");
        if (mainButton(format(update_.way == Way::Install ? "Update (%.0f MB)" : "Download (%.0f MB)", update_.megabytes).c_str())) {
            getUpdate();
        }
        if (update_.way == Way::Command && nextButton("Copy the command")) ImGui::SetClipboardText(update_.command.c_str());
        if (!update_.news.empty() && nextButton("What's new")) newsOpen_ = true;
        if (!update_.skipped && nextButton("Skip this version") && updater_) {
            updater_->skip();
            update_ = updater_->status();
            actions.configChanged = true;
        }
        if (update_.way == Way::Command) {
            wrapped(kGrey, "Then run this in a terminal. It asks for your password:");
            ImGui::PushFont(mono_, 0.0f);
            wrapped(kText, update_.command);
            ImGui::PopFont();
        }
        if (update_.way == Way::Page) wrapped(kGrey, kNextStep);
        break;
    case Step::Loading:
        wrapped(kText, "Downloading " + name);
        drawDownload();
        wrapped(kGrey, "You can keep playing.");
        if (ImGui::Button("Cancel") && updater_) updater_->cancel();
        break;
    case Step::Ready:
        wrapped(kText, name + " is ready");
        if (updater_ && updater_->atClose()) {
            wrapped(kGrey, "It is installed when you close Framaleon.");
            if (mainButton("Restart now")) actions.installUpdate = true;
            if (nextButton("Not now")) updater_->installAtClose(false);
            break;
        }
        wrapped(kGrey, kRestart);
        if (mainButton("Restart now")) actions.installUpdate = true;
        if (nextButton("When I close Framaleon") && updater_) updater_->installAtClose(true);
        break;
    case Step::Failed:
        wrapped(kText, "The update to " + update_.version + " did not work");
        wrapped(kGrey, update_.problem + " You still have " + update_.current + ", and nothing has changed.");
        if (mainButton("Try again")) getUpdate();
        if (nextButton("Download it yourself")) SDL_OpenURL(update_.link.c_str());
        break;
    }
    ImGui::EndChild();
    ImGui::PopStyleColor(2);
    ImGui::Spacing();
}

void Ui::getUpdate() {
    if (update_.way != UpdateStatus::Way::Install) SDL_OpenURL(update_.link.c_str());
    else if (updater_) updater_->load();
    if (updater_) update_ = updater_->status();
}

void Ui::drawNews() {
    if (!beginQuestion(("What's new in " + update_.version + "###news").c_str(), 1)) return;
    // Who skipped versions sees what each of them brought.
    const bool several = !update_.news.empty() && update_.news.front().version != update_.news.back().version;
    std::string version;
    for (const News& entry : update_.news) {
        if (several && entry.version != version) ImGui::SeparatorText(entry.version.c_str());
        version = entry.version;
        ImGui::Bullet();
        ImGui::SameLine();
        wrapped(kText, entry.text);
    }
    endQuestionText();
    if (mainButton(update_.way == UpdateStatus::Way::Install ? "Update" : "Download")) {
        getUpdate();
        newsOpen_ = false;
    }
    if (nextButton("Close (Esc)")) newsOpen_ = false;
    ImGui::End();
}

bool Ui::askingUpdates() const {
    return test_.askUpdates || (askUpdates_ && updater_ && updater_->available() && !updater_->asked());
}

void Ui::answerUpdates(bool check, UiActions& actions) {
    if (updater_) updater_->turn(check);
    actions.configChanged = true;
}

// In the settings.
void Ui::drawUpdateSwitch(UiActions& actions) {
    if (!updater_ || !updater_->available()) return;
    ImGui::SeparatorText("Updates");
    bool check = updater_->on();
    if (ImGui::Checkbox("Tell me about new versions", &check)) answerUpdates(check, actions);
    if (nextButton("Check now")) updater_->checkNow();
    if (const std::string last = updater_->lastCheck(); !last.empty()) wrapped(kGrey, last);
}

void Ui::drawUpdateQuestion(UiActions& actions) {
    if (!beginQuestion("Check for updates?", 1)) return;
    wrapped(kText, "Framaleon can look for a new version when it starts and every two hours, and tell you about it. It never "
                   "installs one by itself.");
    ImGui::Spacing();
    wrapped(kGrey, "For this it asks GitHub, where our downloads are. GitHub sees your internet address, as when you open a "
                   "web page. You can change this at any time in the settings.");
    endQuestionText();
    if (ImGui::Button("No (Esc)")) answerUpdates(false, actions);
    sameLineIfFits(buttonWidth("Yes, check"));
    if (mainButton("Yes, check")) answerUpdates(true, actions);
    ImGui::End();
}

} // namespace framaleon::live
