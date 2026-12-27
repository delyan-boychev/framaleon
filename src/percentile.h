// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>

namespace framaleon {

// Of a vector or a deque of numbers, and 0 when it is empty.
template <class Values>
double percentile(Values values, double fraction) {
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    return double(values[std::min(values.size() - 1, size_t(fraction * double(values.size() - 1) + 0.5))]);
}

template <class Values>
double median(const Values& values) {
    return percentile(values, 0.5);
}

} // namespace framaleon
