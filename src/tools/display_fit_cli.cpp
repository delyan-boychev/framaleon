// SPDX-License-Identifier: GPL-3.0-or-later
// Fits the display's refresh period to a framaleon-live timing log.
//   framaleon-display-fit TIMING.csv [--nominal-hz HZ]
#include "live/clock_model.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: framaleon-display-fit TIMING.csv [--nominal-hz HZ]\n");
        return 2;
    }
    double nominalHz = 0;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (std::string(argv[i]) == "--nominal-hz") nominalHz = std::atof(argv[i + 1]);
    }
    std::ifstream in(argv[1]);
    std::string line;
    if (!std::getline(in, line)) {
        std::fprintf(stderr, "empty log\n");
        return 1;
    }
    std::vector<std::string> header;
    for (std::stringstream fields(line); std::getline(fields, line, ',');) header.push_back(line);
    int vblankColumn = -1, actualColumn = -1;
    for (size_t i = 0; i < header.size(); ++i) {
        if (header[i] == "vblank") vblankColumn = int(i);
        if (header[i] == "actual_s") actualColumn = int(i);
    }
    if (vblankColumn < 0 || actualColumn < 0) {
        std::fprintf(stderr, "the log has no vblank and actual_s columns\n");
        return 1;
    }
    framaleon::live::LineFit::Config config;
    config.nominalPeriod = nominalHz > 0 ? 1.0 / nominalHz : 0;
    framaleon::live::LineFit fit(config);
    long rows = 0, inliers = 0, outliers = 0, resets = 0;
    while (std::getline(in, line)) {
        std::vector<std::string> cells;
        for (std::stringstream fields(line); std::getline(fields, line, ',');) cells.push_back(line);
        if (int(cells.size()) <= std::max(vblankColumn, actualColumn)) continue;
        if (cells[size_t(vblankColumn)].empty() || cells[size_t(actualColumn)].empty()) continue;
        ++rows;
        switch (fit.add(std::atoll(cells[size_t(vblankColumn)].c_str()), std::atof(cells[size_t(actualColumn)].c_str()))) {
        case framaleon::live::LineFit::Added::Inlier: ++inliers; break;
        case framaleon::live::LineFit::Added::Outlier: ++outliers; break;
        case framaleon::live::LineFit::Added::Reset: ++resets; break;
        }
    }
    if (!fit.valid()) {
        std::fprintf(stderr, "no fit (%ld timed presents)\n", rows);
        return 1;
    }
    std::printf("presents %ld inliers %ld outliers %ld resets %ld\n", rows, inliers, outliers, resets);
    std::printf("period_ms %.6f refresh_hz %.5f sigma_ms %.4f window_s %.2f\n", fit.period() * 1e3, 1.0 / fit.period(),
                fit.sigma() * 1e3, fit.spanSec());
    return 0;
}
