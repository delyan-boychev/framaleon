// SPDX-License-Identifier: GPL-3.0-or-later
// Tells new frames from repeated ones in a capture that runs faster than its source.
// Each frame is compared with the last real frame in 8x8 cells:
//   local:  the largest mean difference over 16x16 windows, for small changes
//   global: the mean difference over the whole frame, for fades and lighting
// A frame is new when either exceeds noiseFactor times the stream's noise: the 12th smallest of the last 32 values,
// which belongs to a repeat at 30 fps or less. A compressed stream has a least noise too, because of its key frames.
// The sums are exact integers, so threads do not change the result.
#pragma once

#include "scene_cut.h"

#include <array>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace framaleon {

// Both kernels give the same sums.
enum class DetectorKernel { Auto, Scalar, Simd };
// How repeats are told from new frames. Auto: the stream is clean if one of the last ticks was an exact repeat, else
// compressed. Exact: any changed byte is a new frame. Compressed: the stream always has noise.
enum class RepeatRule { Auto, Exact, Compressed };
bool detectorKernelAvailable(DetectorKernel kernel);

class FrameChangeDetector {
public:
    static constexpr int historyTicks = 32;     // W: ticks in the noise history (about 0.5 s at 60 Hz)
    static constexpr int noiseRank = 12;        // r: the r-th smallest history value is the noise floor
    static constexpr int minHistoryTicks = 4;   // fewer ticks of history and no exact repeat: the caps (start-up)
    // Tuned on re-encoded H.264 recordings. The caps limit how large a missed change can be. They do not affect clean
    // streams.
    static constexpr double noiseFactor = 4;    // k: new iff a statistic exceeds k times its noise floor
    static constexpr double maxLocalNoise = 5;  // N_D,max, levels (k * 5 = 20: a menu panel's D is 50 or more)
    static constexpr double maxGlobalNoise = .5;   // N_M,max, levels (k * .5 = 2 levels per frame of fade)
    // The least noise of a compressed stream. Encoders skip still blocks, so most repeats look almost clean, but a repeat
    // that is a key frame differs by up to 1.2 levels overall.
    static constexpr double leastLocalNoise = 1.25, leastGlobalNoise = .3;
    // Converts the RGB cut threshold to NV12 levels.
    static constexpr double nv12CutScale = .61;

    struct Difference {
        double local = 0, global = 0;   // D and M, in levels per byte
    };

    struct Decision : Difference {
        double noiseLocal = 0, noiseGlobal = 0;   // N_D and N_M the decision used
        bool changed = false;                     // a new frame
        bool cutLevel = false;                    // global is above the plain cut threshold
        bool cut = false;                         // a scene cut (cutRule)
        CutEvidence evidence;                     // scene_cut.h, measured for new frames only
        double jump = 0;                          // M over the median M of the last cutHistory new frames
    };

    // A new frame is a scene cut when motion cannot explain its texture and its brightness distribution has changed
    // (scene_cut.h). A sudden step lowers both thresholds.
    struct CutRule {
        bool scaleFree = true;              // false: use only the plain cut threshold
        double unexplained = 0.55;          // u at least, with h
        double histogram = 0.45;            // h at least, with u (FidelityFX's own threshold)
        double jumpUnexplained = 0.39;      // u at least, at a jump
        double jumpHistogram = 0.57;        // h at least, at a jump
        double jump = 2.75;                 // M / the recent median at least
        double unexplainedAlone = 0.70;     // u at least, whatever h
        double jumpAlone = 1.0;             // M / the recent median at least, then
    };
    static constexpr int cutHistory = 8;

    // cutMean: scene-cut threshold as a mean RGB difference. threads: 1, 2, or 0 to choose by frame size.
    FrameChangeDetector(uint32_t width, uint32_t height, bool nv12, double cutMean, int threads = 0,
                        DetectorKernel kernel = DetectorKernel::Auto);
    void setRepeatRule(RepeatRule rule) { repeatRule_ = rule; }
    void setCutRule(const CutRule& rule) { cutRule_ = rule; }
    const CutRule& cutRule() const { return cutRule_; }
    ~FrameChangeDetector();
    FrameChangeDetector(const FrameChangeDetector&) = delete;
    FrameChangeDetector& operator=(const FrameChangeDetector&) = delete;

    Difference measure(const uint8_t* anchor, const uint8_t* frame);

    // Judges one tick against the noise of the previous ticks, then adds it to the history.
    Decision next(const uint8_t* anchor, const uint8_t* frame);

    // Measures a frame while it is still arriving: begin() before its first byte, arrived(n) once n bytes are in place,
    // then measure() or next() with the same buffers. The anchor must not change in between.
    void begin(const uint8_t* anchor, const uint8_t* frame);
    void arrived(size_t bytes);

private:
    // Rows are luma (or RGBA) rows first, then the NV12 chroma rows.
    void measureRows(const uint8_t* anchor, const uint8_t* frame, uint32_t first, uint32_t last);
    void measureBands(const uint8_t* anchor, const uint8_t* frame, uint32_t first, uint32_t last);
    Difference fromGrid();
    void helperLoop();

    uint32_t width_, height_;
    bool nv12_;
    double cutLevel_;
    bool simd_;                                 // the SIMD kernels (else the scalar reference)
    size_t rowBytes_;                           // bytes per row of either plane
    uint32_t rows_;                             // rows of both planes
    uint32_t columns_, bands_;                  // cells across and down
    uint32_t split_;                            // the helper thread's first band (bands_ with one thread)
    // One sum per cell. Each row has 2 spare cells, because the kernels add cells in pairs.
    std::vector<uint64_t> grid_;
    size_t gridStride_;
    const uint8_t* begunAnchor_ = nullptr;      // the pair begin() started; rows below measuredRows_ are in the grid
    const uint8_t* begunFrame_ = nullptr;
    uint32_t measuredRows_ = 0;

    // The helper thread measures the bands from split_ on.
    std::thread helper_;
    std::mutex mutex_;
    std::condition_variable wake_, finished_;
    const uint8_t* jobAnchor_ = nullptr;
    const uint8_t* jobFrame_ = nullptr;
    uint64_t posted_ = 0, completed_ = 0;       // jobs posted and finished
    bool stopping_ = false;
    std::array<double, historyTicks> localHistory_{}, globalHistory_{};
    RepeatRule repeatRule_ = RepeatRule::Auto;
    CutRule cutRule_;
    SceneCutEvidence cutEvidence_;
    std::vector<double> newFrameGlobal_;        // M of the last cutHistory new frames, oldest first
    int64_t ticks_ = 0;                         // ticks measured so far (the history is full from historyTicks on)
};

} // namespace framaleon
