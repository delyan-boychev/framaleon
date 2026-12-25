// SPDX-License-Identifier: GPL-3.0-or-later
#include "scene_cut.h"
#include "simd.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace framaleon {
namespace {

// 11-tap Gaussian, as in FidelityFX's scene-change pass.
constexpr float kKernel[11] = {0.0088122291f, 0.027143577f, 0.065114059f, 0.12164907f, 0.17699835f, 0.20056541f,
                               0.17699835f,   0.12164907f,  0.065114059f, 0.027143577f, 0.0088122291f};

// Sum of absolute differences of a block of two thumbnails.
uint32_t blockSad(const uint8_t* a, size_t sa, const uint8_t* b, size_t sb, int width, int height) {
#if defined(FRAMALEON_SSE2)
    if (width % 16 == 0) {
        __m128i total = _mm_setzero_si128();
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; x += 16) {
                total = _mm_add_epi64(total,
                                      _mm_sad_epu8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + y * sa + x)),
                                                   _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + y * sb + x))));
            }
        }
        return uint32_t(_mm_cvtsi128_si32(total) + _mm_cvtsi128_si32(_mm_unpackhi_epi64(total, total)));
    }
    if (width == 8 && height % 2 == 0) {
        __m128i total = _mm_setzero_si128();
        for (int y = 0; y < height; y += 2) {
            const __m128i ra = _mm_unpacklo_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(a + y * sa)),
                                                  _mm_loadl_epi64(reinterpret_cast<const __m128i*>(a + (y + 1) * sa)));
            const __m128i rb = _mm_unpacklo_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(b + y * sb)),
                                                  _mm_loadl_epi64(reinterpret_cast<const __m128i*>(b + (y + 1) * sb)));
            total = _mm_add_epi64(total, _mm_sad_epu8(ra, rb));
        }
        return uint32_t(_mm_cvtsi128_si32(total) + _mm_cvtsi128_si32(_mm_unpackhi_epi64(total, total)));
    }
    if (width == 4 && height == 4) {
        const auto rows = [](const uint8_t* p, size_t s) {
            int32_t r[4];
            for (int y = 0; y < 4; ++y) std::memcpy(&r[y], p + y * s, 4);
            return _mm_set_epi32(r[3], r[2], r[1], r[0]);
        };
        const __m128i total = _mm_sad_epu8(rows(a, sa), rows(b, sb));
        return uint32_t(_mm_cvtsi128_si32(total) + _mm_cvtsi128_si32(_mm_unpackhi_epi64(total, total)));
    }
#elif defined(FRAMALEON_NEON)
    if (width % 16 == 0) {
        uint32x4_t total = vdupq_n_u32(0);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; x += 16) {
                total = vpadalq_u16(total, vpaddlq_u8(vabdq_u8(vld1q_u8(a + y * sa + x), vld1q_u8(b + y * sb + x))));
            }
        }
        return vaddvq_u32(total);
    }
    if (width == 8 && height <= 256) {
        uint16x8_t total = vdupq_n_u16(0);
        for (int y = 0; y < height; ++y) total = vabal_u8(total, vld1_u8(a + y * sa), vld1_u8(b + y * sb));
        return vaddlvq_u16(total);
    }
    if (width == 4 && height == 4) {
        const auto rows = [](const uint8_t* p, size_t s) {
            uint32_t r[4];
            for (int y = 0; y < 4; ++y) std::memcpy(&r[y], p + y * s, 4);
            return vreinterpretq_u8_u32(vld1q_u32(r));
        };
        return vaddlvq_u8(vabdq_u8(rows(a, sa), rows(b, sb)));
    }
#endif
    uint32_t sum = 0;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) sum += uint32_t(std::abs(int(a[y * sa + x]) - int(b[y * sb + x])));
    }
    return sum;
}

// Rounds up, like _mm_avg_epu8.
inline uint8_t average(uint8_t p, uint8_t q) { return uint8_t((p + q + 1) >> 1); }

// The same with a's block moved by half a cell to the right (hx), down (hy) or both.
uint32_t halfSad(const uint8_t* c, size_t sc, const uint8_t* a, size_t sa, int width, int height, bool hx, bool hy) {
#if defined(FRAMALEON_SSE2)
    if (width % 16 == 0) {
        __m128i total = _mm_setzero_si128();
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; x += 16) {
                const uint8_t* p = a + y * sa + x;
                const auto row = [&](const uint8_t* q) {
                    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q));
                    return hx ? _mm_avg_epu8(v, _mm_loadu_si128(reinterpret_cast<const __m128i*>(q + 1))) : v;
                };
                __m128i ref = row(p);
                if (hy) ref = _mm_avg_epu8(ref, row(p + sa));
                total = _mm_add_epi64(total,
                                      _mm_sad_epu8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(c + y * sc + x)), ref));
            }
        }
        return uint32_t(_mm_cvtsi128_si32(total) + _mm_cvtsi128_si32(_mm_unpackhi_epi64(total, total)));
    }
#elif defined(FRAMALEON_NEON)
    if (width % 16 == 0) {
        uint32x4_t total = vdupq_n_u32(0);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; x += 16) {
                const uint8_t* p = a + y * sa + x;
                const auto row = [&](const uint8_t* q) {
                    return hx ? vrhaddq_u8(vld1q_u8(q), vld1q_u8(q + 1)) : vld1q_u8(q);
                };
                uint8x16_t ref = row(p);
                if (hy) ref = vrhaddq_u8(ref, row(p + sa));
                total = vpadalq_u16(total, vpaddlq_u8(vabdq_u8(vld1q_u8(c + y * sc + x), ref)));
            }
        }
        return vaddvq_u32(total);
    }
#endif
    uint32_t sum = 0;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const uint8_t* p = a + y * sa + x;
            uint8_t ref = hx ? average(p[0], p[1]) : p[0];
            if (hy) ref = average(ref, hx ? average(p[sa], p[sa + 1]) : p[sa]);
            sum += uint32_t(std::abs(int(c[y * sc + x]) - int(ref)));
        }
    }
    return sum;
}

void halve(const std::vector<uint8_t>& in, uint32_t w, uint32_t h, std::vector<uint8_t>& out) {
    const uint32_t ow = w / 2, oh = h / 2;
    out.resize(size_t(ow) * oh);
    for (uint32_t y = 0; y < oh; ++y) {
        const uint8_t* r0 = in.data() + size_t(2 * y) * w;
        const uint8_t* r1 = r0 + w;
        for (uint32_t x = 0; x < ow; ++x) {
            out[size_t(y) * ow + x] = uint8_t((r0[2 * x] + r0[2 * x + 1] + r1[2 * x] + r1[2 * x + 1] + 2) >> 2);
        }
    }
}

double meanAbsDeviation(const std::vector<uint8_t>& t) {
    if (t.empty()) return 0;
    uint64_t sum = 0;
    for (uint8_t v : t) sum += v;
    const double mean = double(sum) / double(t.size());
    double deviation = 0;
    for (uint8_t v : t) deviation += std::abs(double(v) - mean);
    return deviation / double(t.size());
}

// Correlation of a block of c with a's block at a half-cell offset, and both standard deviations. Flat blocks give 0.
double correlation(const uint8_t* c, size_t sc, const uint8_t* a, size_t sa, int n, bool hx, bool hy, double& sdC,
                   double& sdA) {
    uint8_t buffer[32 * 32];
    const uint8_t* ref = a;
    size_t sr = sa;
    if (hx || hy) {
        for (int y = 0; y < n; ++y) {
            const uint8_t* p = a + y * sa;
            int x = 0;
#if defined(FRAMALEON_SSE2)
            for (; x + 16 <= n; x += 16) {
                const auto at = [&](size_t offset) {
                    return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + x + offset));
                };
                __m128i v = hx ? _mm_avg_epu8(at(0), at(1)) : at(0);
                if (hy) v = _mm_avg_epu8(v, hx ? _mm_avg_epu8(at(sa), at(sa + 1)) : at(sa));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(buffer + y * n + x), v);
            }
#elif defined(FRAMALEON_NEON)
            for (; x + 16 <= n; x += 16) {
                const auto row = [&](const uint8_t* q) {
                    return hx ? vrhaddq_u8(vld1q_u8(q), vld1q_u8(q + 1)) : vld1q_u8(q);
                };
                uint8x16_t v = row(p + x);
                if (hy) v = vrhaddq_u8(v, row(p + x + sa));
                vst1q_u8(buffer + y * n + x, v);
            }
#endif
            for (; x < n; ++x) {
                uint8_t v = hx ? average(p[x], p[x + 1]) : p[x];
                if (hy) v = average(v, hx ? average(p[x + sa], p[x + sa + 1]) : p[x + sa]);
                buffer[y * n + x] = v;
            }
        }
        ref = buffer;
        sr = size_t(n);
    }
    int64_t sumC = 0, sumA = 0, sumCC = 0, sumAA = 0, sumCA = 0;
#if defined(FRAMALEON_SSE2)
    if (n % 16 == 0) {
        const __m128i zero = _mm_setzero_si128();
        __m128i s1 = zero, s2 = zero, cc = zero, aa = zero, ca = zero;
        for (int y = 0; y < n; ++y) {
            const uint8_t* row = c + y * sc;
            const uint8_t* r = ref + y * sr;
            for (int x = 0; x < n; x += 16) {
                const __m128i vc = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + x));
                const __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r + x));
                s1 = _mm_add_epi64(s1, _mm_sad_epu8(vc, zero));
                s2 = _mm_add_epi64(s2, _mm_sad_epu8(va, zero));
                const __m128i cl = _mm_unpacklo_epi8(vc, zero), ch = _mm_unpackhi_epi8(vc, zero);
                const __m128i al = _mm_unpacklo_epi8(va, zero), ah = _mm_unpackhi_epi8(va, zero);
                cc = _mm_add_epi32(cc, _mm_add_epi32(_mm_madd_epi16(cl, cl), _mm_madd_epi16(ch, ch)));
                aa = _mm_add_epi32(aa, _mm_add_epi32(_mm_madd_epi16(al, al), _mm_madd_epi16(ah, ah)));
                ca = _mm_add_epi32(ca, _mm_add_epi32(_mm_madd_epi16(cl, al), _mm_madd_epi16(ch, ah)));
            }
        }
        alignas(16) uint64_t q[2];
        alignas(16) uint32_t d[4];
        _mm_store_si128(reinterpret_cast<__m128i*>(q), s1);
        sumC = int64_t(q[0] + q[1]);
        _mm_store_si128(reinterpret_cast<__m128i*>(q), s2);
        sumA = int64_t(q[0] + q[1]);
        _mm_store_si128(reinterpret_cast<__m128i*>(d), cc);
        sumCC = int64_t(d[0]) + d[1] + d[2] + d[3];
        _mm_store_si128(reinterpret_cast<__m128i*>(d), aa);
        sumAA = int64_t(d[0]) + d[1] + d[2] + d[3];
        _mm_store_si128(reinterpret_cast<__m128i*>(d), ca);
        sumCA = int64_t(d[0]) + d[1] + d[2] + d[3];
    } else
#elif defined(FRAMALEON_NEON)
    if (n % 16 == 0) {
        const uint32x4_t zero = vdupq_n_u32(0);
        uint32x4_t s1 = zero, s2 = zero, cc = zero, aa = zero, ca = zero;
        const auto products = [](uint32x4_t sum, uint8x16_t p, uint8x16_t q) {
            return vpadalq_u16(vpadalq_u16(sum, vmull_u8(vget_low_u8(p), vget_low_u8(q))), vmull_high_u8(p, q));
        };
        for (int y = 0; y < n; ++y) {
            for (int x = 0; x < n; x += 16) {
                const uint8x16_t vc = vld1q_u8(c + y * sc + x), va = vld1q_u8(ref + y * sr + x);
                s1 = vpadalq_u16(s1, vpaddlq_u8(vc));
                s2 = vpadalq_u16(s2, vpaddlq_u8(va));
                cc = products(cc, vc, vc);
                aa = products(aa, va, va);
                ca = products(ca, vc, va);
            }
        }
        sumC = int64_t(vaddlvq_u32(s1));
        sumA = int64_t(vaddlvq_u32(s2));
        sumCC = int64_t(vaddlvq_u32(cc));
        sumAA = int64_t(vaddlvq_u32(aa));
        sumCA = int64_t(vaddlvq_u32(ca));
    } else
#endif
    for (int y = 0; y < n; ++y) {
        const uint8_t* row = c + y * sc;
        const uint8_t* r = ref + y * sr;
        int32_t rc = 0, ra = 0, rcc = 0, raa = 0, rca = 0;
        for (int x = 0; x < n; ++x) {
            const int32_t vc = row[x], va = r[x];
            rc += vc;
            ra += va;
            rcc += vc * vc;
            raa += va * va;
            rca += vc * va;
        }
        sumC += rc;
        sumA += ra;
        sumCC += rcc;
        sumAA += raa;
        sumCA += rca;
    }
    const double count = double(n) * n;
    const double varC = std::max(0.0, (double(sumCC) - double(sumC) * double(sumC) / count) / count);
    const double varA = std::max(0.0, (double(sumAA) - double(sumA) * double(sumA) / count) / count);
    const double cov = (double(sumCA) - double(sumC) * double(sumA) / count) / count;
    sdC = std::sqrt(varC);
    sdA = std::sqrt(varA);
    return varC > 0 && varA > 0 ? cov / std::sqrt(varC * varA) : 0.0;
}

} // namespace

SceneCutEvidence::SceneCutEvidence(uint32_t width, uint32_t height, bool nv12)
    : width_(width), height_(height), nv12_(nv12), cell_(height >= 1620 ? 8 : 4), w4_(width / cell_),
      h4_(height / cell_), w8_(w4_ / 2), h8_(h4_ / 2), w16_(w8_ / 2), h16_(h8_ / 2), w32_(w16_ / 2), h32_(h16_ / 2) {}

uint8_t SceneCutEvidence::luma(const uint8_t* frame, uint32_t x, uint32_t y) const {
    if (nv12_) return frame[size_t(y) * width_ + x];
    const uint8_t* p = frame + (size_t(y) * width_ + x) * 4;
    return uint8_t((54 * p[0] + 183 * p[1] + 19 * p[2] + 128) >> 8);   // BT.709 weights
}

std::array<uint8_t, 64> SceneCutEvidence::fingerprint(const uint8_t* frame) const {
    std::array<uint8_t, 64> f{};
    const uint64_t pixels = uint64_t(width_) * height_;
    for (size_t i = 0; i < f.size(); ++i) {
        const uint64_t at = (pixels * (2 * i + 1)) / (2 * f.size()) + i * 7919 % 997;
        f[i] = luma(frame, uint32_t(std::min<uint64_t>(at, pixels - 1) % width_),
                    uint32_t(std::min<uint64_t>(at, pixels - 1) / width_));
    }
    return f;
}

void SceneCutEvidence::summarise(const uint8_t* frame, Summary& out) const {
    // 4x4 cells below 1620 rows, 8x8 from there.
    const uint32_t cell = cell_, shift = cell == 8 ? 6 : 4;
    std::vector<uint32_t> sums(w4_);
    out.t4.assign(size_t(w4_) * h4_, 0);
    for (uint32_t by = 0; by < h4_; ++by) {
        uint32_t x = 0;
#if defined(FRAMALEON_SSE2)
        if (nv12_) {
            const __m128i zero = _mm_setzero_si128();
            if (cell == 4) {
                const __m128i even = _mm_set_epi32(0, -1, 0, -1), odd = _mm_set_epi32(-1, 0, -1, 0);
                for (; x + 16 <= w4_ * 4; x += 16) {
                    __m128i s1 = zero, s2 = zero;
                    for (uint32_t y = by * 4; y < by * 4 + 4; ++y) {
                        const __m128i v =
                            _mm_loadu_si128(reinterpret_cast<const __m128i*>(frame + size_t(y) * width_ + x));
                        s1 = _mm_add_epi64(s1, _mm_sad_epu8(_mm_and_si128(v, even), zero));
                        s2 = _mm_add_epi64(s2, _mm_sad_epu8(_mm_and_si128(v, odd), zero));
                    }
                    sums[x / 4] = uint32_t(_mm_cvtsi128_si32(s1));
                    sums[x / 4 + 1] = uint32_t(_mm_cvtsi128_si32(s2));
                    sums[x / 4 + 2] = uint32_t(_mm_cvtsi128_si32(_mm_unpackhi_epi64(s1, s1)));
                    sums[x / 4 + 3] = uint32_t(_mm_cvtsi128_si32(_mm_unpackhi_epi64(s2, s2)));
                }
            } else {
                for (; x + 16 <= w4_ * 8; x += 16) {
                    __m128i s1 = zero;
                    for (uint32_t y = by * 8; y < by * 8 + 8; ++y) {
                        s1 = _mm_add_epi64(s1, _mm_sad_epu8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(
                                                                frame + size_t(y) * width_ + x)),
                                                            zero));
                    }
                    sums[x / 8] = uint32_t(_mm_cvtsi128_si32(s1));
                    sums[x / 8 + 1] = uint32_t(_mm_cvtsi128_si32(_mm_unpackhi_epi64(s1, s1)));
                }
            }
        }
#elif defined(FRAMALEON_NEON)
        if (nv12_) {
            for (; x + 16 <= w4_ * cell; x += 16) {
                uint16x8_t pairs = vdupq_n_u16(0);
                for (uint32_t y = by * cell; y < by * cell + cell; ++y) {
                    pairs = vpadalq_u8(pairs, vld1q_u8(frame + size_t(y) * width_ + x));
                }
                const uint32x4_t fours = vpaddlq_u16(pairs);
                if (cell == 4) vst1q_u32(&sums[x / 4], fours);
                else vst1_u32(&sums[x / 8], vmovn_u64(vpaddlq_u32(fours)));
            }
        }
#endif
        for (; x < w4_ * cell; x += cell) {
            uint32_t sum = 0;
            for (uint32_t y = by * cell; y < by * cell + cell; ++y) {
                for (uint32_t i = 0; i < cell; ++i) sum += luma(frame, x + i, y);
            }
            sums[x / cell] = sum;
        }
        for (uint32_t bx = 0; bx < w4_; ++bx) {
            out.t4[size_t(by) * w4_ + bx] = uint8_t((sums[bx] + (1u << (shift - 1))) >> shift);
        }
    }
    halve(out.t4, w4_, h4_, out.t8);
    halve(out.t8, w8_, h8_, out.t16);
    halve(out.t16, w16_, h16_, out.t32);
    // Smoothed luma histograms of a 3x3 grid of tiles, with a small floor so that no bin is empty. The floor scales
    // with the tile's size, or it would swamp small frames.
    std::array<std::array<uint32_t, bins>, tilesPerSide * tilesPerSide> counts{};
    const uint32_t tileW = w4_ / tilesPerSide, tileH = h4_ / tilesPerSide;
    for (uint32_t y = 0; y < tileH * tilesPerSide; ++y) {
        const uint8_t* row = out.t4.data() + size_t(y) * w4_;
        for (uint32_t tx = 0; tx < uint32_t(tilesPerSide); ++tx) {
            auto& tile = counts[(y / tileH) * tilesPerSide + tx];
            for (uint32_t x = tx * tileW; x < (tx + 1) * tileW; ++x) ++tile[row[x]];
        }
    }
    const float binFloor = float(tileW * tileH) / 14400.0f;   // exactly 1 at 1080p and 4K
    for (size_t t = 0; t < counts.size(); ++t) {
        double total = 0;
        // Repeat the edge bins so the kernel needs no bounds checks.
        std::array<float, bins + 10> padded;
        for (int i = 0; i < bins + 10; ++i) padded[size_t(i)] = float(counts[t][size_t(std::clamp(i - 5, 0, bins - 1))]);
        for (int i = 0; i < bins; ++i) {
            float v = binFloor;
            for (int k = 0; k < 11; ++k) v += kKernel[k] * padded[size_t(i + k)];
            out.histograms[t][size_t(i)] = v;
            out.logs[t][size_t(i)] = std::log(v);
            total += double(v);
        }
        out.totals[t] = total;
    }
    out.fingerprint = fingerprint(frame);
    out.valid = true;
}

CutEvidence SceneCutEvidence::measure(const uint8_t* anchor, const uint8_t* frame) {
    const auto started = std::chrono::steady_clock::now();
    CutEvidence evidence;
    // Too small for the tiles.
    if (w4_ < uint32_t(tilesPerSide) || h4_ < uint32_t(tilesPerSide)) return evidence;
    // The anchor is normally the last new frame, whose summary is kept.
    const auto anchorPrint = fingerprint(anchor);
    if (!anchor_.valid || anchor_.fingerprint != anchorPrint) {
        if (frame_.valid && frame_.fingerprint == anchorPrint) std::swap(anchor_, frame_);
        else summarise(anchor, anchor_);
    }
    summarise(frame, frame_);
    const Summary& a = anchor_;
    const Summary& c = frame_;

    // Match each block of the new frame in the anchor, coarse to fine.
    uint64_t best = 0, unshifted = 0, best8 = 0, unshifted8 = 0;
    double unexplained = 0, weights = 0, unexplainedChanged = 0, weightsChanged = 0, share = 0;
    double unexplained8 = 0, weights8 = 0;
    for (uint32_t by = 0; by + 1 <= h32_ / 4; ++by) {
        for (uint32_t bx = 0; bx + 1 <= w32_ / 4; ++bx) {
            int dx = 0, dy = 0;
            uint32_t least = std::numeric_limits<uint32_t>::max();
            const uint8_t* block32 = c.t32.data() + size_t(by * 4) * w32_ + bx * 4;
            for (int sy = -searchCells; sy <= searchCells; ++sy) {
                const int y = int(by * 4) + sy;
                if (y < 0 || y + 4 > int(h32_)) continue;
                for (int sx = -searchCells; sx <= searchCells; ++sx) {
                    const int x = int(bx * 4) + sx;
                    if (x < 0 || x + 4 > int(w32_)) continue;
                    const uint32_t sad = blockSad(block32, w32_, a.t32.data() + size_t(y) * w32_ + x, w32_, 4, 4);
                    // Prefer the smaller shift on ties.
                    if (sad < least || (sad == least && std::abs(sx) + std::abs(sy) < std::abs(dx) + std::abs(dy))) {
                        least = sad;
                        dx = sx;
                        dy = sy;
                    }
                }
            }
            const auto refine = [&](const std::vector<uint8_t>& ta, const std::vector<uint8_t>& tc, uint32_t w,
                                    uint32_t h, int size, uint32_t x0, uint32_t y0, int& rx, int& ry) {
                const uint8_t* block = tc.data() + size_t(y0) * w + x0;
                uint32_t low = std::numeric_limits<uint32_t>::max();
                int bestX = 2 * rx, bestY = 2 * ry;
                for (int sy = 2 * ry - 1; sy <= 2 * ry + 1; ++sy) {
                    const int y = int(y0) + sy;
                    if (y < 0 || y + size > int(h)) continue;
                    for (int sx = 2 * rx - 1; sx <= 2 * rx + 1; ++sx) {
                        const int x = int(x0) + sx;
                        if (x < 0 || x + size > int(w)) continue;
                        const uint32_t sad = blockSad(block, w, ta.data() + size_t(y) * w + x, w, size, size);
                        if (sad < low) {
                            low = sad;
                            bestX = sx;
                            bestY = sy;
                        }
                    }
                }
                rx = bestX;
                ry = bestY;
                return low;
            };
            refine(a.t16, c.t16, w16_, h16_, 8, bx * 8, by * 8, dx, dy);
            const uint32_t fine8 = refine(a.t8, c.t8, w8_, h8_, 16, bx * 16, by * 16, dx, dy);
            const int dx8 = dx, dy8 = dy;
            const uint32_t zero8 = blockSad(c.t8.data() + size_t(by * 16) * w8_ + bx * 16, w8_,
                                            a.t8.data() + size_t(by * 16) * w8_ + bx * 16, w8_, 16, 16);
            best8 += std::min(fine8, zero8);   // no shift is always a candidate
            unshifted8 += zero8;
            uint32_t fine = refine(a.t4, c.t4, w4_, h4_, 32, bx * 32, by * 32, dx, dy);
            const uint8_t* block4 = c.t4.data() + size_t(by * 32) * w4_ + bx * 32;
            int bestHx = 2 * dx, bestHy = 2 * dy;   // the best shift in half cells
            for (int oy = -1; oy <= 1; ++oy) {
                for (int ox = -1; ox <= 1; ++ox) {
                    if (!ox && !oy) continue;
                    const int hx = 2 * dx + ox, hy = 2 * dy + oy;
                    const int x = int(bx * 32) + (hx >> 1), y = int(by * 32) + (hy >> 1);
                    if (x < 0 || y < 0 || x + 32 + (hx & 1) > int(w4_) || y + 32 + (hy & 1) > int(h4_)) continue;
                    const uint32_t sad = halfSad(block4, w4_, a.t4.data() + size_t(y) * w4_ + x, w4_, 32, 32, hx & 1,
                                                 hy & 1);
                    if (sad < fine) {
                        fine = sad;
                        bestHx = hx;
                        bestHy = hy;
                    }
                }
            }
            const uint32_t zero = blockSad(block4, w4_, a.t4.data() + size_t(by * 32) * w4_ + bx * 32, w4_, 32, 32);
            if (zero <= fine) bestHx = bestHy = 0;
            best += std::min(fine, zero);
            unshifted += zero;
            // Texture that the best match leaves uncorrelated, weighted by the blocks' standard deviations.
            double sdC = 0, sdA = 0, sdC0 = 0, sdA0 = 0;
            const uint8_t* matched = a.t4.data() + size_t(int(by * 32) + (bestHy >> 1)) * w4_ + (int(bx * 32) + (bestHx >> 1));
            double rho = correlation(block4, w4_, matched, w4_, 32, bestHx & 1, bestHy & 1, sdC, sdA);
            double rho0 = rho;
            sdA0 = sdA;
            if (bestHx || bestHy) {
                rho0 = correlation(block4, w4_, a.t4.data() + size_t(by * 32) * w4_ + bx * 32, w4_, 32, false, false,
                                   sdC0, sdA0);
                if (rho0 > rho) {
                    rho = rho0;
                    sdA = sdA0;
                }
            }
            const double weight = sdC + sdA;
            const double left = 1.0 - std::clamp(rho, 0.0, 1.0);
            unexplained += weight * left;
            weights += weight;
            // The same, weighted also by how much each block changed in place.
            const double changed = (sdC + sdA0) * (1.0 - std::clamp(rho0, 0.0, 1.0));
            unexplainedChanged += changed * left;
            weightsChanged += changed;
            if (left > 0.5) share += changed;
            // The same on the 8-pixel thumbnail.
            {
                double s8C = 0, s8A = 0, s8C0 = 0, s8A0 = 0;
                const uint8_t* block8 = c.t8.data() + size_t(by * 16) * w8_ + bx * 16;
                const uint8_t* same8 = a.t8.data() + size_t(by * 16) * w8_ + bx * 16;
                double rho8 = correlation(block8, w8_, same8 + dy8 * int(w8_) + dx8, w8_, 16, false, false, s8C, s8A);
                double rho80 = rho8;
                s8A0 = s8A;
                if (dx8 || dy8) {
                    rho80 = correlation(block8, w8_, same8, w8_, 16, false, false, s8C0, s8A0);
                    rho8 = std::max(rho8, rho80);
                }
                const double changed8 = (s8C + s8A0) * (1.0 - std::clamp(rho80, 0.0, 1.0));
                unexplained8 += changed8 * (1.0 - std::clamp(rho8, 0.0, 1.0));
                weights8 += changed8;
            }
        }
    }
    evidence.motionRatio = unshifted ? double(best) / double(unshifted) : 0.0;
    evidence.motionRatio8 = unshifted8 ? double(best8) / double(unshifted8) : 0.0;
    evidence.unexplained = weights > 0 ? unexplained / weights : 0.0;
    evidence.textured = weights > 0;
    evidence.unexplainedChanged = weightsChanged > 0 ? unexplainedChanged / weightsChanged : 0.0;
    evidence.unexplainedShare = weightsChanged > 0 ? share / weightsChanged : 0.0;
    evidence.unexplainedChanged8 = weights8 > 0 ? unexplained8 / weights8 : 0.0;

    // The unshifted residual relative to the contrast.
    uint64_t residual = 0;
    for (size_t i = 0; i < a.t8.size(); ++i) residual += uint64_t(std::abs(int(a.t8[i]) - int(c.t8[i])));
    const double contrast = 0.5 * (meanAbsDeviation(a.t8) + meanAbsDeviation(c.t8));
    const double mean = double(residual) / double(std::max<size_t>(1, a.t8.size()));
    evidence.change = contrast > 0 ? mean / contrast : (mean > 0 ? 1e9 : 0.0);

    // Symmetric KL divergence of the histograms, the smallest over shifts of -1, 0 and +1 bins.
    double least = std::numeric_limits<double>::max();
    for (int shift = -1; shift <= 1; ++shift) {
        double total = 0;
        for (size_t t = 0; t < a.histograms.size(); ++t) {
            const auto& cp = c.histograms[t];
            const auto& cl = c.logs[t];
            double sumP = c.totals[t];
            if (shift > 0) sumP += 1.0 - double(cp[0]);
            if (shift < 0) sumP += 1.0 - double(cp[bins - 1]);
            const double logP = std::log(sumP), logQ = std::log(a.totals[t]);
            double divergence = 0;
            for (int i = 0; i < bins; ++i) {
                const int from = i + shift;
                const bool edge = from < 0 || from >= bins;
                const double pi = edge ? 1.0 : double(cp[size_t(from)]), lp = edge ? 0.0 : double(cl[size_t(from)]);
                divergence += (pi / sumP - double(a.histograms[t][size_t(i)]) / a.totals[t]) *
                              (lp - logP - double(a.logs[t][size_t(i)]) + logQ);
            }
            total += 1.0 - std::exp(-std::abs(divergence));
        }
        least = std::min(least, total / double(a.histograms.size()));
    }
    evidence.histogram = least;
    evidence.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return evidence;
}

} // namespace framaleon
