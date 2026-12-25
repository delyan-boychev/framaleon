// SPDX-License-Identifier: GPL-3.0-or-later
#include "frame_change.h"
#include "simd.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <stdexcept>

namespace framaleon {
namespace {

constexpr uint32_t cell = 8;   // cell width and height, pixels

// Adds the absolute differences of each 8-byte group to sums[group]. A shorter last group goes to the last cell.
void addByteRow(const uint8_t* a, const uint8_t* b, uint32_t bytes, uint64_t* sums, bool simd) {
    uint32_t x = 0;
#if defined(FRAMALEON_SSE2)
    if (simd) {
        for (; x + 16 <= bytes; x += 16) {
            const auto sad = _mm_sad_epu8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + x)),
                                          _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + x)));
            auto* pair = reinterpret_cast<__m128i*>(sums + x / cell);
            _mm_storeu_si128(pair, _mm_add_epi64(_mm_loadu_si128(pair), sad));
        }
    }
#elif defined(FRAMALEON_NEON)
    if (simd) {
        for (; x + 16 <= bytes; x += 16) {
            const uint8x16_t difference = vabdq_u8(vld1q_u8(a + x), vld1q_u8(b + x));
            uint64_t* pair = sums + x / cell;
            vst1q_u64(pair, vpadalq_u32(vld1q_u64(pair), vpaddlq_u16(vpaddlq_u8(difference))));
        }
    }
#else
    (void)simd;
#endif
    for (; x < bytes; ++x) sums[x / cell] += uint64_t(std::abs(int(a[x]) - int(b[x])));
}

// The same for RGBA rows, 8 pixels per group. Alpha is ignored.
void addRgbaRow(const uint8_t* a, const uint8_t* b, uint32_t pixels, uint64_t* sums, bool simd) {
    uint32_t x = 0;
#if defined(FRAMALEON_SSE2)
    if (simd) {
        const auto rgb = _mm_set1_epi32(0x00ffffff);   // bytes R, G, B, A of a little-endian pixel: alpha zeroed
        const auto sad = [&](size_t at) {
            return _mm_sad_epu8(_mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + at)), rgb),
                                _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(b + at)), rgb));
        };
        for (; x + cell <= pixels; x += cell) {
            const auto lanes = _mm_add_epi64(sad(4 * size_t(x)), sad(4 * size_t(x) + 16));   // 2 lanes of 4 pixels
            sums[x / cell] += uint32_t(_mm_cvtsi128_si32(_mm_add_epi64(lanes, _mm_unpackhi_epi64(lanes, lanes))));
        }
    }
#elif defined(FRAMALEON_NEON)
    if (simd) {
        const uint8x16_t rgb = vreinterpretq_u8_u32(vdupq_n_u32(0x00ffffff));   // alpha zeroed
        const auto difference = [&](size_t at) { return vandq_u8(vabdq_u8(vld1q_u8(a + at), vld1q_u8(b + at)), rgb); };
        for (; x + cell <= pixels; x += cell) {
            const size_t at = 4 * size_t(x);
            sums[x / cell] += vaddlvq_u16(vpadalq_u8(vpaddlq_u8(difference(at)), difference(at + 16)));
        }
    }
#else
    (void)simd;
#endif
    for (; x < pixels; ++x) {
        for (size_t c = 0; c < 3; ++c) sums[x / cell] += uint64_t(std::abs(int(a[4 * x + c]) - int(b[4 * x + c])));
    }
}

} // namespace

bool detectorKernelAvailable(DetectorKernel kernel) {
#if defined(FRAMALEON_SSE2) || defined(FRAMALEON_NEON)
    (void)kernel;
    return true;
#else
    return kernel != DetectorKernel::Simd;
#endif
}

FrameChangeDetector::FrameChangeDetector(uint32_t width, uint32_t height, bool nv12, double cutMean, int threads,
                                         DetectorKernel kernel)
    : width_(width), height_(height), nv12_(nv12), cutLevel_(nv12 ? cutMean * nv12CutScale : cutMean),
      simd_(kernel != DetectorKernel::Scalar && detectorKernelAvailable(DetectorKernel::Simd)),
      // Every row is measured, so on a clean stream any changed byte counts.
      rowBytes_(size_t(width) * (nv12 ? 1 : 4)), rows_(nv12 ? height + height / 2 : height),
      columns_((width + cell - 1) / cell), bands_((height + cell - 1) / cell), cutEvidence_(width, height, nv12) {
    if (!detectorKernelAvailable(kernel)) throw std::runtime_error("Frame detector kernel not available");
    gridStride_ = columns_ + 2;
    grid_.assign(bands_ * gridStride_, 0);
    // The pass is bound by memory bandwidth; a second thread helps from 1440p up.
    if (threads == 0) threads = height >= 1440 ? 2 : 1;
    split_ = threads >= 2 && bands_ >= 4 ? bands_ / 2 : bands_;
    if (split_ < bands_) helper_ = std::thread([this] { helperLoop(); });
}

FrameChangeDetector::~FrameChangeDetector() {
    if (!helper_.joinable()) return;
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_one();
    helper_.join();
}

void FrameChangeDetector::helperLoop() {
    uint64_t seen = 0;
    for (;;) {
        const uint8_t* anchor;
        const uint8_t* frame;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return stopping_ || posted_ != seen; });
            if (stopping_) return;
            seen = posted_;
            anchor = jobAnchor_;
            frame = jobFrame_;
        }
        measureBands(anchor, frame, split_, bands_);
        {
            std::lock_guard lock(mutex_);
            completed_ = seen;
        }
        finished_.notify_one();
    }
}

void FrameChangeDetector::measureRows(const uint8_t* anchor, const uint8_t* frame, uint32_t first, uint32_t last) {
    for (uint32_t row = first; row < last; ++row) {
        // A band is 8 luma rows or 4 chroma rows.
        const bool chroma = row >= height_;
        const uint32_t band = chroma ? (row - height_) / (cell / 2) : row / cell;
        const size_t at = size_t(row) * rowBytes_;   // the chroma plane follows the luma plane
        uint64_t* sums = grid_.data() + band * gridStride_;
        if (nv12_) addByteRow(anchor + at, frame + at, width_, sums, simd_);
        else addRgbaRow(anchor + at, frame + at, width_, sums, simd_);
    }
}

void FrameChangeDetector::measureBands(const uint8_t* anchor, const uint8_t* frame, uint32_t first, uint32_t last) {
    std::fill(grid_.begin() + first * gridStride_, grid_.begin() + last * gridStride_, 0);
    measureRows(anchor, frame, first * cell, std::min(height_, last * cell));
    if (nv12_) {
        const uint32_t chromaRows = height_ / 2;
        measureRows(anchor, frame, height_ + std::min(chromaRows, first * cell / 2),
                    height_ + std::min(chromaRows, last * cell / 2));
    }
}

void FrameChangeDetector::begin(const uint8_t* anchor, const uint8_t* frame) {
    std::fill(grid_.begin(), grid_.end(), 0);
    begunAnchor_ = anchor;
    begunFrame_ = frame;
    measuredRows_ = 0;
}

void FrameChangeDetector::arrived(size_t bytes) {
    if (!begunFrame_) return;
    const uint32_t complete = uint32_t(std::min<size_t>(rows_, bytes / rowBytes_));
    if (complete <= measuredRows_) return;
    measureRows(begunAnchor_, begunFrame_, measuredRows_, complete);
    measuredRows_ = complete;
}

FrameChangeDetector::Difference FrameChangeDetector::fromGrid() {
    // Windows of 2x2 cells whose lower row is band b.
    std::vector<uint32_t> bytes(columns_), previousBytes(columns_);
    const uint64_t* previousSums = nullptr;
    const auto largestWindow = [&](const uint64_t* sums, bool upper) {
        const auto column = [&](uint32_t j, uint64_t& sum, uint64_t& count) {
            sum += sums[j] + (upper ? previousSums[j] : 0);
            count += bytes[j] + (upper ? previousBytes[j] : 0);
        };
        const uint32_t windows = std::max(columns_, 2u) - 1;
        uint64_t largestSum = 0, interiorBytes = 0, lastSum = 0, lastBytes = 0;
        for (uint32_t j = 0; j < windows; ++j) {
            uint64_t sum = 0, count = 0;
            column(j, sum, count);
            if (j + 1 < columns_) column(j + 1, sum, count);
            if (j + 1 < windows) {
                largestSum = std::max(largestSum, sum);
                interiorBytes = count;
            } else {
                lastSum = sum;
                lastBytes = count;
            }
        }
        double largest = double(lastSum) / double(lastBytes);
        if (interiorBytes) largest = std::max(largest, double(largestSum) / double(interiorBytes));
        return largest;
    };
    double local = 0;
    uint64_t total = 0, totalBytes = 0;
    for (uint32_t band = 0; band < bands_; ++band) {
        const uint64_t* sums = grid_.data() + band * gridStride_;
        const uint32_t rows = std::min(height_, (band + 1) * cell) - band * cell;
        const uint32_t chromaRows = nv12_ ? std::min(height_ / 2, (band + 1) * cell / 2) - band * cell / 2 : 0;
        for (uint32_t j = 0; j < columns_; ++j) {
            const uint32_t pixels = std::min(cell, width_ - j * cell);
            bytes[j] = nv12_ ? pixels * (rows + chromaRows) : 3 * pixels * rows;
            total += sums[j];
            totalBytes += bytes[j];
        }
        if (band > 0 || bands_ == 1) local = std::max(local, largestWindow(sums, band > 0));
        previousSums = sums;
        bytes.swap(previousBytes);
    }
    return {local, double(total) / double(totalBytes)};
}

FrameChangeDetector::Difference FrameChangeDetector::measure(const uint8_t* anchor, const uint8_t* frame) {
    if (anchor == begunAnchor_ && frame == begunFrame_ && measuredRows_ > 0) {
        measureRows(anchor, frame, measuredRows_, rows_);
    } else {
        if (split_ < bands_) {
            {
                std::lock_guard lock(mutex_);
                jobAnchor_ = anchor;
                jobFrame_ = frame;
                ++posted_;
            }
            wake_.notify_one();
        }
        measureBands(anchor, frame, 0, split_);
        if (split_ < bands_) {
            std::unique_lock lock(mutex_);
            finished_.wait(lock, [&] { return completed_ == posted_; });
        }
    }
    begunAnchor_ = begunFrame_ = nullptr;
    measuredRows_ = 0;
    return fromGrid();
}

FrameChangeDetector::Decision FrameChangeDetector::next(const uint8_t* anchor, const uint8_t* frame) {
    Decision decision;
    static_cast<Difference&>(decision) = measure(anchor, frame);
    const int history = int(std::min<int64_t>(ticks_, historyTicks));
    // An exact repeat never happens on noisy input, so one in the history means the stream is clean.
    const bool compressed = repeatRule_ == RepeatRule::Compressed;
    const bool exactRepeat = !compressed && std::any_of(localHistory_.begin(), localHistory_.begin() + history,
                                         [](double local) { return local == 0; });
    if (repeatRule_ == RepeatRule::Exact) {
        // No noise.
    } else if (history < minHistoryTicks && !exactRepeat) {
        // Too little history to measure noise: assume the largest noise allowed.
        decision.noiseLocal = maxLocalNoise;
        decision.noiseGlobal = maxGlobalNoise;
    } else {
        // The noise floor comes from earlier ticks only.
        const int rank = (noiseRank * history + historyTicks - 1) / historyTicks;   // ceil(12 / 32 * history)
        const auto floor = [&](std::array<double, historyTicks> values, double cap) {
            std::nth_element(values.begin(), values.begin() + (rank - 1), values.begin() + history);
            return std::min(values[size_t(rank - 1)], cap);
        };
        decision.noiseLocal = floor(localHistory_, maxLocalNoise);
        decision.noiseGlobal = floor(globalHistory_, maxGlobalNoise);
        if (!exactRepeat) {
            decision.noiseLocal = std::max(decision.noiseLocal, leastLocalNoise);
            decision.noiseGlobal = std::max(decision.noiseGlobal, leastGlobalNoise);
        }
    }
    // Strictly greater: on a clean stream the floor is 0 and any changed byte is a new frame.
    decision.changed = decision.local > noiseFactor * decision.noiseLocal ||
                       decision.global > noiseFactor * decision.noiseGlobal;
    decision.cutLevel = decision.global >= cutLevel_;
    if (decision.changed) {
        decision.evidence = cutEvidence_.measure(anchor, frame);
        if (newFrameGlobal_.empty()) {
            decision.jump = 1.0;   // no history: no step seen
        } else {
            std::vector<double> recent = newFrameGlobal_;
            std::nth_element(recent.begin(), recent.begin() + recent.size() / 2, recent.end());
            const double median = recent[recent.size() / 2];
            decision.jump = median > 0 ? decision.global / median : std::numeric_limits<double>::infinity();
        }
        const CutRule& rule = cutRule_;
        const CutEvidence& e = decision.evidence;
        if (!rule.scaleFree) {
            decision.cut = decision.cutLevel;
        } else if (!e.textured) {
            decision.cut = e.histogram >= rule.jumpHistogram && decision.jump >= rule.jump;
        } else {
            decision.cut = (e.unexplained >= rule.unexplained && e.histogram >= rule.histogram) ||
                           (e.unexplained >= rule.jumpUnexplained && e.histogram >= rule.jumpHistogram &&
                            decision.jump >= rule.jump) ||
                           (e.unexplained >= rule.unexplainedAlone && decision.jump >= rule.jumpAlone);
        }
        newFrameGlobal_.push_back(decision.global);
        if (newFrameGlobal_.size() > size_t(cutHistory)) newFrameGlobal_.erase(newFrameGlobal_.begin());
    }
    localHistory_[size_t(ticks_ % historyTicks)] = decision.local;
    globalHistory_[size_t(ticks_ % historyTicks)] = decision.global;
    ++ticks_;
    return decision;
}

} // namespace framaleon
