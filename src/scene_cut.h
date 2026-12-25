// SPDX-License-Identifier: GPL-3.0-or-later
// Evidence for a scene cut, near 0 for motion and near 1 for a new scene, whatever the brightness or frame size.
// Each block of the new frame's thumbnail is searched in the old one, coarse to fine:
//   motionRatio          residual after the best shifts / residual without a shift
//   unexplained          1 - correlation of each block with its best match, weighted by texture
//   unexplainedChanged   the same, weighted also by change, so a static HUD drops out
//   unexplainedShare     share of the changed area that stays mostly uncorrelated
//   change               unshifted residual relative to the contrast
//   histogram            divergence of 3x3-tile luma histograms, after AMD FidelityFX's scene-change test (MIT)
// The names ending in 8 are measured on 8-pixel cells.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace framaleon {

struct CutEvidence {
    double motionRatio = 0;   // r
    double motionRatio8 = 0;  // r with whole 8-pixel shifts only
    double unexplained = 0;   // u
    double unexplainedChanged = 0;   // uc
    double unexplainedChanged8 = 0;  // uc8
    double unexplainedShare = 0;     // uf
    bool textured = false;           // some block has texture (u is defined); false for a flat field or a tiny frame
    double change = 0;        // c
    double histogram = 0;     // h
    double ms = 0;            // CPU time of this measurement
};

class SceneCutEvidence {
public:
    static constexpr int tilesPerSide = 3, bins = 256;
    static constexpr int searchCells = 6;   // the coarse search, in 32-pixel cells each way

    SceneCutEvidence(uint32_t width, uint32_t height, bool nv12);

    CutEvidence measure(const uint8_t* anchor, const uint8_t* frame);

    // One frame's reduction. Public for the tests.
    struct Summary {
        std::vector<uint8_t> t4, t8, t16, t32;                 // luma cell means, row by row
        // Per tile: the smoothed histogram, its logarithms and its total.
        std::array<std::array<float, bins>, tilesPerSide * tilesPerSide> histograms, logs;
        std::array<double, tilesPerSide * tilesPerSide> totals{};
        std::array<uint8_t, 64> fingerprint{};                 // sampled bytes of the frame, to recognise it
        bool valid = false;
    };
    void summarise(const uint8_t* frame, Summary& out) const;
    uint32_t w8() const { return w8_; }
    uint32_t h8() const { return h8_; }

private:
    uint8_t luma(const uint8_t* frame, uint32_t x, uint32_t y) const;
    std::array<uint8_t, 64> fingerprint(const uint8_t* frame) const;

    uint32_t width_, height_;
    bool nv12_;
    uint32_t cell_;                 // the base thumbnail's cell: 4 pixels, 8 from 1620 rows (4K)
    uint32_t w4_, h4_, w8_, h8_, w16_, h16_, w32_, h32_;
    Summary anchor_, frame_;
};

} // namespace framaleon
