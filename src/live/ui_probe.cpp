// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/ui_probe.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <cfloat>
#include <cstdarg>
#include <cstdio>
#include <set>

namespace framaleon::live::probe {
namespace {

struct Pending {
    Item item;
    ImGuiID id = 0;
    std::string problem;   // empty: fits
};

bool checking = false;
std::vector<Pending> current;
std::vector<Item> finished;
std::vector<std::string> violations;
std::set<std::string> seen;   // each violation once per check frame
// Tab bars that scroll this frame. Their tabs are cut off on purpose.
std::vector<ImRect> scrollingTabBars;
// A tab registers its label before ImGui adds the item.
std::vector<std::pair<ImGuiID, std::string>> earlyLabels;

bool inScrollingTabBar(const ImRect& rect) {
    for (const ImRect& bar : scrollingTabBars) {
        if (rect.Min.y >= bar.Min.y - 2 && rect.Max.y <= bar.Max.y + 2) return true;
    }
    return false;
}

std::string stripId(const char* label) {
    if (!label) return {};
    std::string text(label);
    if (const auto hashes = text.find("##"); hashes != std::string::npos) text.resize(hashes);
    return text;
}

std::string describe(const Item& item) {
    char buffer[160];
    std::snprintf(buffer, sizeof buffer, "[%.0f,%.0f]-[%.0f,%.0f] (%.0fx%.0f)", item.x0, item.y0, item.x1, item.y1,
                  item.x1 - item.x0, item.y1 - item.y0);
    return buffer;
}

void flushPending() {
    for (const Pending& pending : current) {
        if (pending.problem.empty()) continue;
        const std::string line = "window \"" + pending.item.window + "\" item \"" +
                                 (pending.item.label.empty() ? std::string("(text)") : pending.item.label) + "\" " +
                                 describe(pending.item) + ": " + pending.problem;
        if (seen.insert(line).second) violations.push_back(line);
    }
}

} // namespace

void enable(bool on) {
    if (ImGuiContext* context = ImGui::GetCurrentContext()) context->TestEngineHookItems = on;
}

void beginFrame(bool check) {
    finished.clear();
    for (const Pending& pending : current) finished.push_back(pending.item);
    current.clear();
    checking = check;
    seen.clear();
    scrollingTabBars.clear();
    earlyLabels.clear();
}

void endFrame() {
    if (!checking) return;
    flushPending();
    ImGuiContext& g = *ImGui::GetCurrentContext();
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImRect screen(viewport->Pos, ImVec2(viewport->Pos.x + viewport->Size.x, viewport->Pos.y + viewport->Size.y));
    const auto report = [&](const ImGuiWindow* window, const char* what, const ImRect& rect, const ImRect& clip) {
        char buffer[256];
        std::snprintf(buffer, sizeof buffer, "window \"%s\" %s [%.0f,%.0f]-[%.0f,%.0f] (clip [%.0f,%.0f]-[%.0f,%.0f])",
                      window->Name, what, rect.Min.x, rect.Min.y, rect.Max.x, rect.Max.y, clip.Min.x, clip.Min.y,
                      clip.Max.x, clip.Max.y);
        if (seen.insert(buffer).second) violations.push_back(buffer);
    };
    for (ImGuiWindow* window : g.Windows) {
        if (!window->WasActive || window->Hidden || (window->Flags & ImGuiWindowFlags_Tooltip)) continue;
        // Everything a window draws must lie inside its clip rectangle. Scrolling windows may clip vertically.
        const bool scrolls = window->ScrollMax.y > 0.0f;
        const ImDrawList* list = window->DrawList;
        const float slack = 1.5f;
        for (const ImDrawCmd& cmd : list->CmdBuffer) {
            if (cmd.ElemCount == 0 || cmd.UserCallback) continue;
            const ImRect clip(cmd.ClipRect.x, cmd.ClipRect.y, cmd.ClipRect.z, cmd.ClipRect.w);
            if (inScrollingTabBar(clip)) continue;
            ImRect bounds(FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX);
            bool partly = false;
            for (unsigned i = 0; i < cmd.ElemCount; i += 3) {
                // Triangles wholly outside are not drawn.
                ImRect triangle(FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX);
                for (unsigned k = 0; k < 3; ++k) triangle.Add(list->VtxBuffer[cmd.VtxOffset + list->IdxBuffer[cmd.IdxOffset + i + k]].pos);
                if (!triangle.Overlaps(clip)) continue;
                const bool outX = triangle.Min.x < clip.Min.x - slack || triangle.Max.x > clip.Max.x + slack;
                const bool outY = !scrolls && (triangle.Min.y < clip.Min.y - slack || triangle.Max.y > clip.Max.y + slack);
                if (outX || outY) {
                    partly = true;
                    bounds.Add(triangle);
                }
            }
            if (partly) report(window, "draws across its clip edge", bounds, clip);
        }
        if (window->Flags & ImGuiWindowFlags_ChildWindow) continue;
        const ImRect rect = window->Rect();
        if (rect.Min.x < screen.Min.x - 0.5f || rect.Min.y < screen.Min.y - 0.5f || rect.Max.x > screen.Max.x + 0.5f ||
            rect.Max.y > screen.Max.y + 0.5f) {
            Item item{window->Name, "", "", rect.Min.x, rect.Min.y, rect.Max.x, rect.Max.y};
            const std::string line = "window \"" + item.window + "\" " + describe(item) + ": outside the screen";
            if (seen.insert(line).second) violations.push_back(line);
        }
    }
}

const std::vector<Item>& items() { return finished; }

bool find(const std::string& label, float& x, float& y, const std::string& window) {
    for (const Item& item : finished) {
        const auto hashes = item.fullLabel.find("##");
        const bool match = (!item.label.empty() && item.label == label) ||
                           (!item.fullLabel.empty() && item.fullLabel == label) ||
                           (hashes != std::string::npos && item.fullLabel.compare(hashes + 2, std::string::npos, label) == 0);
        // Child windows are named "Parent/...".
        const bool here = window.empty() || item.window == window || item.window.rfind(window + "/", 0) == 0;
        // Skip items that have not been laid out yet.
        if (match && here && item.x1 > item.x0 && item.y1 > item.y0) {
            x = (item.x0 + item.x1) * 0.5f;
            y = (item.y0 + item.y1) * 0.5f;
            return true;
        }
    }
    return false;
}

void labelItem(unsigned id, const char* label) {
    for (auto it = current.rbegin(); it != current.rend(); ++it) {
        if (it->id != id) continue;
        it->item.label = stripId(label);
        it->item.fullLabel = label;
        return;
    }
}

std::vector<std::string> takeViolations() {
    std::vector<std::string> taken;
    taken.swap(violations);
    return taken;
}

} // namespace framaleon::live::probe

using framaleon::live::probe::Item;

// Dear ImGui's test-engine hooks, called for every item.
void ImGuiTestEngineHook_ItemAdd(ImGuiContext* context, ImGuiID id, const ImRect& bb, const ImGuiLastItemData*) {
    using namespace framaleon::live::probe;
    ImGuiWindow* window = context->CurrentWindow;
    // An auto-sized window is hidden on its first frame.
    if (!window || window->Hidden) return;
    Pending pending;
    pending.id = id;
    pending.item = Item{window->Name, "", "", bb.Min.x, bb.Min.y, bb.Max.x, bb.Max.y};
    for (auto it = earlyLabels.begin(); it != earlyLabels.end(); ++it) {
        if (it->first != id) continue;
        pending.item.label = stripId(it->second.c_str());
        pending.item.fullLabel = it->second;
        earlyLabels.erase(it);
        break;
    }
    if (ImGuiTabBar* bar = context->CurrentTabBar; bar && bar->ScrollButtonEnabled && bar->Window == window) {
        const ImRect rect(bar->ScrollingRectMinX, bar->BarRect.Min.y, bar->ScrollingRectMaxX, bar->BarRect.Max.y);
        bool known = false;
        for (const ImRect& r : scrollingTabBars) known |= r.Min.y == rect.Min.y && r.Max.y == rect.Max.y;
        if (!known) scrollingTabBars.push_back(rect);
        if (bb.Min.y >= rect.Min.y - 2 && bb.Max.y <= rect.Max.y + 2) {
            current.push_back(std::move(pending));
            return;
        }
    }
    if (checking && !(window->Flags & ImGuiWindowFlags_Tooltip) && bb.GetHeight() > 2.0f && bb.GetWidth() > 0.0f) {
        // An item must fit its clip rectangle. Scrolling windows may clip vertically.
        const ImRect clip = window->ClipRect;
        const float slack = 0.5f;
        if (bb.Min.x < clip.Min.x - slack || bb.Max.x > clip.Max.x + slack) {
            char buffer[96];
            std::snprintf(buffer, sizeof buffer, "cut off horizontally (clip x %.0f..%.0f)", clip.Min.x, clip.Max.x);
            pending.problem = buffer;
        } else if (!window->ScrollbarY && window->ScrollMax.y <= 0.0f &&
                   (bb.Min.y < clip.Min.y - slack || bb.Max.y > clip.Max.y + slack) && clip.GetHeight() > 0.0f) {
            char buffer[96];
            std::snprintf(buffer, sizeof buffer, "cut off vertically (clip y %.0f..%.0f)", clip.Min.y, clip.Max.y);
            pending.problem = buffer;
        }
    }
    current.push_back(std::move(pending));
}

void ImGuiTestEngineHook_ItemInfo(ImGuiContext*, ImGuiID id, const char* label, ImGuiItemStatusFlags) {
    using namespace framaleon::live::probe;
    if (current.empty() || current.back().id != id) {
        if (label) earlyLabels.emplace_back(id, label);   // its item comes next (tabs)
        return;
    }
    Pending& pending = current.back();
    pending.item.label = stripId(label);
    pending.item.fullLabel = label ? label : "";
    // A label must fit its widget; ImGui cuts it off silently otherwise.
    if (checking && !pending.item.label.empty() && pending.problem.empty()) {
        // Framed widgets also need their padding.
        const ImGuiWindow* window = ImGui::GetCurrentContext()->CurrentWindow;
        const bool popup = window && (window->Flags & ImGuiWindowFlags_Popup);
        const float text = ImGui::CalcTextSize(pending.item.label.c_str()).x +
                           (popup ? 0.0f : 2 * ImGui::GetStyle().FramePadding.x);
        const float width = pending.item.x1 - pending.item.x0;
        if (text > width + 0.5f) {
            char buffer[96];
            std::snprintf(buffer, sizeof buffer, "label %.0f px wide in a %.0f px item (truncated)", text, width);
            pending.problem = buffer;
        }
    }
}

void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}

const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID) { return nullptr; }
