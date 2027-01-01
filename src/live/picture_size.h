// SPDX-License-Identifier: GPL-3.0-or-later
// The "Picture size" setting: how large the frames are that RIFE makes.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace framaleon::live {

struct PictureSize {
    uint32_t width = 0, height = 0;   // 0: not known
    bool known() const { return width && height; }
    bool holds(const PictureSize& other) const { return width >= other.width && height >= other.height; }
    bool operator==(const PictureSize&) const = default;
};

struct PictureChoice {
    const char* value;   // in the settings file
    const char* label;
    PictureSize size;    // the largest it allows
};
inline constexpr std::array<PictureChoice, 5> kPictureChoices{{{"auto", "Auto", {3840, 2160}},
                                                              {"720", "720p", {1280, 720}},
                                                              {"1080", "1080p", {1920, 1080}},
                                                              {"1440", "1440p", {2560, 1440}},
                                                              {"2160", "4K", {3840, 2160}}}};
inline constexpr size_t kDefaultPicture = 2;
const PictureChoice& pictureChoice(const std::string& value);   // the default when there is no such choice

std::string pictureOption(const std::string& name);   // the value of "auto", "1440p", "4k", ..., or ""

// Whether a choice has a use: one size below it would lose detail of the source, and the screen can show it. The screen
// limits only sizes above the default. A size that is not known allows everything.
bool sourceFills(const PictureSize& source, size_t choice);
bool screenShows(const PictureSize& screen, size_t choice);

// The largest size up to the choice that the source fills and the screen shows.
PictureSize usedPictureSize(const PictureChoice& choice, const PictureSize& source, const PictureSize& screen);

} // namespace framaleon::live
