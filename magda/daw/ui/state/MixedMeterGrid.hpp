// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cmath>
#include <limits>

#include "TimelineState.hpp"
#include "core/TempoMap.hpp"
#include "project/ProjectInfo.hpp"

namespace magda {

struct ArrangementGridTick {
    enum class Kind { Subdivision, Beat, Bar };
    double beat;
    Kind kind;
    int bar = 0;
    double beatInBar = 0.0;
    double signatureBeat = 1.0;
};

/// The ruler and track overlay use the same ticks. Manual grid divisions remain anchored to
/// beat zero for snapping. The reference beats and bars restart at each time signature change.
template <typename Draw>
void forEachMixedMeterTick(const ProjectInfo& project, const TempoMap& map,
                           const GridQuantize& grid, double pixelsPerBeat, int minSpacing,
                           double visibleStart, double visibleEnd, const Draw& draw) {
    using Kind = ArrangementGridTick::Kind;
    constexpr double epsilon = 1e-8;
    if (pixelsPerBeat <= 0.0 || visibleEnd < visibleStart)
        return;

    if (!grid.autoGrid) {
        const double fraction = grid.toBeatFraction();
        if (fraction > 0.0) {
            const double step =
                fraction * std::max(1.0, std::ceil(4.0 / (fraction * pixelsPerBeat)));
            for (double beat = std::ceil(std::max(0.0, visibleStart - epsilon) / step) * step;
                 beat <= visibleEnd; beat += step)
                draw(ArrangementGridTick{beat, Kind::Subdivision});
        }
    }

    const auto section = [&](double begin, double end, int numerator, int denominator) {
        const double first = std::max(begin, visibleStart);
        const double last = std::min(end, visibleEnd + epsilon);
        if (first >= last)
            return;
        const double signatureBeat = 4.0 / std::max(1, denominator);
        const double barLength = std::max(1, numerator) * signatureBeat;
        const auto position = map.barPositionAt(begin);
        if (!position)
            return;
        const double subdivision =
            grid.autoGrid
                ? GridConstants::findBeatSubdivision(pixelsPerBeat, signatureBeat, minSpacing)
                : signatureBeat;
        const bool drawInsideBar =
            subdivision > 0.0 && subdivision < barLength && subdivision * pixelsPerBeat >= 8.0;
        const int group =
            drawInsideBar ? 1
                          : GridConstants::findBarMultiple(pixelsPerBeat, barLength, minSpacing);
        const double groupLength = group * barLength;
        int barOffset =
            group * static_cast<int>(std::floor((first - begin + epsilon) / groupLength));
        for (double bar = begin + barOffset * barLength; bar < last;
             barOffset += group, bar = begin + barOffset * barLength) {
            const int number = position->bar + barOffset;
            if (bar >= first - epsilon)
                draw(ArrangementGridTick{bar, Kind::Bar, number, 0.0, signatureBeat});
            if (!drawInsideBar)
                continue;
            const auto clipEnd = std::min(bar + barLength, end);
            for (double offset = subdivision;
                 bar + offset < clipEnd - epsilon && bar + offset < last; offset += subdivision) {
                if (bar + offset < first - epsilon)
                    continue;
                const double inSignatureBeats = offset / signatureBeat;
                const auto kind =
                    std::abs(inSignatureBeats - std::round(inSignatureBeats)) < epsilon
                        ? Kind::Beat
                        : Kind::Subdivision;
                draw(ArrangementGridTick{bar + offset, kind, number, inSignatureBeats,
                                         signatureBeat});
            }
        }
    };

    ProjectMeterChange current{0.0, project.timeSignatureNumerator,
                               project.timeSignatureDenominator};
    for (const auto& next : project.meterChanges) {
        section(current.startBeat, next.startBeat, current.numerator, current.denominator);
        current = next;
        if (current.startBeat > visibleEnd)
            return;
    }
    section(current.startBeat, visibleEnd + 1.0, current.numerator, current.denominator);
}

inline double snapToMixedMeterGrid(const ProjectInfo& project, const TempoMap& map,
                                   const GridQuantize& grid, double pixelsPerBeat, int minSpacing,
                                   double beat) {
    if (pixelsPerBeat <= 0.0)
        return beat;
    const double radius = std::max(1.0, 2.0 * minSpacing / pixelsPerBeat);
    double nearest = beat;
    double distance = std::numeric_limits<double>::infinity();
    forEachMixedMeterTick(project, map, grid, pixelsPerBeat, minSpacing, beat - radius,
                          beat + radius, [&](const ArrangementGridTick& tick) {
                              const double candidateDistance = std::abs(tick.beat - beat);
                              if (candidateDistance < distance ||
                                  (candidateDistance == distance && tick.beat > nearest)) {
                                  nearest = tick.beat;
                                  distance = candidateDistance;
                              }
                          });
    return nearest;
}

}  // namespace magda
