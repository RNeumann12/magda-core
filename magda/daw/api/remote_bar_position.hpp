// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <juce_core/juce_core.h>

#include <algorithm>
#include <cmath>

#include "../core/TempoMap.hpp"
#include "../core/TempoUtils.hpp"

namespace magda::remote {

inline TempoMap::BarPosition barAtBeat(const TempoMap* map, double beat, double initialBarLength,
                                      int initialDenominator) {
    beat = std::clamp(beat, 0.0, 1e8);
    if (map)
        if (const auto position = map->barPositionAt(beat))
            return *position;
    const auto bar = static_cast<int>(std::floor(beat / initialBarLength));
    const double signatureBeat = 4.0 / initialDenominator;
    return {bar, (beat - bar * initialBarLength) / signatureBeat, signatureBeat};
}

inline juce::String formatBarAtBeat(const TempoMap* map, double beat, double initialBarLength,
                                   int initialDenominator) {
    const auto position = barAtBeat(map, beat + 1e-10, initialBarLength, initialDenominator);
    const auto ticks = static_cast<int>(std::floor(position.beatInBar * TICKS_PER_SIGNATURE_BEAT));
    return juce::String(position.bar + 1) + "." +
           juce::String(ticks / TICKS_PER_SIGNATURE_BEAT + 1) + "." +
           juce::String(ticks % TICKS_PER_SIGNATURE_BEAT).paddedLeft('0', 3);
}

}  // namespace magda::remote
