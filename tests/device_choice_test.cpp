// SPDX-License-Identifier: GPL-3.0-or-later
// Which graphics card is chosen, on made-up lists of cards. Prints each failure.
#include "vk/device_choice.h"

#include <cstdio>

using namespace framaleon;

namespace {

int failures = 0, checks = 0;

void check(bool ok, const char* what) {
    ++checks;
    if (ok) return;
    ++failures;
    std::printf("FAILED: %s\n", what);
}

GpuCard card(const char* name, const char* uuid, GpuCard::Type type) { return {name, uuid, type, false, true, true}; }
const GpuCard kBuiltIn = card("Intel UHD 770", "a1", GpuCard::Type::BuiltIn);
const GpuCard kRtx = card("NVIDIA GeForce RTX 4070", "b1", GpuCard::Type::Separate);
const GpuCard kRtxTwin = card("NVIDIA GeForce RTX 4070", "b2", GpuCard::Type::Separate);
const GpuCard kRadeon = card("AMD Radeon RX 7800 XT", "c1", GpuCard::Type::Separate);
const GpuCard kSoftware = {"llvmpipe", "d1", GpuCard::Type::Other, true, true, true};

GpuWish given(const char* text) {
    GpuWish wish;
    wish.given = text;
    return wish;
}
GpuWish saved(const char* uuid, const char* name) {
    GpuWish wish;
    wish.uuid = uuid;
    wish.name = name;
    return wish;
}

void automatic() {
    check(chooseCard({}, {}).index == -1 && !chooseCard({}, {}).error.empty(), "no card is an error");
    check(chooseCard({kRtx}, {}).index == 0, "one card");
    check(chooseCard({kRtx}, {}).reason == "the only one that works", "one card: the reason");
    const GpuChoice separate = chooseCard({kBuiltIn, kRtx}, {});
    check(separate.index == 1 && separate.reason == "the only separate card", "a separate card before a built-in one");
    const GpuChoice first = chooseCard({kBuiltIn, kRadeon, kRtx}, {});
    check(first.index == 1 && first.reason == "the first separate card", "the first of two separate cards");
    check(chooseCard({kRtx, kRtxTwin}, {}).index == 0, "the first of two equal cards");
    check(chooseCard({kSoftware, kBuiltIn}, {}).index == 1, "a built-in card before a software driver");
    check(chooseCard({kSoftware}, {}).index == 0, "a software driver when there is nothing else");
    GpuCard hidden = kRtx, old = kRtx;
    hidden.presents = false;
    old.usable = false;
    check(chooseCard({hidden, kBuiltIn}, {}).index == 1, "a card that cannot present is passed over");
    check(chooseCard({old, kBuiltIn}, {}).index == 1, "a card that cannot run the passes is passed over");
    check(chooseCard({hidden}, {}).error.find("show its window") != std::string::npos, "no card can present: the message");
}

void commandLine() {
    const std::vector<GpuCard> cards = {kBuiltIn, kRtx, kRadeon};
    check(chooseCard(cards, given("intel")).index == 0, "--gpu with a part of the name");
    check(chooseCard(cards, given("C1")).index == 2, "--gpu with a UUID");
    check(chooseCard({card("X", "ab12", GpuCard::Type::Separate)}, given("AB-12")).index == 0, "a UUID with dashes");
    const GpuChoice none = chooseCard(cards, given("Arc"));
    check(none.index == -1 && none.error.find("Intel UHD 770") != std::string::npos, "--gpu fits nothing: lists the cards");
    const GpuChoice several = chooseCard({kRtx, kRtxTwin}, given("4070"));
    check(several.index == -1 && several.error.find("(2)") != std::string::npos, "--gpu fits two cards: an error");
    check(chooseCard({kRtx, kRtxTwin}, given("nvidia geforce rtx 4070 (2)")).index == 1, "--gpu with a label from the list");
    GpuWish both = saved("a1", "");
    both.given = "Radeon";
    check(chooseCard(cards, both).index == 2, "--gpu wins over the saved card");
    GpuCard hidden = kRtx;
    hidden.presents = false;
    check(chooseCard({kBuiltIn, hidden}, given("RTX")).index == -1, "--gpu with a card that cannot present");
    GpuWish software = given("llvmpipe");
    check(chooseCard({kRtx, kSoftware}, software).index == -1, "a software driver cannot be chosen");
    software.allowSoftware = true;
    check(chooseCard({kRtx, kSoftware}, software).index == 1, "unless it is allowed");
    GpuWish forced;
    forced.forced = 0;
    check(chooseCard(cards, forced).index == 0, "a forced position");
    forced.forced = 7;
    check(chooseCard(cards, forced).index == 1, "a forced position that does not exist");
}

void savedCard() {
    const std::vector<GpuCard> cards = {kBuiltIn, kRtx, kRtxTwin};
    check(chooseCard(cards, saved("a1", "Intel UHD 770")).index == 0, "the saved card");
    check(chooseCard(cards, saved("b2", "NVIDIA GeForce RTX 4070")).index == 2, "the UUID decides between equal names");
    check(chooseCard(cards, saved("zz", "Intel UHD 770")).index == 0, "the name when the UUID changed");
    const GpuChoice gone = chooseCard(cards, saved("c1", "AMD Radeon RX 7800 XT"));
    check(gone.index == 1 && gone.missing && gone.error.empty(), "a saved card that is gone: Auto, and it is reported");
    check(!chooseCard(cards, {}).missing, "nothing saved, nothing missing");
}

void menu() {
    const GpuMenu cards = gpuMenu({kBuiltIn, kRtx, kSoftware, kRtxTwin}, false);
    check(cards.entries.size() == 3 && cards.automatic == 1, "software drivers are not listed");
    check(cards.entries[0].label == "Intel UHD 770" && cards.entries[1].label == "NVIDIA GeForce RTX 4070 (1)" &&
              cards.entries[2].label == "NVIDIA GeForce RTX 4070 (2)" && cards.entries[2].index == 3,
          "equal names are numbered");
    check(gpuMenu({kRtx, kSoftware}, true).entries.size() == 2, "software drivers are listed when allowed");
    GpuCard hidden = kRadeon;
    hidden.presents = false;
    check(gpuMenu({kRtx, hidden}, false).entries.size() == 1, "a card that cannot present is not listed");
}

} // namespace

int main() {
    automatic();
    commandLine();
    savedCard();
    menu();
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
