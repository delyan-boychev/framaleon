// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/picture_size.h"

#include <algorithm>
#include <cctype>
#include <string_view>

namespace framaleon::live {

const PictureChoice& pictureChoice(const std::string& value) {
    const auto found = std::find_if(kPictureChoices.begin(), kPictureChoices.end(),
                                    [&](const PictureChoice& choice) { return value == choice.value; });
    return found == kPictureChoices.end() ? kPictureChoices[kDefaultPicture] : *found;
}

std::string pictureOption(const std::string& name) {
    const auto same = [](char a, char b) { return std::tolower(uint8_t(a)) == std::tolower(uint8_t(b)); };
    for (const PictureChoice& choice : kPictureChoices) {
        if (std::ranges::equal(name, std::string_view(choice.label), same)) return choice.value;
    }
    return "";
}

bool sourceFills(const PictureSize& source, size_t choice) {
    return choice <= 1 || !source.known() || !kPictureChoices[choice - 1].size.holds(source);
}

bool screenShows(const PictureSize& screen, size_t choice) {
    return choice <= kDefaultPicture || !screen.known() || screen.holds(kPictureChoices[choice].size);
}

PictureSize usedPictureSize(const PictureChoice& choice, const PictureSize& source, const PictureSize& screen) {
    PictureSize used = kPictureChoices[1].size;
    for (size_t i = 2; i < kPictureChoices.size(); ++i) {
        const PictureSize& size = kPictureChoices[i].size;
        if (choice.size.holds(size) && sourceFills(source, i) && screenShows(screen, i)) used = size;
    }
    return used;
}

} // namespace framaleon::live
