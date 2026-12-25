// SPDX-License-Identifier: GPL-3.0-or-later
#include "live/clock_model.h"

#include <algorithm>
#include <cmath>

namespace framaleon::live {

namespace {

double nearestStandardPeriod(double period) {
    static const double rates[] = {60000.0 / 1001, 60, 50, 30000.0 / 1001, 30, 25, 24000.0 / 1001, 24,
                                   120000.0 / 1001, 120, 144, 100};
    double best = period, bestError = 1e9;
    for (const double rate : rates) {
        const double error = std::abs(std::log(period * rate));
        if (error < bestError) {
            best = 1.0 / rate;
            bestError = error;
        }
    }
    return bestError < 0.01 ? best : period;
}

} // namespace

LineFit::LineFit(const Config& config) : config_(config) { reset(config.nominalPeriod); }

void LineFit::reset(double nominalPeriod) {
    config_.nominalPeriod = nominalPeriod;
    samples_.clear();
    outliers_.clear();
    outlierSide_ = 0;
    count_ = 0;
    sigma_ = 0;
    period_ = nominalPeriod;
    sx_ = sy_ = sxx_ = sxy_ = syy_ = 0;
    sinceRebuild_ = 0;
}

void LineFit::setPrior(double nominalPeriod, double priorPpm) {
    config_.nominalPeriod = nominalPeriod;
    config_.priorPpm = priorPpm;
    if (count_ > 0) refit();
    else period_ = nominalPeriod;
}

double LineFit::spanSec() const {
    return samples_.size() < 2 ? 0 : samples_.back().second - samples_.front().second;
}

void LineFit::rebuildSums() {
    sx_ = sy_ = sxx_ = sxy_ = syy_ = 0;
    count_ = samples_.size();
    sinceRebuild_ = 0;
    if (samples_.empty()) return;
    sumRef_ = samples_.front().first;
    sumBase_ = samples_.front().second;
    for (const auto& [index, time] : samples_) {
        const double x = double(index - sumRef_), y = time - sumBase_;
        sx_ += x;
        sy_ += y;
        sxx_ += x * x;
        sxy_ += x * y;
        syy_ += y * y;
    }
}

void LineFit::refit() {
    if (count_ == 0) return;
    const double n = double(count_);
    const double mx = sx_ / n, my = sy_ / n;
    const double cxx = std::max(0.0, sxx_ - sx_ * mx), cxy = sxy_ - sx_ * my, cyy = std::max(0.0, syy_ - sy_ * my);
    double slope = period_;
    if (config_.nominalPeriod > 0) {
        // The prior acts like `lambda` worth of samples at the nominal period.
        const double sigma = std::max(sigma_, config_.minSigmaSec);
        const double priorSd = config_.priorPpm * 1e-6 * config_.nominalPeriod;
        const double lambda = sigma * sigma / (priorSd * priorSd);
        slope = (cxy + lambda * config_.nominalPeriod) / (cxx + lambda);
    } else if (cxx > 0) {
        slope = cxy / cxx;
    }
    if (!(slope > 0)) return;
    period_ = slope;
    ref_ = sumRef_;
    base_ = sumBase_ + my - slope * mx;
    const double ssr = std::max(0.0, cyy - 2 * slope * cxy + slope * slope * cxx);
    sigma_ = count_ > 2 ? std::sqrt(ssr / (n - 2)) : 0;
}

LineFit::Added LineFit::add(int64_t index, double time) {
    if (valid() && count_ >= 2) {
        const double residual = time - timeAt(double(index));
        double threshold = std::max(config_.outlierSigmas * std::max(sigma_, config_.minSigmaSec),
                                    config_.outlierFloorSec);
        if (count_ < 16) threshold = std::max(threshold, 0.25 * period_);   // sigma is not known yet
        if (std::abs(residual) > threshold) {
            const int side = residual > 0 ? 1 : -1;
            if (side != outlierSide_) outliers_.clear();
            outlierSide_ = side;
            outliers_.emplace_back(index, time);
            if (int(outliers_.size()) < config_.resetRun) return Added::Outlier;
            // The clock moved: restart from the run of outliers.
            samples_.assign(outliers_.begin(), outliers_.end());
            outliers_.clear();
            outlierSide_ = 0;
            // Keep the jitter estimate. Without it the prior would have no weight and the few restart samples alone
            // would set the slope.
            period_ = config_.nominalPeriod > 0 ? config_.nominalPeriod : period_;
            rebuildSums();
            refit();
            return Added::Reset;
        }
    }
    outliers_.clear();
    outlierSide_ = 0;
    if (samples_.empty()) {
        sumRef_ = index;
        sumBase_ = time;
    }
    samples_.emplace_back(index, time);
    const double x = double(index - sumRef_), y = time - sumBase_;
    sx_ += x;
    sy_ += y;
    sxx_ += x * x;
    sxy_ += x * y;
    syy_ += y * y;
    ++count_;
    ++sinceRebuild_;
    bool removed = false;
    while (samples_.size() > 2 && samples_.back().second - samples_.front().second > config_.windowSec) {
        const double ox = double(samples_.front().first - sumRef_), oy = samples_.front().second - sumBase_;
        sx_ -= ox;
        sy_ -= oy;
        sxx_ -= ox * ox;
        sxy_ -= ox * oy;
        syy_ -= oy * oy;
        --count_;
        samples_.pop_front();
        removed = true;
    }
    // Rebuild the sums now and then, before they lose precision.
    if (removed && sinceRebuild_ > std::max<size_t>(1024, samples_.size())) rebuildSums();
    if (count_ == 1 && config_.nominalPeriod <= 0) {
        ref_ = index;
        base_ = time;
        return Added::Inlier;
    }
    refit();
    return Added::Inlier;
}

CaptureClock::CaptureClock(double fps) : fit_([&] {
    LineFit::Config config;
    config.nominalPeriod = 1.0 / fps;
    config.priorPpm = kPriorPpm;
    return config;
}()) {}

void CaptureClock::add(int64_t tick, double time) {
    if (!rateKnown_ && fit_.count() >= 2 && fit_.spanSec() > 5) {
        fit_.setPrior(nearestStandardPeriod(fit_.period()), kPriorPpm);
        rateKnown_ = true;
    }
    fit_.add(tick, time);
}

bool SoundLoop::add(double errorSec, double now) {
    if (std::abs(errorSec) > kResyncSec) {
        *this = SoundLoop();
        return true;
    }
    const double dt = time_ < 0 ? 0 : std::clamp(now - time_, 0.0, 1.0);
    filtered_ = time_ < 0 ? errorSec : filtered_ + (1 - std::exp(-dt / kFilterSec)) * (errorSec - filtered_);
    time_ = now;
    const double error = std::clamp(filtered_, -kErrorClampSec, kErrorClampSec);
    // Too much sound waiting: play faster.
    integral_ = std::clamp(integral_ + error * dt / (kRecoverySec * kIntegralSec), -kIntegralClamp, kIntegralClamp);
    correction_ = std::clamp(error / kRecoverySec + integral_, -kMaxCorrection, kMaxCorrection);
    return false;
}

} // namespace framaleon::live
