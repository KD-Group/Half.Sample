#pragma once

#include <algorithm>
#include <cmath>
#include <limits>

// Each level used for edge detection must occur on at least two
// consecutive readings. Never replace the measured diagnostic extrema.
struct ConfirmedRange {
    double low = std::numeric_limits<double>::infinity();
    double high = -std::numeric_limits<double>::infinity();
    double previous = std::numeric_limits<double>::quiet_NaN();

    void observe(double value) {
        if (std::isfinite(previous) && std::isfinite(value)) {
            low = std::min(low, std::max(previous, value));
            high = std::max(high, std::min(previous, value));
        }
        previous = value;
    }
};
