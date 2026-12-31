// SPDX-License-Identifier: GPL-3.0-or-later
#include "vk/device_choice.h"

#include <algorithm>
#include <cctype>

namespace framaleon {

namespace {

bool works(const GpuCard& card) { return card.usable && card.presents; }

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return text;
}

// UUIDs may be written with dashes.
std::string digits(const std::string& uuid) {
    std::string out = lower(uuid);
    std::erase(out, '-');
    return out;
}

const char* typeName(GpuCard::Type type) {
    switch (type) {
    case GpuCard::Type::Separate: return "separate card";
    case GpuCard::Type::BuiltIn: return "built-in card";
    case GpuCard::Type::Virtual: return "virtual card";
    case GpuCard::Type::Other: break;
    }
    return "device of another kind";
}

GpuChoice chooseAuto(const std::vector<GpuCard>& cards) {
    GpuChoice choice;
    int working = 0, sameType = 0;
    for (int i = 0; i < int(cards.size()); ++i) {
        const GpuCard& card = cards[size_t(i)];
        if (!works(card)) continue;
        ++working;
        if (choice.index >= 0 && card.type == cards[size_t(choice.index)].type) ++sameType;
        if (choice.index < 0 || card.type > cards[size_t(choice.index)].type) {
            choice.index = i;
            sameType = 1;
        }
    }
    if (choice.index < 0) return choice;
    const std::string type = typeName(cards[size_t(choice.index)].type);
    choice.reason = working == 1 ? "the only one that works" : (sameType == 1 ? "the only " : "the first ") + type;
    return choice;
}

GpuChoice chooseGiven(const GpuMenu& menu, const std::string& given) {
    GpuChoice choice;
    choice.reason = "chosen with --gpu";
    std::vector<const GpuMenu::Entry*> fits;
    const std::string wanted = lower(given);
    for (const GpuMenu::Entry& entry : menu.entries) {
        if ((!entry.uuid.empty() && digits(given) == entry.uuid) || wanted == lower(entry.label)) {
            choice.index = entry.index;
            return choice;
        }
        if (lower(entry.label).find(wanted) != std::string::npos) fits.push_back(&entry);
    }
    if (fits.size() == 1) {
        choice.index = fits[0]->index;
        return choice;
    }
    choice.error = (fits.empty() ? "No graphics card fits --gpu \"" : "More than one graphics card fits --gpu \"") + given +
                   "\". The cards are:";
    for (const GpuMenu::Entry& entry : menu.entries) {
        choice.error += "\n  " + entry.label + (entry.uuid.empty() ? "" : "  " + entry.uuid);
    }
    if (menu.entries.empty()) choice.error += " none";
    return choice;
}

} // namespace

int GpuMenu::find(const std::string& uuid, const std::string& name) const {
    for (size_t i = 0; i < entries.size() && !uuid.empty(); ++i) {
        if (entries[i].uuid == uuid) return int(i);
    }
    for (size_t i = 0; i < entries.size() && !name.empty(); ++i) {
        if (entries[i].name == name) return int(i);
    }
    return -1;
}

GpuMenu gpuMenu(const std::vector<GpuCard>& cards, bool allowSoftware) {
    GpuMenu menu;
    for (int i = 0; i < int(cards.size()); ++i) {
        const GpuCard& card = cards[size_t(i)];
        if (!works(card) || (card.software && !allowSoftware)) continue;
        menu.entries.push_back({card.name, card.uuid, card.name, i});
    }
    for (GpuMenu::Entry& entry : menu.entries) {
        int same = 0, position = 0;
        for (const GpuMenu::Entry& other : menu.entries) {
            if (other.name != entry.name) continue;
            ++same;
            if (other.index <= entry.index) ++position;
        }
        if (same > 1) entry.label += " (" + std::to_string(position) + ")";
    }
    menu.automatic = chooseAuto(cards).index;
    return menu;
}

GpuChoice chooseCard(const std::vector<GpuCard>& cards, const GpuWish& wish) {
    const GpuMenu menu = gpuMenu(cards, wish.allowSoftware);
    if (!wish.given.empty()) return chooseGiven(menu, wish.given);
    if (wish.forced >= 0 && wish.forced < int(cards.size()) && works(cards[size_t(wish.forced)])) {
        return {wish.forced, "chosen with FRAMALEON_VK_DEVICE", false, {}};
    }
    const bool saved = !wish.uuid.empty() || !wish.name.empty();
    if (const int entry = menu.find(wish.uuid, wish.name); entry >= 0) {
        return {menu.entries[size_t(entry)].index, "chosen in the settings", false, {}};
    }
    GpuChoice choice = chooseAuto(cards);
    choice.missing = saved;
    if (choice.index >= 0) return choice;
    const bool any = std::any_of(cards.begin(), cards.end(), [](const GpuCard& card) { return card.usable; });
    choice.error = cards.empty() ? kNoGraphicsCard
                   : any         ? "No graphics card can both run Framaleon and show its window.\n"
                                   "Plug the screen into the graphics card that is to run it."
                                 : "The graphics card lacks something that Framaleon needs.\n"
                                   "A newer driver may help.";
    return choice;
}

} // namespace framaleon
