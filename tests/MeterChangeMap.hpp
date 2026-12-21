// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cmath>
#include <optional>

#include "magda/daw/core/TempoMap.hpp"

namespace magda::test {

/// A 4/4 bar, then three-beat bars: bars start at beats 0, 4, 7, 10, ...
class MeterChangeMap final : public TempoMap {
  public:
    double beatToTime(double beat) const override {
        return beat * 0.5;
    }
    double timeToBeat(double seconds) const override {
        return seconds * 2.0;
    }
    double bpmAt(double) const override {
        return 120.0;
    }
    std::optional<BarPosition> barPositionAt(double beat) const override {
        if (beat < 4.0)
            return BarPosition{0, beat, 1.0};
        const int bar = 1 + static_cast<int>(std::floor((beat - 4.0) / 3.0));
        return BarPosition{bar, beat - *barStartBeat(bar), 1.0};
    }
    std::optional<double> barStartBeat(int bar) const override {
        return bar <= 0 ? 0.0 : 4.0 + 3.0 * (bar - 1);
    }
};

}  // namespace magda::test
