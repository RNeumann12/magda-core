// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <juce_core/juce_core.h>

#include <algorithm>
#include <cmath>

#include "../core/TempoMap.hpp"
#include "../core/TempoUtils.hpp"
#include "magda_api.hpp"
#include "project_api.hpp"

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

// The project's positions in bars and seconds, for the AI and marker tools.
inline double beatsPerBar(MagdaApi& api) {
    const auto& info = api.project().getCurrentProjectInfo();
    return std::max(0.25, info.beatsPerBar());
}

inline TempoMap::BarPosition barPosition(MagdaApi& api, double beat) {
    const int denominator =
        std::max(1, api.project().getCurrentProjectInfo().timeSignatureDenominator);
    return barAtBeat(api.project().tempoMap(), beat, beatsPerBar(api), denominator);
}

inline double startOfBar(MagdaApi& api, int bar) {
    if (const auto* map = api.project().tempoMap())
        if (const auto beat = map->barStartBeat(bar))
            return *beat;
    return bar * beatsPerBar(api);
}

inline juce::String barsBeats(MagdaApi& api, double beat) {
    const int denominator =
        std::max(1, api.project().getCurrentProjectInfo().timeSignatureDenominator);
    return formatBarAtBeat(api.project().tempoMap(), beat, beatsPerBar(api), denominator);
}

inline double secondsAtBeat(MagdaApi& api, double beat) {
    if (const auto* tempo = api.project().tempoMap())
        return tempo->beatToTime(beat);
    const double bpm = api.project().getCurrentProjectInfo().tempo;
    return beat * 60.0 / std::max(1.0, bpm);
}

inline double beatAtSeconds(MagdaApi& api, double seconds) {
    if (const auto* tempo = api.project().tempoMap())
        return tempo->timeToBeat(seconds);
    const double bpm = api.project().getCurrentProjectInfo().tempo;
    return seconds * std::max(1.0, bpm) / 60.0;
}

}  // namespace magda::remote
