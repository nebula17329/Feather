#pragma once

#include <cmath>

namespace gdopti {
inline double finiteMovement(double value) {
    return std::isfinite(value) ? value : 0.0;
}

struct SectionFactors {
    float width, height;

    static int cell(double position, float factor) {
        if (position <= 0.0) return 0;
        const double scaled = position >= 10000000.0
            ? static_cast<double>(factor * 10000000.f) : position * factor;
        return static_cast<int>(scaled);
    }

    bool valid(double x, double y) const {
        return std::isfinite(x) && std::isfinite(y) &&
            width >= 0 && width * 10000000.f < 0x1p31f &&
            height >= 0 && height * 10000000.f < 0x1p31f;
    }

    bool changed(double x, double y, int oldX, int oldY) const {

        return oldX >= 0 && valid(x, y) && (cell(x, width) != oldX || cell(y, height) != oldY);
    }
};
}
