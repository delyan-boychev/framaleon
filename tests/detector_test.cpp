// SPDX-License-Identifier: GPL-3.0-or-later
// The repeat detector against a simple reference, on random frames and on the RGBA frames given:
//   framaleon-detector-test [RGBA_FILE WIDTH HEIGHT]...
// Every kernel and thread count must give exactly the same numbers, also with frames that arrive in pieces.
#include "frame_change.h"
#include "scene_cut_scalar.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <vector>

using namespace framaleon;
using Frame = std::vector<uint8_t>;

namespace {

struct Format {
    uint32_t width, height;
    bool nv12;
    size_t bytes() const { return nv12 ? size_t(width) * height * 3 / 2 : size_t(width) * height * 4; }
};

// The largest mean difference of any 2x2 block of 8x8 cells, and the mean over all bytes. Alpha is not measured.
FrameChangeDetector::Difference reference(const Format& f, const Frame& a, const Frame& b) {
    const uint32_t columns = (f.width + 7) / 8, bands = (f.height + 7) / 8;
    std::vector<uint64_t> sum(size_t(columns) * bands), count(size_t(columns) * bands);
    const auto add = [&](size_t at, uint32_t band, uint32_t column) {
        sum[size_t(band) * columns + column] += uint64_t(std::abs(int(a[at]) - int(b[at])));
        ++count[size_t(band) * columns + column];
    };
    for (uint32_t y = 0; y < f.height; ++y) {
        for (uint32_t x = 0; x < f.width; ++x) {
            if (f.nv12) add(size_t(y) * f.width + x, y / 8, x / 8);
            else for (size_t c = 0; c < 3; ++c) add((size_t(y) * f.width + x) * 4 + c, y / 8, x / 8);
        }
    }
    if (f.nv12) {
        for (uint32_t y = 0; y < f.height / 2; ++y) {
            for (uint32_t x = 0; x < f.width; ++x) add(size_t(f.width) * f.height + size_t(y) * f.width + x, y / 4, x / 8);
        }
    }
    double local = 0;
    uint64_t total = 0, totalCount = 0;
    for (size_t i = 0; i < sum.size(); ++i) {
        total += sum[i];
        totalCount += count[i];
    }
    const uint32_t windowRows = bands == 1 ? 1 : bands - 1, windowColumns = columns == 1 ? 1 : columns - 1;
    for (uint32_t wy = 0; wy < windowRows; ++wy) {
        for (uint32_t wx = 0; wx < windowColumns; ++wx) {
            uint64_t s = 0, n = 0;
            for (uint32_t band = wy; band < std::min(bands, wy + 2); ++band) {
                for (uint32_t column = wx; column < std::min(columns, wx + 2); ++column) {
                    s += sum[size_t(band) * columns + column];
                    n += count[size_t(band) * columns + column];
                }
            }
            local = std::max(local, double(s) / double(n));
        }
    }
    return {local, double(total) / double(totalCount)};
}

// The rule in frame_change.h, with the noise floor found by sorting.
struct ReferenceDecider {
    std::vector<double> locals, globals;
    double cut;
    FrameChangeDetector::Decision next(FrameChangeDetector::Difference d) {
        using F = FrameChangeDetector;
        FrameChangeDetector::Decision out;
        static_cast<FrameChangeDetector::Difference&>(out) = d;
        const size_t h = std::min<size_t>(locals.size(), F::historyTicks);
        std::vector<double> l(locals.end() - long(h), locals.end()), g(globals.end() - long(h), globals.end());
        const bool exact = std::find(l.begin(), l.end(), 0.0) != l.end();
        if (h < size_t(F::minHistoryTicks) && !exact) {
            out.noiseLocal = F::maxLocalNoise;
            out.noiseGlobal = F::maxGlobalNoise;
        } else {
            const size_t rank = (F::noiseRank * h + F::historyTicks - 1) / F::historyTicks;
            std::sort(l.begin(), l.end());
            std::sort(g.begin(), g.end());
            out.noiseLocal = std::min(l[rank - 1], F::maxLocalNoise);
            out.noiseGlobal = std::min(g[rank - 1], F::maxGlobalNoise);
            if (!exact) {
                out.noiseLocal = std::max(out.noiseLocal, F::leastLocalNoise);
                out.noiseGlobal = std::max(out.noiseGlobal, F::leastGlobalNoise);
            }
        }
        out.changed = d.local > F::noiseFactor * out.noiseLocal || d.global > F::noiseFactor * out.noiseGlobal;
        out.cut = d.global >= cut;
        locals.push_back(d.local);
        globals.push_back(d.global);
        return out;
    }
};

int failures = 0, checks = 0;

bool same(double a, double b) { return std::memcmp(&a, &b, sizeof a) == 0; }

void expect(bool ok, const std::string& what) {
    ++checks;
    if (!ok && ++failures <= 20) std::fprintf(stderr, "MISMATCH: %s\n", what.c_str());
}

std::string describe(const Format& f, const std::string& variant) {
    return std::to_string(f.width) + "x" + std::to_string(f.height) + (f.nv12 ? " nv12 " : " rgba ") + variant;
}

// The detector's variants: kernel x threads, measured whole or in pieces.
struct Variant {
    DetectorKernel kernel;
    int threads;
    bool pieces;
    std::string name() const {
        return std::string(kernel == DetectorKernel::Scalar ? "scalar" : "simd") + " t" + std::to_string(threads) +
               (pieces ? " pieces" : " whole");
    }
};

std::vector<Variant> variants() {
    std::vector<Variant> out;
    for (DetectorKernel kernel : {DetectorKernel::Simd, DetectorKernel::Scalar}) {
        if (!detectorKernelAvailable(kernel)) continue;
        for (int threads : {1, 2}) {
            for (bool pieces : {false, true}) out.push_back({kernel, threads, pieces});
        }
    }
    return out;
}

// Feeds a frame in random pieces (from 1 byte to a few rows, some boundaries inside rows), as a pipe delivers it.
FrameChangeDetector::Difference measurePieces(FrameChangeDetector& detector, const Frame& anchor, const Frame& frame,
                                              std::mt19937& rng) {
    detector.begin(anchor.data(), frame.data());
    size_t at = 0;
    std::uniform_int_distribution<size_t> piece(1, std::max<size_t>(1, frame.size() / 7));
    while (at < frame.size()) {
        at = std::min(frame.size(), at + piece(rng));
        if (rng() % 4) detector.arrived(at);   // not after every piece
    }
    return detector.measure(anchor.data(), frame.data());
}

void checkPair(const Format& f, const Frame& a, const Frame& b, std::mt19937& rng, const std::string& label) {
    const auto want = reference(f, a, b);
    for (const Variant& v : variants()) {
        FrameChangeDetector detector(f.width, f.height, f.nv12, 35, v.threads, v.kernel);
        const auto got = v.pieces ? measurePieces(detector, a, b, rng) : detector.measure(a.data(), b.data());
        expect(same(got.local, want.local) && same(got.global, want.global),
               describe(f, v.name()) + " " + label + ": D " + std::to_string(got.local) + " vs " +
                   std::to_string(want.local) + ", M " + std::to_string(got.global) + " vs " +
                   std::to_string(want.global));
    }
}

// A sequence of ticks: every variant's decisions against the reference's, the anchor following the decisions.
void checkSequence(const Format& f, const std::vector<Frame>& ticks, std::mt19937& rng, const std::string& label) {
    for (const Variant& v : variants()) {
        FrameChangeDetector detector(f.width, f.height, f.nv12, 35, v.threads, v.kernel);
        ReferenceDecider decider{{}, {}, f.nv12 ? 35 * FrameChangeDetector::nv12CutScale : 35};
        size_t anchor = 0, wantAnchor = 0;
        int changed = 0;
        for (size_t t = 1; t < ticks.size(); ++t) {
            FrameChangeDetector::Decision got;
            if (v.pieces) {
                measurePieces(detector, ticks[anchor], ticks[t], rng);   // a measure() of the pair, then...
                detector.begin(ticks[anchor].data(), ticks[t].data());
                detector.arrived(ticks[t].size() / 2);                   // ...next() on a half-arrived frame
                got = detector.next(ticks[anchor].data(), ticks[t].data());
            } else {
                got = detector.next(ticks[anchor].data(), ticks[t].data());
            }
            const auto want = decider.next(reference(f, ticks[wantAnchor], ticks[t]));
            expect(same(got.local, want.local) && same(got.global, want.global) &&
                       same(got.noiseLocal, want.noiseLocal) && same(got.noiseGlobal, want.noiseGlobal) &&
                       got.changed == want.changed && got.cutLevel == want.cut,
                   describe(f, v.name()) + " " + label + " tick " + std::to_string(t));
            if (got.changed) anchor = t, ++changed;
            if (want.changed) wantAnchor = t;
        }
        if (v.kernel == DetectorKernel::Simd && v.threads == 1 && !v.pieces) {
            std::printf("  sequence %s %s: %zu ticks, %d new\n", describe(f, "").c_str(), label.c_str(),
                        ticks.size() - 1, changed);
        }
    }
}

Frame randomFrame(const Format& f, std::mt19937& rng) {
    Frame out(f.bytes());
    for (auto& byte : out) byte = uint8_t(rng());
    return out;
}

// A copy with noise of +-amplitude on a fraction of the bytes (0: an exact repeat).
Frame noisy(const Frame& in, std::mt19937& rng, int amplitude, double fraction) {
    Frame out = in;
    if (amplitude == 0) return out;
    std::uniform_real_distribution<double> pick(0, 1);
    std::uniform_int_distribution<int> delta(-amplitude, amplitude);
    for (auto& byte : out) {
        if (pick(rng) < fraction) byte = uint8_t(std::clamp(int(byte) + delta(rng), 0, 255));
    }
    return out;
}

// RGBA to NV12 (BT.709 limited range, rounded; any NV12 bytes would do: the test compares the detector with itself).
Frame toNv12(const Frame& rgba, uint32_t width, uint32_t height) {
    Frame out(size_t(width) * height * 3 / 2);
    const auto at = [&](uint32_t x, uint32_t y, int c) { return double(rgba[(size_t(y) * width + x) * 4 + c]); };
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const double luma = .2126 * at(x, y, 0) + .7152 * at(x, y, 1) + .0722 * at(x, y, 2);
            out[size_t(y) * width + x] = uint8_t(std::lround(16 + luma * 219 / 255));
        }
    }
    for (uint32_t y = 0; y < height / 2; ++y) {
        for (uint32_t x = 0; x < width / 2; ++x) {
            double r = 0, g = 0, b = 0;
            for (uint32_t dy = 0; dy < 2; ++dy) {
                for (uint32_t dx = 0; dx < 2; ++dx) {
                    r += at(2 * x + dx, 2 * y + dy, 0) / 4;
                    g += at(2 * x + dx, 2 * y + dy, 1) / 4;
                    b += at(2 * x + dx, 2 * y + dy, 2) / 4;
                }
            }
            const double luma = .2126 * r + .7152 * g + .0722 * b;
            const size_t uv = size_t(width) * height + size_t(y) * width + 2 * x;
            out[uv] = uint8_t(std::clamp(std::lround(128 + (b - luma) / 1.8556 * 224 / 255), 0L, 255L));
            out[uv + 1] = uint8_t(std::clamp(std::lround(128 + (r - luma) / 1.5748 * 224 / 255), 0L, 255L));
        }
    }
    return out;
}

// Ticks of a capture: each real frame repeated (exact or noisy copies), a real change every 1 to 3 ticks.
std::vector<Frame> capture(const std::vector<Frame>& real, std::mt19937& rng, int amplitude) {
    std::vector<Frame> ticks;
    for (size_t i = 0; i < real.size() * 3; ++i) {
        const Frame& source = real[i % real.size()];
        for (int repeat = 0, n = 1 + int(rng() % 3); repeat < n; ++repeat) {
            ticks.push_back(noisy(source, rng, amplitude, amplitude ? 1.0 : 0.0));
        }
    }
    return ticks;
}

void checkSceneCut(const Format& f, const Frame& a, const Frame& b, const std::string& label) {
    const auto got = sceneCutValues(SceneCutEvidence(f.width, f.height, f.nv12), a.data(), b.data());
    const auto want = scalarSceneCut(f.width, f.height, f.nv12, a.data(), b.data());
    expect(got == want, describe(f, "scene cut ") + label);
}

void checkFrames(const Format& f, const std::vector<Frame>& real, std::mt19937& rng, const std::string& label) {
    for (size_t i = 0; i < real.size(); ++i) {
        for (size_t j = 0; j < real.size(); ++j) {
            checkPair(f, real[i], real[j], rng, label + " pair");
            checkSceneCut(f, real[i], real[j], label + " pair");
        }
        checkPair(f, real[i], noisy(real[i], rng, 2, 1.0), rng, label + " noisy repeat");
        Frame one = real[i];
        one[rng() % one.size()] ^= 1;
        checkPair(f, real[i], one, rng, label + " one byte");
    }
    checkSequence(f, capture(real, rng, 0), rng, label + " clean capture");
    checkSequence(f, capture(real, rng, 2), rng, label + " noisy capture");
}

// A smooth random scene, moved by (dx, dy) pixels, so that the block search finds every kind of shift.
Frame scene(const Format& f, uint32_t seed, int dx, int dy) {
    Frame out(f.bytes(), 128);
    const auto grain = [&](int x, int y) {
        uint32_t v = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + seed * 2246822519u;
        v = (v ^ (v >> 13)) * 1274126177u;
        return int((v ^ (v >> 16)) & 255);
    };
    for (uint32_t y = 0; y < f.height; ++y) {
        for (uint32_t x = 0; x < f.width; ++x) {
            const int sx = int(x) + dx + 64, sy = int(y) + dy + 64, u = sx % 8, v = sy % 8;
            const int top = grain(sx / 8, sy / 8) * (8 - u) + grain(sx / 8 + 1, sy / 8) * u;
            const int low = grain(sx / 8, sy / 8 + 1) * (8 - u) + grain(sx / 8 + 1, sy / 8 + 1) * u;
            const uint8_t value = uint8_t((top * (8 - v) + low * v) / 64);
            if (f.nv12) out[size_t(y) * f.width + x] = value;
            else for (int c = 0; c < 3; ++c) out[(size_t(y) * f.width + x) * 4 + c] = uint8_t(value >> (c / 2));
        }
    }
    return out;
}

Frame readFile(const char* path, size_t bytes) {
    std::ifstream in(path, std::ios::binary);
    Frame out(bytes);
    if (!in.read(reinterpret_cast<char*>(out.data()), std::streamsize(bytes))) {
        std::fprintf(stderr, "Could not read %zu bytes from %s\n", bytes, path);
        std::exit(2);
    }
    return out;
}

} // namespace

int main(int argc, char** argv) {
    if ((argc - 1) % 3) {
        std::fprintf(stderr, "usage: framaleon-detector-test [RGBA_FILE WIDTH HEIGHT]...\n");
        return 2;
    }
    std::mt19937 rng(20261218);
    std::printf("SIMD kernel: %s\n", detectorKernelAvailable(DetectorKernel::Simd) ? "yes" : "no (scalar only)");

    // Sizes that cut cells short, and one large enough for the helper thread.
    const Format sizes[] = {{1, 1, false}, {7, 3, false}, {8, 8, false}, {9, 17, false}, {16, 16, false},
                            {33, 9, false}, {127, 65, false}, {300, 7, false}, {2, 2, true}, {8, 8, true},
                            {18, 10, true}, {34, 66, true}, {130, 72, true}, {302, 6, true}, {1920, 1080, false},
                            {1920, 1080, true}, {2560, 1440, false}, {2560, 1440, true}};
    for (const Format& f : sizes) {
        const Frame a = randomFrame(f, rng);
        checkPair(f, a, a, rng, "identical");
        checkPair(f, a, noisy(a, rng, 3, .001), rng, "sparse");
        checkPair(f, a, randomFrame(f, rng), rng, "unrelated");
        if (f.width * f.height <= 140 * 80) {
            std::vector<Frame> real;
            for (int i = 0; i < 4; ++i) real.push_back(randomFrame(f, rng));
            checkSequence(f, capture(real, rng, 0), rng, "random clean");
            checkSequence(f, capture(real, rng, 3), rng, "random noisy");
        }
    }

    // Scene cuts: 4-pixel cells, 8-pixel cells from 1620 rows, and widths that leave a rest.
    for (const Format& f : {Format{1920, 1080, true}, Format{1366, 768, true}, Format{3840, 2160, true},
                            Format{640, 360, false}, Format{1000, 562, true}}) {
        const Frame a = scene(f, 1, 0, 0);
        checkSceneCut(f, a, a, "still");
        checkSceneCut(f, a, scene(f, 2, 0, 0), "another scene");
        checkSceneCut(f, a, randomFrame(f, rng), "noise");
        checkSceneCut(f, a, noisy(a, rng, 3, 1.0), "grain");
        for (const auto& [dx, dy] : {std::pair{2, 0}, {0, 2}, {6, 2}, {4, -4}, {-10, 14}, {33, 21}}) {
            checkSceneCut(f, a, scene(f, 1, dx, dy), "moved " + std::to_string(dx) + ", " + std::to_string(dy));
        }
        // The largest sums.
        checkSceneCut(f, Frame(f.bytes(), 0), Frame(f.bytes(), 255), "black to white");
        Frame stripes(f.bytes());
        for (size_t i = 0; i < stripes.size(); ++i) stripes[i] = i / 16 % 2 ? 255 : 0;
        checkSceneCut(f, stripes, Frame(f.bytes(), 255), "stripes to white");
    }

    // The given frames, as RGBA and as NV12.
    std::vector<Frame> rgba;
    uint32_t width = 0, height = 0;
    for (int i = 1; i < argc; i += 3) {
        width = uint32_t(std::atoi(argv[i + 1]));
        height = uint32_t(std::atoi(argv[i + 2]));
        rgba.push_back(readFile(argv[i], size_t(width) * height * 4));
    }
    if (!rgba.empty()) {
        checkFrames({width, height, false}, rgba, rng, "given rgba");
        std::vector<Frame> nv12;
        for (const Frame& frame : rgba) nv12.push_back(toNv12(frame, width, height));
        checkFrames({width, height, true}, nv12, rng, "given nv12");
    }
    std::printf("%d checks, %d mismatches (%zu given frames)\n", checks, failures, rgba.size());
    return failures ? 1 : 0;
}
