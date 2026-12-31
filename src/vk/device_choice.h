// SPDX-License-Identifier: GPL-3.0-or-later
// Which graphics card to use. No Vulkan calls here, so the tests can make up their own cards.
#pragma once

#include <string>
#include <vector>

namespace framaleon {

struct GpuCard {
    enum class Type { Other, Virtual, BuiltIn, Separate };   // Auto prefers the later ones
    std::string name;
    std::string uuid;       // hex digits; empty when the driver gives none
    Type type = Type::Separate;
    bool software = false;  // a driver that runs on the CPU
    bool usable = true;     // it can run every pass
    bool presents = true;   // it can show pictures in the window
};

// Shown to the user as they are, also in a message window.
constexpr const char* kNoGraphicsCard = "No usable graphics card was found. Framaleon needs one with Vulkan 1.2.\n"
                                        "If your computer has one, install or update its driver.";

struct GpuWish {
    std::string given;            // --gpu: a UUID, a name, or a part of one
    int forced = -1;              // FRAMALEON_VK_DEVICE, for tests: a position in the list
    std::string uuid, name;       // the card saved in the settings
    bool allowSoftware = false;   // FRAMALEON_ALLOW_SOFTWARE, for tests: software drivers can be chosen too
};

struct GpuChoice {
    int index = -1;         // of the card to use; -1: none
    std::string reason;     // why this one, for the doctor
    bool missing = false;   // the saved card is not there
    std::string error;      // set when there is no card, or --gpu does not name exactly one
};

// The order is --gpu, FRAMALEON_VK_DEVICE, the saved card, and then Auto: a separate card before a built-in one, and
// the first of equal ones.
GpuChoice chooseCard(const std::vector<GpuCard>& cards, const GpuWish& wish);

// The cards a user can choose, for a list.
struct GpuMenu {
    struct Entry {
        std::string label, uuid, name;   // cards with the same name are labelled "(1)", "(2)"
        int index = -1;
    };
    std::vector<Entry> entries;
    int running = -1, automatic = -1;    // card indices
    // The entry of a saved card, by UUID and then by name, or -1.
    int find(const std::string& uuid, const std::string& name) const;
};
GpuMenu gpuMenu(const std::vector<GpuCard>& cards, bool allowSoftware);

} // namespace framaleon
