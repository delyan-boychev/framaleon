// SPDX-License-Identifier: GPL-3.0-or-later
// Small helpers shared by the overlay (ui.cpp) and the settings window (ui_settings.cpp).
#pragma once

#include "live/ui_probe.h"
#include "rife/interpolator.h"

#include <imgui.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace framaleon::live::ui {

struct Choice {
    const char* label;
    const char* value;   // in LiveSettings and the settings file
};
constexpr Choice kUpscales[] = {{"Lanczos", "lanczos"}, {"NIS", "nis"},
#ifdef __APPLE__
                                {"MetalFX", "metalfx"},
#endif
                                {"Off", "none"}};

constexpr Choice kPrecisions[] = {{"Auto", "auto"}, {"16 bit", "16"}, {"32 bit", "32"}};   // LiveSettings::rifeBits

struct DelayPreset {
    const char* label;
    double ms;
};
constexpr DelayPreset kDelays[] = {{"Low", 30}, {"Normal", 48}, {"Smooth", 75}};

struct StrengthPreset {
    const char* label;
    float value;
};
constexpr StrengthPreset kStrengths[] = {{"Low", -1}, {"Normal", 0}, {"High", 1}};   // LiveSettings::hudLooseness

inline float nearestStrength(float value) { return value < -0.5f ? -1.0f : value > 0.5f ? 1.0f : 0.0f; }

constexpr const char* kDetailLabels[] = {"Low", "Medium", "High", "Max"};   // of rife::kFlowPresets

constexpr float kFontSize = 18.0f;   // base font size before the UI scale

inline ImVec4 rgb(unsigned hex, float alpha = 1.0f) {
    return ImVec4(float((hex >> 16) & 0xff) / 255.0f, float((hex >> 8) & 0xff) / 255.0f, float(hex & 0xff) / 255.0f,
                  alpha);
}
inline const ImVec4 kGreen = rgb(0x3FB950), kAmber = rgb(0xD29922), kRed = rgb(0xF85149), kGrey = rgb(0x8B949E);
inline const ImVec4 kAccent = rgb(0x4C8DF6), kText = rgb(0xE6EDF3);

inline ImU32 u32(const ImVec4& color, float alpha = -1) {
    ImVec4 c = color;
    if (alpha >= 0) c.w = alpha;
    return ImGui::ColorConvertFloat4ToU32(c);
}

inline int flowRows(const std::string& flow) {
    for (const auto& preset : rife::kFlowPresets) {
        if (flow == preset.name || flow == preset.oldName) return int(preset.rows);
    }
    // WxH, or a row count.
    const auto x = flow.find('x');
    return std::atoi(flow.c_str() + (x == std::string::npos ? 0 : x + 1));
}

inline std::string format(const char* fmt, ...) {
    char buffer[256];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buffer, sizeof buffer, fmt, args);
    va_end(args);
    return buffer;
}

// Cuts text to `avail` pixels with an ellipsis.
inline std::string elide(const std::string& text, float avail) {
    if (ImGui::CalcTextSize(text.c_str()).x <= avail) return text;
    const char* const ellipsis = "\u2026";
    std::string cut = text;
    while (!cut.empty()) {
        do cut.pop_back();
        while (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0x80);
        if (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0xC0) cut.pop_back();
        if (ImGui::CalcTextSize((cut + ellipsis).c_str()).x <= avail) break;
    }
    return cut + ellipsis;
}

// The right edge that items on this line may reach.
inline float contentRight() { return ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x; }

// Continues the line when an item of this width still fits.
inline void sameLineIfFits(float width) {
    const float x = ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x;
    ImGui::SameLine();
    if (x + width > contentRight() + 0.5f) ImGui::NewLine();
}

inline float buttonWidth(const char* label) {
    return ImGui::CalcTextSize(label, nullptr, true).x + 2 * ImGui::GetStyle().FramePadding.x;
}

// A combo box that also tells the UI probe its label, which ImGui's test hooks do not report.
inline bool combo(const std::string& label, const char* preview) {
    const ImGuiID id = ImGui::GetID(label.c_str());
    const float room = ImGui::CalcItemWidth() - ImGui::GetFrameHeight() - 2 * ImGui::GetStyle().FramePadding.x;
    const bool open = ImGui::BeginCombo(label.c_str(), elide(preview, room).c_str());
    probe::labelItem(id, label.c_str());
    return open;
}

// Sets the next item's width, leaving room for its label, and returns the label to give it. When there is no room the
// label goes on a line of its own.
inline std::string field(const char* label, float ems) {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float avail = ImGui::GetContentRegionAvail().x;
    const float labelWidth = ImGui::CalcTextSize(label, nullptr, true).x;
    const float wanted = ImGui::GetFontSize() * ems;
    const float room = avail - labelWidth - style.ItemInnerSpacing.x;
    if (room >= std::min(wanted, ImGui::GetFontSize() * 6)) {
        ImGui::SetNextItemWidth(std::min(wanted, room));
        return label;
    }
    ImGui::TextUnformatted(label);
    ImGui::SetNextItemWidth(std::min(wanted, avail));
    return std::string("##") + label;
}

inline ImVec4 headroomColor(double free) { return free >= 0.10 ? kGreen : free >= 0.03 ? kAmber : kRed; }

// Width of a radio button or checkbox.
inline float toggleWidth(const char* label) {
    return ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::CalcTextSize(label, nullptr, true).x;
}

} // namespace framaleon::live::ui
