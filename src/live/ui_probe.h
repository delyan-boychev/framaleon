// SPDX-License-Identifier: GPL-3.0-or-later
// Reads back what Dear ImGui laid out, through its test-engine hooks. The demo script uses it to find widgets by label,
// the layout check to find text and controls that are cut off.
#pragma once

#include <string>
#include <vector>

namespace framaleon::live::probe {

struct Item {
    std::string window, label;   // label without its ##id part ("" for text and other unlabelled items)
    std::string fullLabel;       // the label as given, ##id part included
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

// Off by default, because the hooks cost a little per item.
void enable(bool on);
// Call before ImGui::NewFrame. `check` also records layout violations.
void beginFrame(bool check);
// Call after ImGui::Render.
void endFrame();
// The last finished frame's items.
const std::vector<Item>& items();
// Finds the centre of an item by label or ID, optionally in one window. Returns false when there is none.
bool find(const std::string& label, float& x, float& y, const std::string& window = {});
// Violations since the last call, as log lines.
std::vector<std::string> takeViolations();
// For widgets that give the hooks no label, such as combos.
void labelItem(unsigned id, const char* label);

} // namespace framaleon::live::probe
